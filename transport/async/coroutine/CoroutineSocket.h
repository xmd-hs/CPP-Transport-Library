#pragma once

// C++20 awaitable wrappers over AsyncSocket. Completions resume on the socket's
// owning EventLoop. Selected only when CLDT_USE_COROUTINES is defined.
// Awaiter objects may be destroyed after suspend; the operation lease
// (ResumeSocket + shared result slot) owns the frame until a single finalize.

#include "async/AsyncSocket.h"
#include "async/IoTypes.h"
#include "async/coroutine/OwnedTask.h"
#include "async/SocketTaskScope.h"

#include "EventLoop.h"

#ifdef CLDT_USE_COROUTINES
#include <atomic>
#include <cerrno>
#include <coroutine>
#include <functional>
#include <memory>
#include <utility>
#include <string>

namespace transport
{
namespace async
{

struct ResumeSocket
{
    std::coroutine_handle<> handle;
    EventLoop *loop = nullptr;
    std::atomic_bool finalized{false};

    explicit ResumeSocket(std::coroutine_handle<> h, EventLoop *l) : handle(h), loop(l) {}
    ~ResumeSocket()
    {
        // If admit failed before arming a completion, destroy a still-suspended frame.
        if (!finalized.exchange(true, std::memory_order_acq_rel) && handle)
        {
            auto h = handle;
            handle = {};
            h.destroy();
        }
    }

    void finalizeResume()
    {
        if (finalized.exchange(true, std::memory_order_acq_rel)) return;
        auto h = handle;
        handle = {};
        if (!h) return;
        // AsyncSocket completions are already reactor-queued. Resume directly here
        // (still on the owning EventLoop). Submit-path failures also use
        // queueInLoop before invoking this callback, so this is never an
        // inline resume from the await_suspend caller.
        h.resume();
    }
};

// Result lives in a shared slot so cancel/destroy of the awaiter object cannot
// race a late completion writing through a dangling `this`.
struct IoAwaiter
{
    std::shared_ptr<AsyncSocket> socket;
    enum class Kind
    {
        kRead,
        kWrite,
        kWaitRead,
        kWaitWrite
    } kind = Kind::kWaitRead;
    void *buf = nullptr;
    const void *cbuf = nullptr;
    size_t len = 0;
    Deadline deadline = deadlineNever();
    Cancellation cancel;
    std::shared_ptr<SocketTaskScope> scope;
    std::shared_ptr<IoResult> slot = std::make_shared<IoResult>();

    bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<> handle)
    {
        EventLoop *loop = socket ? socket->loop() : nullptr;
        auto owner = std::make_shared<ResumeSocket>(handle, loop);
        auto out = slot;
        IoCompletion done = [out, owner](IoResult r) {
            *out = r;
            owner->finalizeResume();
        };
        if(scope)done=scope->track(std::move(done));
        try
        {
            switch (kind)
            {
            case Kind::kRead:
                socket->readSome(buf, len, deadline, cancel, done);
                break;
            case Kind::kWrite:
                socket->writeSome(cbuf, len, deadline, cancel, done);
                break;
            case Kind::kWaitRead:
                socket->waitReadable(deadline, cancel, done);
                break;
            case Kind::kWaitWrite:
                socket->waitWritable(deadline, cancel, done);
                break;
            }
        }
        catch (...)
        {
            *out = IoResult{0, IoError::kSystem, EINTR};
            owner->finalizeResume();
            throw;
        }
    }
    IoResult await_resume() const noexcept { return *slot; }
};

inline IoAwaiter readSome(const std::shared_ptr<AsyncSocket> &socket,
                          void *buf,size_t capacity,Deadline deadline,Cancellation cancel,
                          std::shared_ptr<SocketTaskScope> scope={})
{
    return IoAwaiter{socket,IoAwaiter::Kind::kRead,buf,nullptr,capacity,deadline,cancel,std::move(scope),std::make_shared<IoResult>()};
}

inline IoAwaiter writeSome(const std::shared_ptr<AsyncSocket> &socket,
                           const void *buf,size_t len,Deadline deadline,Cancellation cancel,
                           std::shared_ptr<SocketTaskScope> scope={})
{
    return IoAwaiter{socket,IoAwaiter::Kind::kWrite,nullptr,buf,len,deadline,cancel,std::move(scope),std::make_shared<IoResult>()};
}

inline IoAwaiter waitReadable(std::shared_ptr<AsyncSocket> socket,Deadline deadline,Cancellation cancel,
    std::shared_ptr<SocketTaskScope> scope={})
{
    return IoAwaiter{std::move(socket), IoAwaiter::Kind::kWaitRead, nullptr, nullptr, 0, deadline, cancel,
                     std::move(scope),std::make_shared<IoResult>()};
}
inline IoAwaiter waitWritable(std::shared_ptr<AsyncSocket> socket,Deadline deadline,Cancellation cancel,
    std::shared_ptr<SocketTaskScope> scope={})
{
    return IoAwaiter{std::move(socket), IoAwaiter::Kind::kWaitWrite, nullptr, nullptr, 0, deadline, cancel,
                     std::move(scope),std::make_shared<IoResult>()};
}

struct ConnectResult
{
    std::shared_ptr<AsyncSocket> socket;
    IoResult result;
};

struct ReadyAnyResult {
    unsigned ready = 0; // bit 0: first socket, bit 1: second socket
    unsigned completed = 0; // 1: first operation, 2: second operation
    IoResult result{};
};
struct ReadyAnyAwaiter {
    struct State {
        std::shared_ptr<ResumeSocket> owner;
        std::shared_ptr<AsyncSocket> first,second;
        Cancellation firstCancel,secondCancel,parentCancel;
        std::shared_ptr<SocketTaskScope> scope;
        std::shared_ptr<ReadyAnyResult> result;
        uint64_t parentSubscription=0;
        unsigned pending=2;
        bool selected=false;
        void complete(unsigned index,IoResult value) {
            if(value.ok())result->ready|=1u<<index;
            if(!selected) {
                selected=true;
                result->completed=1u<<index;
                result->result=value;
                (index==0?secondCancel:firstCancel).cancel();
            }
            if(--pending==0) {
                parentCancel.unsubscribe(parentSubscription);
                owner->finalizeResume();
            }
        }
    };
    EventLoop *loop;
    std::shared_ptr<AsyncSocket> first,second;
    Deadline deadline;
    Cancellation cancel;
    std::shared_ptr<SocketTaskScope> scope;
    std::shared_ptr<ReadyAnyResult> result=std::make_shared<ReadyAnyResult>();
    bool await_ready()const noexcept{return false;}
    void await_suspend(std::coroutine_handle<> handle) {
        auto state=std::make_shared<State>();
        state->owner=std::make_shared<ResumeSocket>(handle,loop);
        state->first=first;state->second=second;state->parentCancel=cancel;
        state->scope=scope;state->result=result;
        std::weak_ptr<State> weak=state;
        state->parentSubscription=cancel.subscribe([weak] {
            if(auto current=weak.lock()){current->firstCancel.cancel();current->secondCancel.cancel();}
        });
        IoCompletion doneFirst=[state](IoResult r){state->complete(0,r);};
        IoCompletion doneSecond=[state](IoResult r){state->complete(1,r);};
        if(scope){doneFirst=scope->track(std::move(doneFirst));doneSecond=scope->track(std::move(doneSecond));}
        first->waitReadable(deadline,state->firstCancel,std::move(doneFirst));
        second->waitReadable(deadline,state->secondCancel,std::move(doneSecond));
    }
    ReadyAnyResult await_resume()const noexcept{return *result;}
};
inline ReadyAnyAwaiter waitReadableAny(EventLoop *loop,std::shared_ptr<AsyncSocket> first,
    std::shared_ptr<AsyncSocket> second,Deadline deadline,Cancellation cancel,
    std::shared_ptr<SocketTaskScope> scope={}) {
    return ReadyAnyAwaiter{loop,std::move(first),std::move(second),deadline,std::move(cancel),
                           std::move(scope),std::make_shared<ReadyAnyResult>()};
}

struct ReadyInterest { std::shared_ptr<AsyncSocket> socket; bool writing=false; };
struct ReadySetResult { uint64_t readyMask=0; unsigned completed=0; IoResult result{}; };
struct ReadySetAwaiter {
    struct State {
        std::shared_ptr<ResumeSocket> owner;
        std::vector<Cancellation> cancel;
        Cancellation parent;
        std::shared_ptr<SocketTaskScope> scope;
        std::shared_ptr<ReadySetResult> result;
        uint64_t subscription=0;
        size_t pending=0;
        bool selected=false;
        void complete(size_t index,IoResult value) {
            if(value.ok())result->readyMask|=(uint64_t(1)<<index);
            if(!selected && value.error!=IoError::kCancelled) {
                selected=true;result->completed=static_cast<unsigned>(index+1);result->result=value;
                for(size_t i=0;i<cancel.size();++i)if(i!=index)cancel[i].cancel();
            } else if(!selected && value.error==IoError::kCancelled) {
                selected=true;result->completed=static_cast<unsigned>(index+1);result->result=value;
                for(size_t i=0;i<cancel.size();++i)if(i!=index)cancel[i].cancel();
            }
            if(--pending==0) {
                parent.unsubscribe(subscription);
                owner->finalizeResume();
            }
        }
    };
    EventLoop *loop;
    std::vector<ReadyInterest> interests;
    Deadline deadline;
    Cancellation cancel;
    std::shared_ptr<SocketTaskScope> scope;
    std::shared_ptr<ReadySetResult> result=std::make_shared<ReadySetResult>();
    bool await_ready()const noexcept{return interests.empty();}
    void await_suspend(std::coroutine_handle<> handle) {
        auto state=std::make_shared<State>();
        state->owner=std::make_shared<ResumeSocket>(handle,loop);
        state->cancel.resize(interests.size());state->parent=cancel;state->scope=scope;
        state->result=result;state->pending=interests.size();
        std::weak_ptr<State> weak=state;
        state->subscription=cancel.subscribe([weak]{if(auto s=weak.lock())for(auto &c:s->cancel)c.cancel();});
        for(size_t i=0;i<interests.size();++i) {
            IoCompletion done=[state,i](IoResult r){state->complete(i,r);};
            if(scope)done=scope->track(std::move(done));
            if(interests[i].writing)
                interests[i].socket->waitWritable(deadline,state->cancel[i],std::move(done));
            else interests[i].socket->waitReadable(deadline,state->cancel[i],std::move(done));
        }
    }
    ReadySetResult await_resume()const noexcept {
        if(interests.empty())return ReadySetResult{0,0,IoResult{0,IoError::kSystem,EINVAL}};
        return *result;
    }
};
inline ReadySetAwaiter waitReadyAny(EventLoop *loop,std::vector<ReadyInterest> interests,
    Deadline deadline,Cancellation cancel,std::shared_ptr<SocketTaskScope> scope={}) {
    return ReadySetAwaiter{loop,std::move(interests),deadline,std::move(cancel),std::move(scope),
                           std::make_shared<ReadySetResult>()};
}

struct YieldAwaiter {
    EventLoop *loop;std::shared_ptr<SocketTaskScope> scope;
    bool await_ready()const noexcept{return false;}
    void await_suspend(std::coroutine_handle<> handle) {
        auto owner=std::make_shared<ResumeSocket>(handle,loop);
        IoCompletion done=[owner](IoResult){owner->finalizeResume();};
        if(scope)done=scope->track(std::move(done));
        loop->queueInLoop([done=std::move(done)]() mutable {done(IoResult{});});
    }
    void await_resume()const noexcept{}
};
inline YieldAwaiter yield(EventLoop *loop,std::shared_ptr<SocketTaskScope> scope={}) {
    return YieldAwaiter{loop,std::move(scope)};
}
struct ConnectAwaiter
{
    EventLoop *loop = nullptr;
    std::string ip;
    uint16_t port = 0;
    Deadline deadline = deadlineNever();
    Cancellation cancel;
    std::shared_ptr<SocketTaskScope> scope;
    std::shared_ptr<ConnectResult> slot = std::make_shared<ConnectResult>();

    bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<> handle)
    {
        auto owner = std::make_shared<ResumeSocket>(handle, loop);
        auto out = slot;
        try
        {
            std::function<void(std::shared_ptr<AsyncSocket>,IoResult)> done =
                                 [out, owner](std::shared_ptr<AsyncSocket> socket, IoResult r) {
                                     out->socket = std::move(socket);
                                     out->result = r;
                                     owner->finalizeResume();
                                 };
            if(scope) {
                auto lease=scope->enter();
                auto original=std::move(done);
                done=[original=std::move(original),lease=std::move(lease)](std::shared_ptr<AsyncSocket> socket,IoResult r) mutable {
                    original(std::move(socket),r);lease.reset();
                };
            }
            AsyncSocket::connect(loop, ip, port, deadline, cancel,std::move(done));
        }
        catch (...)
        {
            out->result = IoResult{0, IoError::kConnectFailed, EINTR};
            owner->finalizeResume();
            throw;
        }
    }
    ConnectResult await_resume() { return std::move(*slot); }
};
inline ConnectAwaiter connect(EventLoop *loop,std::string ip,uint16_t port,Deadline deadline,Cancellation cancel,
    std::shared_ptr<SocketTaskScope> scope={})
{
    return ConnectAwaiter{loop,std::move(ip),port,deadline,cancel,std::move(scope),std::make_shared<ConnectResult>()};
}

