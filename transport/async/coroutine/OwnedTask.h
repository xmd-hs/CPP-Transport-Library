#pragma once

#ifdef CLDT_USE_COROUTINES
#include "async/SocketTaskScope.h"

#include <atomic>
#include <coroutine>
#include <functional>
#include <memory>
#include <utility>

namespace transport
{
namespace async
{

// Final outcome of an owned session/task coroutine.
enum class TaskResult
{
    Ok = 0,
    Cancelled,
    TimedOut,
    Failed,
    Closed
};

// Joinable coroutine task. Session owns the handle; request_stop cancels the
// shared Cancellation; drain waits until SocketTaskScope active ops hit zero
// and the coroutine has reached final_suspend. Completions must not destroy
// the frame except via setOnFinished / destructor after finished.
struct OwnedTask
{
    struct Shared
    {
        std::coroutine_handle<> handle{};
        std::shared_ptr<SocketTaskScope> scope;
        Cancellation cancel;
        std::atomic_bool finished{false};
        TaskResult result = TaskResult::Failed;
        std::function<void()> onFinished;
    };

    struct promise_type
    {
        std::shared_ptr<Shared> shared = std::make_shared<Shared>();

        OwnedTask get_return_object() noexcept
        {
            OwnedTask task;
            task.shared_ = shared;
            shared->handle = std::coroutine_handle<promise_type>::from_promise(*this);
            return task;
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        auto final_suspend() noexcept
        {
            struct Await
            {
                std::shared_ptr<Shared> state;
                bool await_ready() const noexcept { return false; }
                void await_suspend(std::coroutine_handle<>) const noexcept
                {
                    state->finished.store(true, std::memory_order_release);
                    auto cb = std::move(state->onFinished);
                    state->onFinished = {};
                    if (cb) cb();
                }
                void await_resume() const noexcept {}
            };
            return Await{shared};
        }
        void return_value(TaskResult result) noexcept
        {
            shared->result = result;
        }
        void unhandled_exception() noexcept
        {
            shared->result = TaskResult::Failed;
            // Convert exceptions into a terminal task result; the owner still
            // runs onFinished and drains the task scope before releasing state.
        }
    };

    OwnedTask() = default;
    OwnedTask(OwnedTask &&other) noexcept : shared_(std::move(other.shared_)) {}
    OwnedTask &operator=(OwnedTask &&other) noexcept
    {
        if (this != &other)
        {
            destroyHandle();
            shared_ = std::move(other.shared_);
        }
        return *this;
    }
    OwnedTask(const OwnedTask &) = delete;
    OwnedTask &operator=(const OwnedTask &) = delete;
    ~OwnedTask() { destroyHandle(); }

    explicit operator bool() const { return static_cast<bool>(shared_); }
    bool finished() const
    {
        return !shared_ || shared_->finished.load(std::memory_order_acquire);
    }
    TaskResult result() const
    {
        return shared_ ? shared_->result : TaskResult::Failed;
    }

    void bindScope(std::shared_ptr<SocketTaskScope> scope, Cancellation cancel)
    {
        if (!shared_) return;
        shared_->scope = std::move(scope);
        shared_->cancel = std::move(cancel);
    }

    void request_stop()
    {
        if (shared_) shared_->cancel.cancel();
    }

    void resume()
    {
        if (shared_ && shared_->handle && !shared_->handle.done()) shared_->handle.resume();
    }

    // When the coroutine reaches final_suspend, invoke cb. The owner must
    // defer destroy() to a later reactor turn so final_suspend can return.
    void setOnFinished(std::function<void()> cb)
    {
        if (!shared_) return;
        auto state = shared_;
        if (state->finished.load(std::memory_order_acquire))
        {
            if (cb) cb();
            return;
        }
        state->onFinished = [state, cb = std::move(cb)]() mutable {
            if (cb) cb();
        };
    }

    void destroy()
    {
        if(shared_ && !shared_->finished.load(std::memory_order_acquire))return;
        destroyHandle();
    }

    // Cancel outstanding socket ops and wait until scope leases are released.
    void drain(std::function<void()> drained)
    {
        request_stop();
        if (!shared_ || !shared_->scope)
        {
            if (drained) drained();
            return;
        }
        shared_->scope->close(std::move(drained));
    }

private:
    void destroyHandle()
    {
        if (!shared_) return;
        if (shared_->handle)
        {
            auto h = shared_->handle;
            shared_->handle = {};
            if (h) h.destroy();
        }
    }

    std::shared_ptr<Shared> shared_;
};

} // namespace async
} // namespace transport
#endif
