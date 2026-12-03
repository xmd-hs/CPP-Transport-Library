#include "async/thread/AsyncWork.h"

#include <cerrno>
#include <memory>

namespace transport
{
namespace async
{

bool submitWork(Submit submit, Completion done)
{
    return submit(std::move(done));
}

bool submitSteps(std::vector<Step> steps, Completion done)
{
    if (steps.empty())
    {
        done(0);
        return true;
    }

    struct State
    {
        std::vector<Step> steps;
        Completion done;
        size_t index = 0;
        std::function<void()> kick;
    };
    auto state = std::make_shared<State>();
    state->steps = std::move(steps);
    state->done = std::move(done);
    std::weak_ptr<State> weak=state;
    state->kick = [weak]() {
        auto state=weak.lock();
        if(!state)return;
        if (state->index >= state->steps.size())
        {
            state->done(0);
            return;
        }
        const size_t i = state->index;
        auto after = std::move(state->steps[i].after);
        auto submit = std::move(state->steps[i].submit);
        const bool queued = submit([state, after = std::move(after)](int err) mutable {
            if (err != 0)
            {
                state->done(err);
                return;
            }
            if (after)
            {
                const int afterErr = after();
                if (afterErr != 0)
                {
                    state->done(afterErr);
                    return;
                }
            }
            ++state->index;
            state->kick();
        });
        if (!queued)
        {
            if (i == 0) return; // first-step rejection: no completion
            state->done(EAGAIN);
        }
    };

    auto after = std::move(state->steps[0].after);
    auto submit = std::move(state->steps[0].submit);
    const bool queued = submit([state, after = std::move(after)](int err) mutable {
        if (err != 0)
        {
            state->done(err);
            return;
        }
        if (after)
        {
            const int afterErr = after();
            if (afterErr != 0)
            {
                state->done(afterErr);
                return;
            }
        }
        state->index = 1;
        state->kick();
    });
    return queued;
}

} // namespace async
} // namespace transport
