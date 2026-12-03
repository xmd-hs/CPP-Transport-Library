#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace transport { namespace middleware {
// Account reserved application buffer capacity, not OpenSSL/kernel allocations.
class TlsBufferBudget : public std::enable_shared_from_this<TlsBufferBudget> {
public:
    explicit TlsBufferBudget(size_t limit):limit_(limit){}
    struct Lease {
        std::shared_ptr<TlsBufferBudget> budget;
        size_t bytes;
        Lease(std::shared_ptr<TlsBufferBudget> owner,size_t count) noexcept
            :budget(std::move(owner)),bytes(count){}
        ~Lease(){budget->used_.fetch_sub(bytes);}
    };
    std::shared_ptr<Lease> acquire(size_t bytes) {
        auto used=used_.load();
        do {
            if(bytes>limit_-used){++rejected_;return {};}
        } while(!used_.compare_exchange_weak(used,used+bytes));
        try { return std::make_shared<Lease>(shared_from_this(),bytes); }
        catch(...) {used_.fetch_sub(bytes);throw;}
    }
    size_t used() const{return used_.load();}
    size_t limit() const{return limit_;}
    uint64_t rejected() const{return rejected_.load();}
private:
    size_t limit_;
    std::atomic<size_t> used_{0};
    std::atomic<uint64_t> rejected_{0};
};
} }
