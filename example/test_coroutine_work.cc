#include "CoroutineWork.h"

#include <cerrno>
#include <iostream>
#include <memory>
#include <vector>

int main()
{
    using namespace transport::async;
    Completion pending;
    int calls = 0, result = 0;
    if (!submitWork([&](Completion cb) { pending = std::move(cb); return true; },
                    [&](int e) { ++calls; result = e; }))
        return 1;
    if (calls) return 2;
    pending(EAGAIN);
    pending = {};
    if (calls != 1 || result != EAGAIN) return 3;
    if (submitWork([](Completion) { return false; }, [&](int) { ++calls; })) return 4;
    if (calls != 1) return 5;

    auto resource = std::make_shared<int>(42);
    std::weak_ptr<int> weak = resource;
    if (!submitWork([&](Completion cb) { pending = std::move(cb); return true; },
                    [resource](int) {}))
        return 6;
    resource.reset();
    if (weak.expired()) return 7;
    pending = {};
    if (!weak.expired()) return 8;

    // Multi-step chain: two executor hops + reactor after-hook.
    Completion step0, step1;
    int afterCalls = 0, stepsDone = -1;
    if (!submitSteps({{[&](Completion cb) { step0 = std::move(cb); return true; },
                       [&]() -> int { ++afterCalls; return 0; }},
                      {[&](Completion cb) { step1 = std::move(cb); return true; }, {}}},
                     [&](int e) { stepsDone = e; ++calls; }))
        return 9;
    if (calls != 1 || afterCalls != 0 || stepsDone != -1) return 10;
    step0(0);
    step0 = {};
    if (afterCalls != 1 || stepsDone != -1) return 11;
    step1(0);
    step1 = {};
    if (calls != 2 || stepsDone != 0) return 12;

    if (submitSteps({{[](Completion) { return false; }, {}}}, [&](int) { ++calls; })) return 13;
    if (calls != 2) return 14;
    resource=std::make_shared<int>(7);weak=resource;
    if(!submitSteps({{[&](Completion cb){pending=std::move(cb);return true;},{}}},
        [resource](int){}))return 15;
    resource.reset();pending(0);pending={};
    if(!weak.expired())return 16;
    resource=std::make_shared<int>(8);weak=resource;
    if(submitSteps({{[](Completion){return false;},{}}},[resource](int){}))return 17;
    resource.reset();
    if(!weak.expired())return 18;

#ifdef CLDT_USE_COROUTINES
    std::cout << "PASS deferred completion, EAGAIN, rejection, shutdown cleanup, steps (coroutine backend)\n";
#else
    std::cout << "PASS deferred completion, EAGAIN, rejection, shutdown cleanup, steps (thread backend)\n";
#endif
    return 0;
}
