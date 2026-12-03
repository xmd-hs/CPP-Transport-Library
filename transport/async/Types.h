#pragma once

#include <functional>
#include <vector>

namespace transport
{
namespace async
{

using Completion = std::function<void(int)>;
using Submit = std::function<bool(Completion)>;
// Optional reactor-side hook after a successful step (errno-style; 0 continues).
using AfterStep = std::function<int()>;

struct Step
{
    Submit submit;
    AfterStep after; // run on reactor after this step succeeds with errno 0
};

// Returns false on first-step admission rejection; then completion is never invoked.
bool submitWork(Submit submit, Completion done);

// Sequential executor steps with optional reactor hooks between successes.
// First-step rejection => false and no completion. Later rejection => done(EAGAIN).
bool submitSteps(std::vector<Step> steps, Completion done);

} // namespace async
} // namespace transport
