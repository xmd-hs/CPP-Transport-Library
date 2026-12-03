#pragma once

#include <atomic>
#include <memory>
#include <string>

namespace transport {
// A pinned parent directory, stable writer lock, and private staging directory.
// The public leaf is changed only by publish(). Destruction aborts unpublished data.
class AtomicUpload {
public:
    ~AtomicUpload();
    static std::shared_ptr<AtomicUpload> create(const std::string &root,
        const std::string &path, uint64_t offset, uint64_t size, int *error,
        const std::string &resumeSource = {});
    int fd() const { return fd_; }
    int sync();
    int publish();
    void cancel() { cancelled_.store(true); }
    // Install an immutable hard link, used by replicated storage before metadata commit.
    int linkObject(const std::string &root, const std::string &path);
private:
    AtomicUpload() = default;
    int directory_ = -1, stage_ = -1, lock_ = -1, fd_ = -1;
    std::string leaf_, stageName_;
    bool published_ = false;
    std::atomic_bool cancelled_{false};
};
bool isInternalStoragePath(const std::string &path);
// Startup recovery: remove only our orphan stages, holding each stable writer
// lock first, so another process using the same root is never disturbed.
void cleanupAtomicUploads(const std::string &root);
} // namespace transport
