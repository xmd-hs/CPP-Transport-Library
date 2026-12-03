#include "async/coroutine/AsyncWork.h"

#include <cerrno>
#include <coroutine>
#include <memory>
#include <utility>

namespace transport
{
namespace async
{
namespace
{

struct Detached
{
    struct promise_type
    {
        Detached get_return_object() noexcept { return {}; }
        std::suspend_never initial_suspend() noexcept { return {}; }
        std::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { std::terminate(); }
    };
};

// If an executor discards a completion during shutdown, destroy its suspended
// frame too. Normal completion releases ownership before resuming the frame.
struct ResumeOwner
{
    std::coroutine_handle<> handle;
    explicit ResumeOwner(std::coroutine_handle<> h) : handle(h) {}
    ~ResumeOwner()
    {
        if (handle) handle.destroy();
    }
};

struct Work
{
    Submit submit;
    bool *accepted;
    int result = 0;
    bool queued = false;
    bool await_ready() const noexcept { return false; }
    bool await_suspend(std::coroutine_handle<> handle)
    {
        auto owner = std::make_shared<ResumeOwner>(handle);
        // Executor contract: completion is posted to the same reactor, never
        // invoked inline/concurrently with this await_suspend call.
        try
        {
            queued = submit([this, owner](int error) {
                result = error;
                auto continuation = owner->handle;
                owner->handle = {};
                continuation.resume();
            });
            *accepted = queued;
            if (!queued)
            {
                owner->handle = {};
                result = EAGAIN;
            }
            return queued;
        }
        catch (...)
        {
            owner->handle = {};
            throw;
        }
    }
    std::pair<bool, int> await_resume() const noexcept { return {queued, result}; }
};

Detached run(Submit submit, Completion done, bool *accepted)
{
    const auto result = co_await Work{std::move(submit), accepted};
    if (result.first) done(result.second);
}

Detached runSteps(std::vector<Step> steps, Completion done, bool *accepted)
{
    // First step must write *accepted inside await_suspend before this coroutine
    // suspends, so submitSteps can return the admission result immediately.
    *accepted = false;
    for (size_t i = 0; i < steps.size(); ++i)
    {
        bool laterAccepted = false;
        bool *admit = (i == 0) ? accepted : &laterAccepted;
        auto result = co_await Work{std::move(steps[i].submit), admit};
        if (!result.first)
        {
            if (i > 0) done(EAGAIN);
            co_return;
        }
        if (result.second != 0)
        {
            done(result.second);
            co_return;
        }
        if (steps[i].after)
        {
            const int afterErr = steps[i].after();
            if (afterErr != 0)
            {
                done(afterErr);
                co_return;
            }
        }
    }
    done(0);
}

} // namespace

bool submitWork(Submit submit, Completion done)
{
    bool accepted = false;
    run(std::move(submit), std::move(done), &accepted);
    return accepted;
}

bool submitSteps(std::vector<Step> steps, Completion done)
{
    if (steps.empty())
    {
        done(0);
        return true;
    }
    bool accepted = false;
    runSteps(std::move(steps), std::move(done), &accepted);
    return accepted;
}

} // namespace async
} // namespace transport
