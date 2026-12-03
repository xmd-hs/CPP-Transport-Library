#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace transport
{
namespace async
{

enum class IoError : int
{
    kOk = 0,
    kEof = 1,
    kTimeout = 2,
    kCancelled = 3,
    kClosed = 4,
    kBusy = 5,
    kConnectFailed = 6,
    kSystem = 7,
    kWouldBlock = 8
};

struct IoResult
{
    size_t bytes = 0;
    IoError error = IoError::kOk;
    int sysErrno = 0;

    bool ok() const { return error == IoError::kOk; }
};

using IoCompletion = std::function<void(IoResult)>;
using SteadyClock = std::chrono::steady_clock;
using Deadline = SteadyClock::time_point;

inline Deadline deadlineAfter(unsigned ms)
{
    return SteadyClock::now() + std::chrono::milliseconds(ms);
}

inline Deadline deadlineNever()
{
    return Deadline::max();
}

class Cancellation
{
public:
    Cancellation() : flag_(std::make_shared<std::atomic_bool>(false)) {}
    explicit Cancellation(std::shared_ptr<std::atomic_bool> flag) : flag_(std::move(flag)) {}

    void cancel()
    {
        if (flag_) flag_->store(true, std::memory_order_release);
        std::unordered_map<uint64_t,std::function<void()>> callbacks;
        { std::lock_guard<std::mutex> lock(listeners_->mutex); callbacks.swap(listeners_->callbacks); }
        for(auto &entry:callbacks)entry.second();
    }
    bool cancelled() const
    {
        return flag_ && flag_->load(std::memory_order_acquire);
    }
    std::shared_ptr<std::atomic_bool> shared() const { return flag_; }
    uint64_t subscribe(std::function<void()> callback) const {
        uint64_t id=0;
        {
            std::lock_guard<std::mutex> lock(listeners_->mutex);
            if(!cancelled()) {
                id=++listeners_->next;
                listeners_->callbacks.emplace(id,std::move(callback));
            }
        }
        if(!id)callback();
        return id;
    }
    void unsubscribe(uint64_t id) const {
        if(!id)return;
        std::lock_guard<std::mutex> lock(listeners_->mutex);
        listeners_->callbacks.erase(id);
    }

private:
    std::shared_ptr<std::atomic_bool> flag_;
    struct Listeners {
        std::mutex mutex;
        uint64_t next=0;
        std::unordered_map<uint64_t,std::function<void()>> callbacks;
    };
    std::shared_ptr<Listeners> listeners_=std::make_shared<Listeners>();
};

} // namespace async
} // namespace transport
