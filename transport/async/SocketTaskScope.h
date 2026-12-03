#pragma once
#include "async/IoTypes.h"
#include <memory>
#include <utility>

namespace transport { namespace async {
// Reactor-owned scope. Close cancels outstanding operations; drain fires only
// after their completion callbacks (or discarded callback leases) are released.
class SocketTaskScope : public std::enable_shared_from_this<SocketTaskScope> {
public:
    explicit SocketTaskScope(Cancellation cancellation):cancel_(std::move(cancellation)){}
    struct Lease {
        std::shared_ptr<SocketTaskScope> scope;
        explicit Lease(std::shared_ptr<SocketTaskScope> owner):scope(std::move(owner)){++scope->active_;}
        ~Lease(){scope->release();}
    };
    std::shared_ptr<Lease> enter(){return std::make_shared<Lease>(shared_from_this());}
    IoCompletion track(IoCompletion done) {
        return [lease=enter(),done=std::move(done)](IoResult result) mutable {
            done(result);lease.reset();
        };
    }
    void close(std::function<void()> drained) {
        closing_=true;drained_=std::move(drained);cancel_.cancel();notify();
    }
private:
    void release(){--active_;notify();}
    void notify(){if(closing_ && !active_ && drained_){auto cb=std::move(drained_);cb();}}
    Cancellation cancel_;
    size_t active_=0;
    bool closing_=false;
    std::function<void()> drained_;
};
} }