// Detached wrappers for SocketIo.h callback bridge (completion owns ResumeSocket).
// Session lifecycle must use OwnedTask instead.
struct DetachedSocketTask
{
    struct promise_type
    {
        DetachedSocketTask get_return_object() noexcept { return {}; }
        std::suspend_never initial_suspend() noexcept { return {}; }
        std::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { std::terminate(); }
    };
};

inline DetachedSocketTask waitReadableAnyWithCoroutine(EventLoop *loop,std::shared_ptr<AsyncSocket> first,
    std::shared_ptr<AsyncSocket> second,Deadline deadline,Cancellation cancel,
    std::shared_ptr<SocketTaskScope> scope,std::function<void(ReadyAnyResult)> done) {
    auto result=co_await waitReadableAny(loop,std::move(first),std::move(second),deadline,
        std::move(cancel),std::move(scope));
    done(result);
}

inline DetachedSocketTask readWithCoroutine(std::shared_ptr<AsyncSocket> socket,
                                            void *buffer,
                                            size_t size,
                                            Deadline deadline,
                                            Cancellation cancel,
                                            IoCompletion done)
{
    const auto result = co_await readSome(socket, buffer, size, deadline, cancel);
    done(result);
}
inline DetachedSocketTask writeWithCoroutine(std::shared_ptr<AsyncSocket> socket,
                                             const void *buffer,
                                             size_t size,
                                             Deadline deadline,
                                             Cancellation cancel,
                                             IoCompletion done)
{
    const auto result = co_await writeSome(socket, buffer, size, deadline, cancel);
    done(result);
}
inline DetachedSocketTask waitWithCoroutine(std::shared_ptr<AsyncSocket> socket,
                                            bool writing,
                                            Deadline deadline,
                                            Cancellation cancel,
                                            IoCompletion done)
{
    const auto result =
        co_await (writing ? waitWritable(socket, deadline, cancel) : waitReadable(socket, deadline, cancel));
    done(result);
}
inline DetachedSocketTask connectWithCoroutine(EventLoop *loop,
                                               std::string ip,
                                               uint16_t port,
                                               Deadline deadline,
                                               Cancellation cancel,
                                               std::function<void(std::shared_ptr<AsyncSocket>, IoResult)> done)
{
    auto result = co_await connect(loop, std::move(ip), port, deadline, cancel);
    done(std::move(result.socket), result.result);
}

} // namespace async
} // namespace transport
#endif
