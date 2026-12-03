#pragma once
#include <functional>
#include <memory>
#include <string>
#include "AtomicUpload.h"
class EventLoop;
namespace transport {
// Optional middleware storage policy. Blocking work must use its bounded executor.
class StorageBackend {
public:
    virtual ~StorageBackend() = default;
    virtual bool execute(EventLoop *, std::function<int()>, std::function<void(int)>) = 0;
    virtual int resolve(const std::string &path, bool write, uint64_t offset,
        std::string *physical, std::shared_ptr<void> *guard) = 0;
    virtual int commit(const std::string &path, const std::shared_ptr<AtomicUpload> &file,
        const std::shared_ptr<void> &guard) = 0;
    virtual int verifyReplica(const std::string &path, int fd) = 0;
    virtual std::string resumeSource(const std::shared_ptr<void> &) { return {}; }
};
}
