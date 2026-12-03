#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <sys/types.h>

#include "Callbacks.h"
#include "Protocol.h"
#include "TimerId.h"
#include "TransferCallbacks.h"
#include "XmdMemory.h"
#include "StorageBackend.h"

class Buffer;

namespace transport
{

struct DecodedFrame;

// 单连接上传/下载状态机；支持鉴权、空闲超时、传完复用。
class TransferSession : public std::enable_shared_from_this<TransferSession>
{
public:
    enum class Role
    {
        kServer,
        kClient
    };

    TransferSession(Role role,
                    const TcpConnectionPtr &conn,
                    std::string rootDir,
                    std::string authToken = std::string(),
                    double idleTimeoutSec = 60.0);
    ~TransferSession();

    void setProgressCallback(const TransferProgressCallback &cb) { progressCallback_ = cb; }
    void setDoneCallback(const TransferDoneCallback &cb) { doneCallback_ = cb; }
    void setAuthToken(const std::string &token) { authToken_ = token; }
    // 0 = unlimited (default). Rejects uploads whose declared fileSize exceeds the cap.
    void setMaxUploadBytes(uint64_t bytes) { maxUploadBytes_ = bytes; }

    void onMessage(Buffer *buf);
    void onWriteComplete();
    void onClosed();
    void startIdleGuard(); // make_shared 之后调用
    void touch();          // 更新活动时间，不在热路径重建定时器

    void startUpload(const std::string &localPath,
                     const std::string &remoteRelPath,
                     uint64_t offset = 0);
    void startDownload(const std::string &remoteRelPath,
                       const std::string &localPath,
                       uint64_t offset = 0,
                       uint64_t length = 0);
    void startStat(const std::string &remoteRelPath,
                   std::function<void(bool, uint64_t, const std::string &)> cb);

    bool busy() const { return state_ != State::kIdle; }
    uint64_t transferredBytes() const { return transferred_; }
    using TaskStart = std::function<bool(const std::shared_ptr<TransferSession> &,
                                        const std::string &, bool)>;
    void setTaskCallbacks(TaskStart start, TransferProgressCallback progress,
                          TransferDoneCallback done)
    { taskStart_ = std::move(start); taskProgress_ = std::move(progress); taskDone_ = std::move(done); }
    // Optional cluster admission: return false and fill rejectMessage to refuse the path.
    using PathAdmit = std::function<bool(const std::string &path, std::string *rejectMessage)>;
    void setPathAdmit(PathAdmit admit) { pathAdmit_ = std::move(admit); }
    void setStorageBackend(std::shared_ptr<StorageBackend> backend, std::string replicaToken)
    { storage_ = std::move(backend); replicaToken_ = std::move(replicaToken); }
    // Thread-safe dispatch; generation prevents a stale cancellation cancelling a later request.
    void cancelTask(uint64_t generation);
    uint64_t taskGeneration() const { return taskGeneration_; } // reactor only
    // Optional middleware announce; empty on plain FileTransferServer (no task center).
    void setAnnouncedTaskId(std::string id) { announcedTaskId_ = std::move(id); }
    const std::string &announcedTaskId() const { return announcedTaskId_; }
    const std::string &clientTaskId() const { return clientTaskId_; }

private:
    enum class State
    {
        kIdle,
        kServerPreparing,
        kServerReceivingUpload,
        kServerSendingDownload,
        kClientSendingUpload,
        kClientReceivingDownload,
        kClientWaitDownloadResp,
        kClientWaitStatResp,
        kFinished
    };

    void sendError(TransferErrorCode code, const std::string &message);
    void finish(bool ok, TransferErrorCode code, const std::string &message);
    void closeFile();
    void reportProgress(bool force = false);
    void armIdleTimer();
    void cancelIdleTimer();
    void onIdleTimeout();

    bool checkAuth(const std::string &token) const;
    bool resolveServerPath(const std::string &rel, std::string *absOut) const;
    void handleServerFrame(const DecodedFrame &frame);
    void handleClientFrame(const DecodedFrame &frame);

    void beginServerUpload(const std::string &relPath, uint64_t offset, uint64_t fileSize);
    void beginServerDownload(const std::string &relPath, uint64_t offset, uint64_t length);
    void beginServerStat(const std::string &relPath);
    void consumeUploadData(Buffer *buf);
    void consumeDownloadData(Buffer *buf);
    void pumpClientUpload();
    void pumpServerDownload();
    void resetToIdle();

    void sendFrame(MessageType type,
                   const std::string &extra,
                   const void *body,
                   size_t bodyLen,
                   uint64_t offset,
                   uint64_t fileSize,
                   uint16_t flags = kFlagNone);
    bool queueDiskWrite(const char *data, size_t n);
    void retryDiskWhenAvailable();
    void onDiskWriteDone(size_t expected, ssize_t wrote, int err);
    void completeAfterDisk();
    void updateReadPressure();
    void publishTaskProgress();
    void settleTask();
    bool storageWork(std::function<int()> work, std::function<void(int)> done);
    // resolve → (task arm) → prepare/open as sequential submitSteps when storage_ is set.
    void startStoragePipeline(const DecodedFrame &frame, MessageType type);
    bool armInboundTask(const DecodedFrame &frame); // false => already sent Busy

    Role role_;
    TcpConnectionPtr conn_;
    std::string rootDir_;
    std::string authToken_;
    double idleTimeoutSec_;
    uint64_t maxUploadBytes_;
    State state_;
    TimerId idleTimer_;
    std::chrono::steady_clock::time_point lastActivity_;
    std::chrono::steady_clock::time_point lastProgressReport_;

    int fileFd_;
    std::shared_ptr<AtomicUpload> atomicUpload_;
    std::shared_ptr<StorageBackend> storage_;
    std::shared_ptr<void> storageGuard_;
    std::string storagePath_, replicaToken_;
    bool storagePrepared_ = false, replicaRequest_ = false;
    uint64_t offset_;
    uint64_t fileSize_;
    uint64_t sessionTotal_;
    uint64_t transferred_;
    uint64_t nextWriteOffset_;
    size_t pendingDiskBytes_;
    int pendingDiskOps_;
    bool diskClosing_;
    bool readingPaused_;
    bool diskRetryScheduled_ = false;
    TimerId diskRetryTimer_;
    std::shared_ptr<PoolString> retryPayload_;
    std::string path_;
    bool upload_;
    std::string clientTaskId_;
    std::string announcedTaskId_;

    TransferProgressCallback progressCallback_;
    TransferDoneCallback doneCallback_;
    std::function<void(bool, uint64_t, const std::string &)> statCallback_;
    std::atomic_bool finished_;
    TaskStart taskStart_;
    PathAdmit pathAdmit_;
    TransferProgressCallback taskProgress_;
    TransferDoneCallback taskDone_;
    uint64_t taskGeneration_ = 0;
    bool taskActive_ = false;
    bool taskTerminal_ = false;
    bool taskOk_ = false;
    TransferErrorCode taskCode_ = TransferErrorCode::kOk;
    std::string taskMessage_;
    TimerId taskTimer_;

    static constexpr size_t kDiskHighWater = 4 * 1024 * 1024;
    static constexpr size_t kDiskLowWater = 1 * 1024 * 1024;
};

} // namespace transport
