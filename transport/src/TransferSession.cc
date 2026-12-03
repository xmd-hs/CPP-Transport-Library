#include "TransferSession.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <climits>
#include <cstring>

#include "Codec.h"
#include "DiskIoPool.h"
#include "CoroutineWork.h"
#include "EventLoop.h"
#include "Logger.h"
#include "Protocol.h"
#include "TcpConnection.h"

namespace transport
{

TransferSession::TransferSession(Role role,
                                 const TcpConnectionPtr &conn,
                                 std::string rootDir,
                                 std::string authToken,
                                 double idleTimeoutSec)
    : role_(role)
    , conn_(conn)
    , rootDir_(std::move(rootDir))
    , authToken_(std::move(authToken))
    , idleTimeoutSec_(idleTimeoutSec)
    , maxUploadBytes_(0)
    , state_(State::kIdle)
    , fileFd_(-1)
    , offset_(0)
    , fileSize_(0)
    , sessionTotal_(0)
    , transferred_(0)
    , nextWriteOffset_(0)
    , pendingDiskBytes_(0)
    , pendingDiskOps_(0)
    , diskClosing_(false)
    , readingPaused_(false)
    , upload_(false)
    , finished_(false)
{
    // 不在构造函数里 armIdleTimer：此时 shared_from_this 尚未可用。
}

TransferSession::~TransferSession()
{
    cancelIdleTimer();
    closeFile();
}

void TransferSession::closeFile()
{
    if (conn_) conn_->getLoop()->cancel(diskRetryTimer_);
    diskRetryTimer_ = TimerId();
    diskRetryScheduled_ = false;
    retryPayload_.reset();
    if (fileFd_ >= 0 && !atomicUpload_)
    {
        ::close(fileFd_);
        fileFd_ = -1;
    }
    fileFd_ = -1;
    atomicUpload_.reset();
    storageGuard_.reset();
    storagePath_.clear();
    storagePrepared_ = false;
    replicaRequest_ = false;
    pendingDiskBytes_ = 0;
    pendingDiskOps_ = 0;
    diskClosing_ = false;
    settleTask();
    if (readingPaused_ && conn_)
    {
        conn_->resumeReading();
        readingPaused_ = false;
    }
}

void TransferSession::cancelTask(uint64_t generation)
{
    std::weak_ptr<TransferSession> weak = shared_from_this();
    conn_->getLoop()->queueInLoop([weak, generation] {
        auto self = weak.lock();
        if (!self || !self->taskActive_ || self->taskTerminal_ ||
            self->taskGeneration_ != generation) return;
        self->publishTaskProgress();
        // Keep the existing protocol error range: cancellation closes the connection.
        self->finish(false, TransferErrorCode::kIOError, "cancelled by task API");
        self->conn_->shutdown();
        self->conn_->forceClose();
    });
}

void TransferSession::publishTaskProgress()
{
    if (!taskActive_ || taskTerminal_ || !taskProgress_) return;
    TransferProgress p;
    p.path = path_;
    p.total = sessionTotal_;
    p.upload = upload_;
    p.transferred = upload_ ? transferred_ : std::min<uint64_t>(sessionTotal_, conn_->fileBytesSent());
    taskProgress_(p);
}

void TransferSession::settleTask()
{
    if (!taskActive_ || !taskTerminal_ || pendingDiskOps_ != 0) return;
    taskActive_ = false;
    conn_->getLoop()->cancel(taskTimer_);
    taskTimer_ = TimerId();
    if (taskDone_) taskDone_(taskOk_, taskCode_, taskMessage_);
}

void TransferSession::startIdleGuard()
{
    armIdleTimer();
}

void TransferSession::armIdleTimer()
{
    if (!conn_ || idleTimeoutSec_ <= 0)
    {
        return;
    }
    cancelIdleTimer();
    lastActivity_ = std::chrono::steady_clock::now();
    idleTimer_ = conn_->getLoop()->runAfter(idleTimeoutSec_, [self = shared_from_this()]() {
        self->onIdleTimeout();
    });
}

void TransferSession::cancelIdleTimer()
{
    if (conn_)
    {
        conn_->getLoop()->cancel(idleTimer_);
    }
    idleTimer_ = TimerId();
}

void TransferSession::touch()
{
    // Activity only updates a timestamp; avoid timer allocation/tree updates per packet.
    lastActivity_ = std::chrono::steady_clock::now();
}

void TransferSession::onIdleTimeout()
{
    // A long file send may make progress without a write-complete callback.
    // Check actual sendfile activity rather than treating that as idle time.
    if (conn_)
    {
        lastActivity_ = std::max(lastActivity_, conn_->lastFileWriteTime());
    }
    const double elapsed = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - lastActivity_).count();
    if (elapsed < idleTimeoutSec_)
    {
        idleTimer_ = conn_->getLoop()->runAfter(idleTimeoutSec_ - elapsed,
            [self = shared_from_this()]() { self->onIdleTimeout(); });
        return;
    }
    if (state_ == State::kIdle)
    {
        LOG_INFO("TransferSession idle timeout, closing %s\n",
                 conn_ ? conn_->name().c_str() : "");
        if (conn_)
        {
            conn_->shutdown();
            conn_->forceClose();
        }
        return;
    }
    finish(false, TransferErrorCode::kIOError, "idle timeout during transfer");
    if (conn_)
    {
        conn_->shutdown();
        conn_->forceClose();
    }
}

void TransferSession::reportProgress(bool force)
{
    if (!progressCallback_)
    {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (!force &&
        transferred_ < sessionTotal_ &&
        now - lastProgressReport_ < std::chrono::milliseconds(100))
    {
        return;
    }
    lastProgressReport_ = now;
    TransferProgress p;
    p.path = path_;
    p.transferred = transferred_;
    p.total = sessionTotal_;
    p.upload = upload_;
    progressCallback_(p);
}

void TransferSession::updateReadPressure()
{
    if (!conn_)
    {
        return;
    }
    if (diskRetryScheduled_ || pendingDiskBytes_ >= kDiskHighWater)
    {
        if (!readingPaused_)
        {
            conn_->pauseReading();
            readingPaused_ = true;
        }
    }
    else if (pendingDiskBytes_ <= kDiskLowWater)
    {
        if (readingPaused_)
        {
            conn_->resumeReading();
            readingPaused_ = false;
        }
    }
}

void TransferSession::sendFrame(MessageType type,
                                const std::string &extra,
                                const void *body,
                                size_t bodyLen,
                                uint64_t offset,
                                uint64_t fileSize,
                                uint16_t flags)
{
    if (!conn_ || !conn_->connected())
    {
        return;
    }
    Buffer out;
    Codec::appendFrame(&out, type, extra, body, bodyLen, offset, fileSize, flags);
    conn_->send(std::move(out));
}

void TransferSession::retryDiskWhenAvailable()
{
    if (diskRetryScheduled_ || !conn_) return;
    diskRetryScheduled_ = true;
    updateReadPressure();
    std::weak_ptr<TransferSession> weak = shared_from_this();
    diskRetryTimer_ = conn_->getLoop()->runAfter(0.01, [weak] {
        auto self = weak.lock();
        if (!self) return;
        self->diskRetryScheduled_ = false;
        self->diskRetryTimer_ = TimerId();
        if (self->diskClosing_ || self->finished_ || !self->conn_->connected()) return;
        self->updateReadPressure();
        if (self->state_ == State::kServerReceivingUpload)
            self->consumeUploadData(self->conn_->mutableInputBuffer());
        else if (self->state_ == State::kClientReceivingDownload)
            self->consumeDownloadData(self->conn_->mutableInputBuffer());
    });
}

bool TransferSession::queueDiskWrite(const char *data, size_t n)
{
    if (n == 0 || fileFd_ < 0 || !conn_)
    {
        return false;
    }
    if (!retryPayload_) retryPayload_ = makePoolShared<PoolString>(data, n);
    auto payload = retryPayload_;
    const off_t off = static_cast<off_t>(nextWriteOffset_);
    nextWriteOffset_ += n;
    pendingDiskBytes_ += n;
    ++pendingDiskOps_;
    updateReadPressure();

    // Always DiskIoPool for byte-accounted pwrite (never ClusterStorage workers).
    EventLoop *loop = conn_->getLoop();
    const int fd = fileFd_;
    const bool queued = async::submitWork(
        [loop, fd, payload, off, n](async::Completion completion) {
            return DiskIoPool::instance().pwrite(
                loop,
                fd,
                payload,
                off,
                [completion = std::move(completion), n](ssize_t wrote, int err) {
                    if (err != 0) completion(err);
                    else if (wrote < 0 || static_cast<size_t>(wrote) != n)
                        completion(wrote < 0 && errno ? errno : EIO);
                    else completion(0);
                });
        },
        [self = shared_from_this(), n](int err) {
            self->onDiskWriteDone(n, err == 0 ? static_cast<ssize_t>(n) : static_cast<ssize_t>(-1), err);
        });
    if (!queued)
    {
        if (pendingDiskOps_ > 0)
        {
            --pendingDiskOps_;
        }
        pendingDiskBytes_ = pendingDiskBytes_ >= n ? pendingDiskBytes_ - n : 0;
        nextWriteOffset_ -= n;
        retryDiskWhenAvailable();
        return false;
    }
    touch();
    retryPayload_.reset();
    return true;
}

void TransferSession::onDiskWriteDone(size_t expected, ssize_t wrote, int err)
{
    if (pendingDiskOps_ > 0)
    {
        --pendingDiskOps_;
    }
    if (pendingDiskBytes_ >= expected)
    {
        pendingDiskBytes_ -= expected;
    }
    else
    {
        pendingDiskBytes_ = 0;
    }
    updateReadPressure();

    if (finished_ || diskClosing_)
    {
        if (diskClosing_ && pendingDiskOps_ == 0)
        {
            closeFile();
        }
        return;
    }

    if (wrote < 0 || static_cast<size_t>(wrote) != expected || err != 0)
    {
        if (role_ == Role::kServer)
        {
            sendError(TransferErrorCode::kIOError, "write failed");
        }
        else
        {
            finish(false, TransferErrorCode::kIOError, "local write failed");
        }
        return;
    }

    transferred_ += expected;
    reportProgress();
    touch();
    // A completion released real queue capacity: retry now instead of waiting
    // for the fallback timer. Cancel first to preserve one retry per session.
    if (diskRetryScheduled_)
    {
        conn_->getLoop()->cancel(diskRetryTimer_);
        diskRetryTimer_ = TimerId();
        diskRetryScheduled_ = false;
        updateReadPressure();
    }

    if (transferred_ >= sessionTotal_ && pendingDiskOps_ == 0)
    {
        completeAfterDisk();
        return;
    }

    // Bytes may remain in inputBuffer_ after we hit disk high-water; keep draining.
    if (conn_ && conn_->inputBufferBytes() > 0)
    {
        if (state_ == State::kServerReceivingUpload)
        {
            consumeUploadData(conn_->mutableInputBuffer());
        }
        else if (state_ == State::kClientReceivingDownload)
        {
            consumeDownloadData(conn_->mutableInputBuffer());
        }
    }
}

void TransferSession::completeAfterDisk()
{
    if (finished_ || fileFd_ < 0 || !conn_ || pendingDiskOps_ > 0)
    {
        return;
    }
    ++pendingDiskOps_;
    const int fd = fileFd_;
    const auto atomic = atomicUpload_;
    const auto backend = storage_;
    const auto guard = storageGuard_;
    const auto path = path_;
    const bool replica = replicaRequest_;
    const bool queued = storageWork([atomic, backend, guard, path, replica, fd] {
        if (atomic) {
            if (backend && replica) {
                int e=backend->verifyReplica(path,fd); if(e)return e;
            }
            if (backend && !replica) return backend->commit(path,atomic,guard);
            return atomic->publish();
        }
        while (::fsync(fd)<0) { if(errno!=EINTR)return errno; }
        return 0;
    }, [self = shared_from_this()](int err) {
        if (self->pendingDiskOps_ > 0)
        {
            --self->pendingDiskOps_;
        }
        if (self->finished_)
        {
            if (self->diskClosing_ && self->pendingDiskOps_ == 0)
            {
                self->closeFile();
            }
            return;
        }
        if (err != 0)
        {
            if (self->role_ == Role::kServer)
            {
                self->sendError(TransferErrorCode::kIOError, std::string("upload commit failed: ")+std::strerror(err));
            }
            else
            {
                self->finish(false, TransferErrorCode::kIOError, "local fsync failed");
            }
            return;
        }
        if (self->state_ == State::kServerReceivingUpload)
        {
            self->sendFrame(MessageType::kUploadDone,
                            protocol::encodeTaskAnnounce(self->path_, self->announcedTaskId_),
                            nullptr,
                            0,
                            self->offset_,
                            self->fileSize_,
                            kFlagFinal);
            self->finish(true, TransferErrorCode::kOk, "upload done");
        }
        else if (self->state_ == State::kClientReceivingDownload)
        {
            self->finish(true, TransferErrorCode::kOk, "download done");
        }
        });
    if (!queued)
    {
        if (pendingDiskOps_ > 0)
        {
            --pendingDiskOps_;
        }
        retryDiskWhenAvailable();
    }
}

void TransferSession::resetToIdle()
{
    if (pendingDiskOps_ > 0)
    {
        diskClosing_ = true;
    }
    else
    {
        closeFile();
    }
    state_ = State::kIdle;
    finished_ = false;
    path_.clear();
    clientTaskId_.clear();
    announcedTaskId_.clear();
    offset_ = 0;
    fileSize_ = 0;
    sessionTotal_ = 0;
    transferred_ = 0;
    nextWriteOffset_ = 0;
    statCallback_ = nullptr;
    if (conn_)
    {
        conn_->setWriteCompleteCallback(WriteCompleteCallback());
    }
    armIdleTimer();
}

void TransferSession::finish(bool ok, TransferErrorCode code, const std::string &message)
{
    if (finished_.exchange(true))
    {
        return;
    }
    cancelIdleTimer();
    if (!ok && atomicUpload_) atomicUpload_->cancel();
    if (conn_) conn_->getLoop()->cancel(diskRetryTimer_);
    diskRetryTimer_ = TimerId();
    diskRetryScheduled_ = false;
    if (taskActive_)
    {
        publishTaskProgress();
        taskTerminal_ = true;
        taskOk_ = ok;
        taskCode_ = code;
        taskMessage_ = message;
    }
    const bool diskOpsPending = pendingDiskOps_ > 0;
    if (diskOpsPending)
    {
        diskClosing_ = true;
    }
    else
    {
        closeFile();
    }
    if (conn_)
    {
        conn_->setWriteCompleteCallback(WriteCompleteCallback());
        // A failed transfer with outstanding disk operations cannot safely
        // reuse this session: their callbacks still refer to this fd/state.
        if (!ok && diskOpsPending)
        {
            conn_->pauseReading();
            conn_->shutdown();
        }
    }

    const auto cb = doneCallback_;
    const auto statCb = statCallback_;
    // 服务端与客户端成功后都回到 Idle，支持同连接多次传输。
    // resetToIdle 会再碰一次 close；pending 时只标记 diskClosing_。
    state_ = State::kIdle;
    path_.clear();
    offset_ = 0;
    fileSize_ = 0;
    sessionTotal_ = 0;
    // Keep the completed byte count visible to the completion observer.
    nextWriteOffset_ = 0;
    finished_ = false;
    statCallback_ = nullptr;
    if (!ok && (role_ == Role::kClient || diskOpsPending))
    {
        state_ = State::kFinished;
        finished_ = true;
    }
    else
    {
        armIdleTimer();
    }
    if (cb)
    {
        cb(ok, code, message);
    }
    if (!ok && statCb) statCb(false, 0, message);
}

void TransferSession::sendError(TransferErrorCode code, const std::string &message)
{
    if (conn_ && conn_->connected())
    {
        sendFrame(MessageType::kError, "", message.data(), message.size(),
                  static_cast<uint64_t>(code), 0);
    }
    finish(false, code, message);
    if (role_ == Role::kServer && conn_)
    {
        // An upload rejection is followed by unframed body bytes. Do not
        // reinterpret them as more requests or keep a half-closed peer forever.
        state_ = State::kFinished;
        finished_ = true;
        conn_->shutdown();
        std::weak_ptr<TcpConnection> peer = conn_;
        conn_->getLoop()->runAfter(1.0, [peer] {
            if (auto connection = peer.lock()) connection->forceClose();
        });
    }
}

bool TransferSession::checkAuth(const std::string &token) const
{
    if (authToken_.empty())
    {
        return true;
    }
    return token == authToken_;
}

bool TransferSession::resolveServerPath(const std::string &rel, std::string *absOut) const
{
    return protocol::resolveUnderRoot(rootDir_, rel, absOut);
}

void TransferSession::onClosed()
{
    cancelIdleTimer();
    if (state_ != State::kIdle && state_ != State::kFinished)
    {
        finish(false, TransferErrorCode::kIOError, "connection closed");
    }
}

void TransferSession::onMessage(Buffer *buf)
{
    if (state_ == State::kFinished) { buf->retrieveAll(); return; }
    if (state_ == State::kServerPreparing) return;
    touch();
    if (state_ == State::kServerReceivingUpload)
    {
        consumeUploadData(buf);
        return;
    }
    if (state_ == State::kClientReceivingDownload)
    {
        consumeDownloadData(buf);
        return;
    }

    while (true)
    {
        if (state_ == State::kServerPreparing) return;
        if (state_ == State::kServerReceivingUpload)
        {
            consumeUploadData(buf);
            return;
        }
        if (state_ == State::kClientReceivingDownload)
        {
            consumeDownloadData(buf);
            return;
        }

        DecodedFrame frame;
        const DecodeStatus st = Codec::tryDecode(buf, &frame);
        if (st == DecodeStatus::kNeedMore)
        {
            return;
        }
        if (st == DecodeStatus::kError)
        {
            sendError(TransferErrorCode::kBadChecksum, "bad frame/checksum");
            if (conn_)
            {
                conn_->shutdown();
            }
            return;
        }

        if (role_ == Role::kServer)
        {
            handleServerFrame(frame);
        }
        else
        {
            handleClientFrame(frame);
        }

        if (state_ == State::kFinished)
        {
            return;
        }
    }
}

void TransferSession::handleServerFrame(const DecodedFrame &frame)
{
    if (state_ != State::kIdle)
    {
        sendError(TransferErrorCode::kBusy, "transfer in progress");
        return;
    }
    const auto wireType = static_cast<MessageType>(frame.header.type);
    const bool replica = wireType == MessageType::kReplicaUploadReq || wireType == MessageType::kReplicaDownloadReq;
    if (replica ? (!storage_ || replicaToken_.empty() || frame.token != replicaToken_) : !checkAuth(frame.token))
    {
        sendError(TransferErrorCode::kUnauthorized, "unauthorized");
        return;
    }

    const auto type = wireType == MessageType::kReplicaUploadReq ? MessageType::kUploadReq :
        wireType == MessageType::kReplicaDownloadReq ? MessageType::kDownloadReq : wireType;
    std::string normalized;
    protocol::normalizeRelPath(frame.path,&normalized);
    if ((!replica && isInternalStoragePath(frame.path)) ||
        (replica && (normalized.size()!=78 || normalized.compare(0,14,".cldt-objects/")!=0 ||
            normalized.substr(14).find_first_not_of("0123456789abcdef")!=std::string::npos || frame.header.offset))) {
        sendError(TransferErrorCode::kBadPath,"invalid or reserved path"); return;
    }
    replicaRequest_ = replica;
    if (storage_ && !replica && !storagePrepared_ &&
        (type==MessageType::kUploadReq || type==MessageType::kDownloadReq || type==MessageType::kStatReq)) {
        startStoragePipeline(frame, type);
        return;
    }
    clientTaskId_ = frame.clientTaskId;
    announcedTaskId_.clear();
    if (!replica && !storage_ && (type == MessageType::kUploadReq || type == MessageType::kDownloadReq) && pathAdmit_)
    {
        std::string reject;
        if (!pathAdmit_(frame.path, &reject))
        {
            sendError(TransferErrorCode::kProtocol,
                      reject.empty() ? "path not owned by this node" : reject);
            return;
        }
    }
    if (!replica && taskStart_ && (type == MessageType::kUploadReq || type == MessageType::kDownloadReq))
    {
        ++taskGeneration_;
        taskTerminal_ = false;
        if (!taskStart_(shared_from_this(), frame.path, type == MessageType::kUploadReq))
        { sendError(TransferErrorCode::kBusy, "task capacity exhausted"); return; }
        taskActive_ = true;
        std::weak_ptr<TransferSession> weak = shared_from_this();
        taskTimer_ = conn_->getLoop()->runEvery(.1, [weak] {
            if (auto self = weak.lock()) self->publishTaskProgress();
        });
    }
    if (type == MessageType::kUploadReq)
    {
        beginServerUpload(frame.path, frame.header.offset, frame.header.fileSize);
    }
    else if (type == MessageType::kDownloadReq)
    {
        beginServerDownload(frame.path, frame.header.offset, frame.header.bodyLen);
    }
    else if (type == MessageType::kStatReq)
    {
        beginServerStat(frame.path);
    }
    else if (type == MessageType::kError)
    {
        finish(false, static_cast<TransferErrorCode>(frame.header.offset), frame.body);
    }
    else
    {
        sendError(TransferErrorCode::kProtocol, "unexpected message");
    }
}

void TransferSession::handleClientFrame(const DecodedFrame &frame)
{
    const auto type = static_cast<MessageType>(frame.header.type);
    if (type == MessageType::kError)
    {
        finish(false, static_cast<TransferErrorCode>(frame.header.offset), frame.body);
        return;
    }

    if (state_ == State::kClientWaitDownloadResp && type == MessageType::kDownloadResp)
    {
        sessionTotal_ = frame.header.bodyLen;
        fileSize_ = frame.header.fileSize;
        offset_ = frame.header.offset;
        transferred_ = 0;
        nextWriteOffset_ = offset_;
        pendingDiskBytes_ = 0;
        pendingDiskOps_ = 0;
        diskClosing_ = false;
        upload_ = false;
        state_ = State::kClientReceivingDownload;
        reportProgress(true);
        return;
    }

    if (state_ == State::kClientSendingUpload && type == MessageType::kUploadDone)
    {
        finish(true, TransferErrorCode::kOk, "upload done");
        return;
    }

    if (state_ == State::kClientWaitStatResp && type == MessageType::kStatResp)
    {
        const auto cb = statCallback_;
        resetToIdle();
        if (cb)
        {
            cb(true, frame.header.fileSize, std::string());
        }
        return;
    }

    sendError(TransferErrorCode::kProtocol, "unexpected message");
}

bool TransferSession::armInboundTask(const DecodedFrame &frame)
{
    const auto type = static_cast<MessageType>(frame.header.type);
    clientTaskId_ = frame.clientTaskId;
    announcedTaskId_.clear();
    if (!replicaRequest_ && !storage_ && (type == MessageType::kUploadReq || type == MessageType::kDownloadReq) &&
        pathAdmit_)
    {
        std::string reject;
        if (!pathAdmit_(frame.path, &reject))
        {
            sendError(TransferErrorCode::kProtocol,
                      reject.empty() ? "path not owned by this node" : reject);
            return false;
        }
    }
    if (!replicaRequest_ && taskStart_ &&
        (type == MessageType::kUploadReq || type == MessageType::kDownloadReq))
    {
        ++taskGeneration_;
        taskTerminal_ = false;
        if (!taskStart_(shared_from_this(), frame.path, type == MessageType::kUploadReq))
        {
            sendError(TransferErrorCode::kBusy, "task capacity exhausted");
            return false;
        }
        taskActive_ = true;
        std::weak_ptr<TransferSession> weak = shared_from_this();
        taskTimer_ = conn_->getLoop()->runEvery(.1, [weak] {
            if (auto self = weak.lock()) self->publishTaskProgress();
        });
    }
    return true;
}

void TransferSession::startStoragePipeline(const DecodedFrame &frame, MessageType type)
{
    state_ = State::kServerPreparing;
    conn_->pauseReading();
    readingPaused_ = true;
    ++pendingDiskOps_;
    auto physical = std::make_shared<std::string>();
    auto guard = std::make_shared<std::shared_ptr<void>>();
    const auto backend = storage_;
    EventLoop *loop = conn_->getLoop();

    auto resolveSubmit = [backend, frame, type, physical, guard, loop](async::Completion completion) {
        return backend->execute(
            loop,
            [backend, frame, type, physical, guard] {
                return backend->resolve(frame.path,
                                        type == MessageType::kUploadReq,
                                        frame.header.offset,
                                        physical.get(),
                                        guard.get());
            },
            std::move(completion));
    };

    if (type == MessageType::kUploadReq)
    {
        if (frame.header.fileSize < frame.header.offset ||
            frame.header.fileSize > static_cast<uint64_t>(INT64_MAX))
        {
            --pendingDiskOps_;
            state_ = State::kIdle;
            readingPaused_ = false;
            conn_->resumeReading();
            sendError(TransferErrorCode::kProtocol, "offset > fileSize");
            return;
        }
        if (maxUploadBytes_ > 0 && frame.header.fileSize > maxUploadBytes_)
        {
            --pendingDiskOps_;
            state_ = State::kIdle;
            readingPaused_ = false;
            conn_->resumeReading();
            sendError(TransferErrorCode::kProtocol, "file exceeds max_upload_bytes");
            return;
        }
        const auto root = rootDir_;
        const uint64_t offset = frame.header.offset;
        const uint64_t fileSize = frame.header.fileSize;
        auto prepared = std::make_shared<std::shared_ptr<AtomicUpload>>();
        auto selfKeep = shared_from_this();
        const bool queued = async::submitSteps(
            {
                {std::move(resolveSubmit),
                 [selfKeep, frame, physical, guard]() -> int {
                     if (selfKeep->finished_ || selfKeep->diskClosing_) return ECANCELED;
                     selfKeep->storagePath_ = *physical;
                     selfKeep->storageGuard_ = *guard;
                     selfKeep->storagePrepared_ = true;
                     if (!selfKeep->armInboundTask(frame)) return EBUSY;
                     return 0;
                 }},
                {[selfKeep, root, physical, offset, fileSize, prepared, loop](async::Completion completion) {
                     const auto source = selfKeep->storage_
                                             ? selfKeep->storage_->resumeSource(selfKeep->storageGuard_)
                                             : std::string();
                     auto work = [root, physical, source, offset, fileSize, prepared] {
                         int e = 0;
                         *prepared = AtomicUpload::create(
                             root, *physical, offset, fileSize, &e, source);
                         return e;
                     };
                     if (selfKeep->storage_ && !selfKeep->replicaRequest_)
                         return selfKeep->storage_->execute(loop, std::move(work), std::move(completion));
                     return DiskIoPool::instance().work(loop, std::move(work), std::move(completion));
                 },
                 {}},
            },
            [selfKeep, prepared, frame](int err) {
                --selfKeep->pendingDiskOps_;
                if (selfKeep->finished_ || selfKeep->diskClosing_)
                {
                    selfKeep->closeFile();
                    return;
                }
                if (err == ECANCELED) return;
                if (err == EBUSY && selfKeep->taskActive_) return; // armInboundTask already replied
                if (err == EBUSY)
                {
                    selfKeep->state_ = State::kIdle;
                    selfKeep->readingPaused_ = false;
                    selfKeep->conn_->resumeReading();
                    return;
                }
                if (err || !*prepared)
                {
                    selfKeep->sendError((err == EWOULDBLOCK || err == EAGAIN) ? TransferErrorCode::kBusy
                                                                             : (err == ENOENT ? TransferErrorCode::kNotFound
                                                                                              : TransferErrorCode::kIOError),
                                       err ? (std::string("storage pipeline failed: ") + std::strerror(err))
                                           : "prepare atomic upload failed");
                    return;
                }
                selfKeep->path_ = frame.path;
                selfKeep->offset_ = frame.header.offset;
                selfKeep->fileSize_ = frame.header.fileSize;
                selfKeep->sessionTotal_ = frame.header.fileSize - frame.header.offset;
                selfKeep->transferred_ = 0;
                selfKeep->nextWriteOffset_ = frame.header.offset;
                selfKeep->pendingDiskBytes_ = 0;
                selfKeep->diskClosing_ = false;
                selfKeep->upload_ = true;
                selfKeep->finished_ = false;
                selfKeep->atomicUpload_ = *prepared;
                selfKeep->fileFd_ = (*prepared)->fd();
                selfKeep->state_ = State::kServerReceivingUpload;
                selfKeep->readingPaused_ = false;
                selfKeep->conn_->resumeReading();
                selfKeep->reportProgress(true);
                selfKeep->consumeUploadData(selfKeep->conn_->mutableInputBuffer());
                selfKeep->onMessage(selfKeep->conn_->mutableInputBuffer());
            });
        if (!queued)
        {
            --pendingDiskOps_;
            state_ = State::kIdle;
            readingPaused_ = false;
            conn_->resumeReading();
            sendError(TransferErrorCode::kBusy, "storage queue full");
        }
        return;
    }

    struct OpenResult
    {
        int fd = -1;
        uint64_t total = 0;
        uint64_t toSend = 0;
        uint64_t size = 0;
    };
    auto opened = std::make_shared<OpenResult>();
    const auto root = rootDir_;
    const uint64_t offset = frame.header.offset;
    const uint64_t length = frame.header.bodyLen;
    const bool isStat = type == MessageType::kStatReq;
    auto selfKeep = shared_from_this();
    const bool queued = async::submitSteps(
        {
            {std::move(resolveSubmit),
             [selfKeep, frame, physical, guard, isStat]() -> int {
                 if (selfKeep->finished_ || selfKeep->diskClosing_) return ECANCELED;
                 selfKeep->storagePath_ = *physical;
                 selfKeep->storageGuard_ = *guard;
                 selfKeep->storagePrepared_ = true;
                 if (!isStat && !selfKeep->armInboundTask(frame)) return EBUSY;
                 if (isStat)
                 {
                     selfKeep->clientTaskId_ = frame.clientTaskId;
                     selfKeep->announcedTaskId_.clear();
                 }
                 return 0;
             }},
            {[selfKeep, root, physical, offset, length, opened, isStat, loop](async::Completion completion) {
                 auto work = [root, physical, offset, length, opened, isStat] {
                     const int fd = protocol::openUnderRoot(root, *physical, O_RDONLY);
                     if (fd < 0) return errno ? errno : ENOENT;
                     if (!isStat)
                     {
                         if (::flock(fd, LOCK_SH | LOCK_NB) != 0)
                         {
                             const int e = errno;
                             ::close(fd);
                             return e ? e : EBUSY;
                         }
                     }
                     struct stat st{};
                     if (::fstat(fd, &st) < 0 || !S_ISREG(st.st_mode))
                     {
                         const int e = errno ? errno : EIO;
                         ::close(fd);
                         return e;
                     }
                     opened->total = static_cast<uint64_t>(st.st_size);
                     opened->size = opened->total;
                     if (isStat)
                     {
                         ::close(fd);
                         opened->fd = -1;
                         return 0;
                     }
                     if (offset > opened->total)
                     {
                         ::close(fd);
                         return EINVAL;
                     }
                     opened->toSend = opened->total - offset;
                     if (length > 0) opened->toSend = std::min(opened->toSend, length);
                     opened->fd = fd;
                     return 0;
                 };
                 if (selfKeep->storage_ && !selfKeep->replicaRequest_)
                     return selfKeep->storage_->execute(loop, std::move(work), std::move(completion));
                 return DiskIoPool::instance().work(loop, std::move(work), std::move(completion));
             },
             {}},
        },
        [selfKeep, opened, frame, isStat](int err) {
            --selfKeep->pendingDiskOps_;
            if (selfKeep->finished_ || selfKeep->diskClosing_)
            {
                if (opened->fd >= 0) ::close(opened->fd);
                selfKeep->closeFile();
                return;
            }
            if (err == ECANCELED)
            {
                if (opened->fd >= 0) ::close(opened->fd);
                return;
            }
            if (err == EBUSY)
            {
                if (opened->fd >= 0) ::close(opened->fd);
                if (!selfKeep->taskActive_)
                {
                    selfKeep->state_ = State::kIdle;
                    selfKeep->readingPaused_ = false;
                    selfKeep->conn_->resumeReading();
                }
                return;
            }
            if (err != 0)
            {
                if (opened->fd >= 0) ::close(opened->fd);
                if (err == EINVAL)
                    selfKeep->sendError(TransferErrorCode::kProtocol, "offset past EOF");
                else if (err == ENOENT)
                    selfKeep->sendError(TransferErrorCode::kNotFound, "file not found");
                else if (err == EWOULDBLOCK || err == EAGAIN || err == EBUSY)
                    selfKeep->sendError(TransferErrorCode::kBusy, "download source is being modified");
                else
                    selfKeep->sendError(TransferErrorCode::kIOError,
                                       std::string("storage open failed: ") + std::strerror(err));
                return;
            }
            selfKeep->readingPaused_ = false;
            selfKeep->conn_->resumeReading();
            if (isStat)
            {
                selfKeep->sendFrame(MessageType::kStatResp,
                                    protocol::encodeExtra(std::string(), frame.path),
                                    nullptr,
                                    0,
                                    0,
                                    opened->size);
                selfKeep->storageGuard_.reset();
                selfKeep->storagePath_.clear();
                selfKeep->storagePrepared_ = false;
                selfKeep->replicaRequest_ = false;
                selfKeep->state_ = State::kIdle;
                selfKeep->onMessage(selfKeep->conn_->mutableInputBuffer());
                return;
            }
            selfKeep->fileFd_ = opened->fd;
            selfKeep->path_ = frame.path;
            selfKeep->offset_ = frame.header.offset;
            selfKeep->fileSize_ = opened->total;
            selfKeep->sessionTotal_ = opened->toSend;
            selfKeep->transferred_ = 0;
            selfKeep->nextWriteOffset_ = frame.header.offset;
            selfKeep->pendingDiskBytes_ = 0;
            selfKeep->diskClosing_ = false;
            selfKeep->upload_ = false;
            selfKeep->finished_ = false;
            selfKeep->state_ = State::kServerSendingDownload;
            selfKeep->sendFrame(MessageType::kDownloadResp,
                                protocol::encodeTaskAnnounce(std::string(), selfKeep->announcedTaskId_),
                                nullptr,
                                opened->toSend,
                                frame.header.offset,
                                opened->total,
                                kFlagFinal);
            selfKeep->conn_->setWriteCompleteCallback(
                [selfKeep](const TcpConnectionPtr &) { selfKeep->onWriteComplete(); });
            selfKeep->reportProgress(true);
            selfKeep->pumpServerDownload();
            selfKeep->onMessage(selfKeep->conn_->mutableInputBuffer());
        });
    if (!queued)
    {
        --pendingDiskOps_;
        state_ = State::kIdle;
        readingPaused_ = false;
        conn_->resumeReading();
        sendError(TransferErrorCode::kBusy, "storage queue full");
    }
}

void TransferSession::beginServerUpload(const std::string &relPath,
                                        uint64_t offset,
                                        uint64_t fileSize)
{
    std::string normalized;
    if (!protocol::normalizeRelPath(relPath, &normalized))
    {
        sendError(TransferErrorCode::kBadPath, "invalid path");
        return;
    }
    if (fileSize < offset || fileSize > static_cast<uint64_t>(INT64_MAX))
    {
        sendError(TransferErrorCode::kProtocol, "offset > fileSize");
        return;
    }
    if (maxUploadBytes_ > 0 && fileSize > maxUploadBytes_)
    {
        sendError(TransferErrorCode::kProtocol, "file exceeds max_upload_bytes");
        return;
    }

    path_ = relPath;
    offset_ = offset;
    fileSize_ = fileSize;
    sessionTotal_ = fileSize - offset;
    transferred_ = 0;
    nextWriteOffset_ = offset;
    pendingDiskBytes_ = 0;
    pendingDiskOps_ = 0;
    diskClosing_ = false;
    upload_ = true;
    finished_ = false;
    state_ = State::kServerPreparing;
    conn_->pauseReading(); readingPaused_=true;
    ++pendingDiskOps_;
    const auto root=rootDir_;
    const auto physical=storagePath_.empty()?relPath:storagePath_;
    const auto source=storage_?storage_->resumeSource(storageGuard_):std::string();
    auto prepared=std::make_shared<std::shared_ptr<AtomicUpload>>();
    const bool queued=storageWork([root,physical,source,offset,fileSize,prepared] {
        int e=0; *prepared=AtomicUpload::create(root,physical,offset,fileSize,&e,source); return e;
    },[self=shared_from_this(),prepared](int err) {
        --self->pendingDiskOps_;
        if(self->finished_ || self->diskClosing_) {self->closeFile();return;}
        if(err || !*prepared) {
            self->sendError((err==EWOULDBLOCK || err==EAGAIN)?TransferErrorCode::kBusy:TransferErrorCode::kIOError,
                "prepare atomic upload failed");return;
        }
        self->atomicUpload_=*prepared;self->fileFd_=(*prepared)->fd();
        self->state_=State::kServerReceivingUpload;
        self->readingPaused_=false;self->conn_->resumeReading();
        self->reportProgress(true);
        self->consumeUploadData(self->conn_->mutableInputBuffer());
    });
    if(!queued){--pendingDiskOps_;sendError(TransferErrorCode::kBusy,"storage queue full");}
}

void TransferSession::beginServerDownload(const std::string &relPath,
                                          uint64_t offset,
                                          uint64_t length)
{
    std::string normalized;
    if (!protocol::normalizeRelPath(relPath, &normalized))
    {
        sendError(TransferErrorCode::kBadPath, "invalid path");
        return;
    }

    state_ = State::kServerPreparing;
    conn_->pauseReading();
    readingPaused_ = true;
    ++pendingDiskOps_;
    struct OpenResult { int fd=-1; uint64_t total=0; uint64_t toSend=0; };
    auto opened = std::make_shared<OpenResult>();
    const auto root = rootDir_;
    const auto physical = storagePath_.empty() ? relPath : storagePath_;
    const bool queued = storageWork(
        [root, physical, offset, length, opened] {
            const int fd = protocol::openUnderRoot(root, physical, O_RDONLY);
            if (fd < 0) return errno ? errno : ENOENT;
            if (::flock(fd, LOCK_SH | LOCK_NB) != 0)
            {
                const int e = errno;
                ::close(fd);
                return e ? e : EBUSY;
            }
            struct stat st{};
            if (::fstat(fd, &st) < 0 || !S_ISREG(st.st_mode))
            {
                const int e = errno ? errno : EIO;
                ::close(fd);
                return e;
            }
            opened->total = static_cast<uint64_t>(st.st_size);
            if (offset > opened->total)
            {
                ::close(fd);
                return EINVAL;
            }
            opened->toSend = opened->total - offset;
            if (length > 0) opened->toSend = std::min(opened->toSend, length);
            opened->fd = fd;
            return 0;
        },
        [self = shared_from_this(), relPath, offset, opened](int err) {
            --self->pendingDiskOps_;
            if (self->finished_ || self->diskClosing_)
            {
                if (opened->fd >= 0) ::close(opened->fd);
                self->closeFile();
                return;
            }
            self->readingPaused_ = false;
            self->conn_->resumeReading();
            if (err != 0)
            {
                if (opened->fd >= 0) ::close(opened->fd);
                if (err == EINVAL)
                    self->sendError(TransferErrorCode::kProtocol, "offset past EOF");
                else if (err == ENOENT)
                    self->sendError(TransferErrorCode::kNotFound, "file not found");
                else if (err == EWOULDBLOCK || err == EAGAIN || err == EBUSY)
                    self->sendError(TransferErrorCode::kBusy, "download source is being modified");
                else
                    self->sendError(TransferErrorCode::kIOError, "stat failed");
                return;
            }
            self->fileFd_ = opened->fd;
            self->path_ = relPath;
            self->offset_ = offset;
            self->fileSize_ = opened->total;
            self->sessionTotal_ = opened->toSend;
            self->transferred_ = 0;
            self->nextWriteOffset_ = offset;
            self->pendingDiskBytes_ = 0;
            self->diskClosing_ = false;
            self->upload_ = false;
            self->finished_ = false;
            self->state_ = State::kServerSendingDownload;
            self->sendFrame(MessageType::kDownloadResp,
                            protocol::encodeTaskAnnounce(std::string(), self->announcedTaskId_),
                            nullptr,
                            opened->toSend,
                            offset,
                            opened->total,
                            kFlagFinal);
            self->conn_->setWriteCompleteCallback(
                [self](const TcpConnectionPtr &) { self->onWriteComplete(); });
            self->reportProgress(true);
            self->pumpServerDownload();
        });
    if (!queued)
    {
        --pendingDiskOps_;
        state_ = State::kIdle;
        readingPaused_ = false;
        conn_->resumeReading();
        sendError(TransferErrorCode::kBusy, "storage queue full");
    }
}

void TransferSession::beginServerStat(const std::string &relPath)
{
    std::string normalized;
    if (!protocol::normalizeRelPath(relPath, &normalized))
    {
        sendError(TransferErrorCode::kBadPath, "invalid path");
        return;
    }
    state_ = State::kServerPreparing;
    ++pendingDiskOps_;
    auto sizeOut = std::make_shared<uint64_t>(0);
    const auto root = rootDir_;
    const auto physical = storagePath_.empty() ? relPath : storagePath_;
    const bool queued = storageWork(
        [root, physical, sizeOut] {
            const int fd = protocol::openUnderRoot(root, physical, O_RDONLY);
            struct stat st{};
            const bool valid = fd >= 0 && ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
            if (fd >= 0) ::close(fd);
            if (!valid) return errno ? errno : ENOENT;
            *sizeOut = static_cast<uint64_t>(st.st_size);
            return 0;
        },
        [self = shared_from_this(), relPath, sizeOut](int err) {
            --self->pendingDiskOps_;
            if (self->finished_) return;
            self->state_ = State::kIdle;
            if (err != 0)
            {
                self->sendError(TransferErrorCode::kNotFound, "file not found");
                return;
            }
            self->sendFrame(MessageType::kStatResp,
                            protocol::encodeExtra(std::string(), relPath),
                            nullptr,
                            0,
                            0,
                            *sizeOut);
            self->storageGuard_.reset();
            self->storagePath_.clear();
            self->storagePrepared_ = false;
            self->replicaRequest_ = false;
        });
    if (!queued)
    {
        --pendingDiskOps_;
        state_ = State::kIdle;
        sendError(TransferErrorCode::kBusy, "storage queue full");
    }
}

bool TransferSession::storageWork(std::function<int()> work,std::function<void(int)> done) {
    // Replica receivers must not queue behind outbound replication jobs: two
    // saturated nodes could otherwise wait for each other's executor forever.
    return async::submitWork([this,work=std::move(work)](std::function<void(int)> completion) mutable {
        return storage_ && !replicaRequest_ ? storage_->execute(conn_->getLoop(),std::move(work),std::move(completion)) :
            DiskIoPool::instance().work(conn_->getLoop(),std::move(work),std::move(completion));
    },std::move(done));
}

void TransferSession::consumeUploadData(Buffer *buf)
{
    if (diskRetryScheduled_) return;
    if (transferred_ == sessionTotal_ && pendingDiskOps_ == 0)
    { completeAfterDisk(); return; }
    if (sessionTotal_ == 0)
    {
        if (pendingDiskOps_ == 0)
        {
            completeAfterDisk();
        }
        return;
    }
    // Queue as much as the disk high-water allows; pwrite runs off-loop.
    while (transferred_ + pendingDiskBytes_ < sessionTotal_ &&
           buf->readableBytes() > 0 &&
           pendingDiskBytes_ < kDiskHighWater)
    {
        size_t n = static_cast<size_t>(std::min<uint64_t>(
            sessionTotal_ - transferred_ - pendingDiskBytes_,
            std::min(buf->readableBytes(), kDiskHighWater - pendingDiskBytes_)));
        if (retryPayload_) n = std::min(n, retryPayload_->size());
        if (!queueDiskWrite(buf->peek(), n)) return;
        buf->retrieve(n);
    }
}

void TransferSession::consumeDownloadData(Buffer *buf)
{
    if (diskRetryScheduled_) return;
    if (transferred_ == sessionTotal_ && pendingDiskOps_ == 0)
    { completeAfterDisk(); return; }
    if (sessionTotal_ == 0)
    {
        if (pendingDiskOps_ == 0)
        {
            completeAfterDisk();
        }
        return;
    }
    while (transferred_ + pendingDiskBytes_ < sessionTotal_ &&
           buf->readableBytes() > 0 &&
           pendingDiskBytes_ < kDiskHighWater)
    {
        size_t n = static_cast<size_t>(std::min<uint64_t>(
            sessionTotal_ - transferred_ - pendingDiskBytes_,
            std::min(buf->readableBytes(), kDiskHighWater - pendingDiskBytes_)));
        if (retryPayload_) n = std::min(n, retryPayload_->size());
        if (!queueDiskWrite(buf->peek(), n)) return;
        buf->retrieve(n);
    }
}

void TransferSession::pumpServerDownload()
{
    if (state_ != State::kServerSendingDownload || !conn_ || !conn_->connected())
    {
        return;
    }
    if (transferred_ >= sessionTotal_)
    {
        if (conn_->outputBufferBytes() == 0 && !conn_->isWriting() && !conn_->isSendingFile())
        {
            finish(true, TransferErrorCode::kOk, "download done");
        }
        return;
    }

    const uint64_t left = sessionTotal_ - transferred_;
    const off_t off = static_cast<off_t>(offset_ + transferred_);
    conn_->sendFile(fileFd_, off, static_cast<size_t>(left), false);
    transferred_ = sessionTotal_;
    reportProgress(true);
}

void TransferSession::onWriteComplete()
{
    touch();
    if (state_ == State::kServerSendingDownload)
    {
        if (transferred_ >= sessionTotal_ &&
            conn_->outputBufferBytes() == 0 &&
            !conn_->isWriting() &&
            !conn_->isSendingFile())
        {
            finish(true, TransferErrorCode::kOk, "download done");
        }
        else
        {
            pumpServerDownload();
        }
        return;
    }
    if (state_ == State::kClientSendingUpload)
    {
        pumpClientUpload();
    }
}

void TransferSession::startUpload(const std::string &localPath,
                                  const std::string &remoteRelPath,
                                  uint64_t offset)
{
    if (role_ != Role::kClient || state_ != State::kIdle)
    {
        finish(false, TransferErrorCode::kBusy, "cannot start upload");
        return;
    }
    std::string normalized;
    if (!protocol::normalizeRelPath(remoteRelPath, &normalized))
    {
        finish(false, TransferErrorCode::kBadPath, "invalid remote path");
        return;
    }

    const int fd = ::open(localPath.c_str(), O_RDONLY);
    if (fd < 0)
    {
        finish(false, TransferErrorCode::kNotFound, "local file not found");
        return;
    }
    struct stat st;
    if (::fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) ||
        offset > static_cast<uint64_t>(st.st_size) ||
        ::lseek(fd, static_cast<off_t>(offset), SEEK_SET) < 0)
    {
        ::close(fd);
        finish(false, TransferErrorCode::kIOError, "prepare local upload failed");
        return;
    }

    fileFd_ = fd;
    path_ = normalized;
    offset_ = offset;
    fileSize_ = static_cast<uint64_t>(st.st_size);
    sessionTotal_ = fileSize_ - offset;
    transferred_ = 0;
    nextWriteOffset_ = offset;
    pendingDiskBytes_ = 0;
    pendingDiskOps_ = 0;
    diskClosing_ = false;
    upload_ = true;
    finished_ = false;
    state_ = State::kClientSendingUpload;

    const std::string extra = protocol::encodeExtra(authToken_, normalized);
    sendFrame(MessageType::kUploadReq, extra, nullptr, 0, offset, fileSize_);
    conn_->setWriteCompleteCallback(
        [self = shared_from_this()](const TcpConnectionPtr &) { self->onWriteComplete(); });
    reportProgress(true);
    pumpClientUpload();
}

void TransferSession::pumpClientUpload()
{
    if (state_ != State::kClientSendingUpload || !conn_ || !conn_->connected() ||
        conn_->isSendingFile() || transferred_ >= sessionTotal_)
    {
        return;
    }
    // One range per connection; session keeps fileFd_ alive (no dup).
    const size_t count = static_cast<size_t>(sessionTotal_ - transferred_);
    conn_->sendFile(fileFd_, static_cast<off_t>(offset_ + transferred_), count, false);
    transferred_ += count;
    reportProgress(true);
}

void TransferSession::startDownload(const std::string &remoteRelPath,
                                    const std::string &localPath,
                                    uint64_t offset,
                                    uint64_t length)
{
    if (role_ != Role::kClient || state_ != State::kIdle)
    {
        finish(false, TransferErrorCode::kBusy, "cannot start download");
        return;
    }
    std::string normalized;
    if (!protocol::normalizeRelPath(remoteRelPath, &normalized))
    {
        finish(false, TransferErrorCode::kBadPath, "invalid remote path");
        return;
    }

    // A ranged first part shares a pre-sized file with other connections; it
    // must not truncate data those connections may already have written.
    const int flags = O_RDWR | O_CREAT | (offset == 0 && length == 0 ? O_TRUNC : 0);
    const int fd = ::open(localPath.c_str(), flags, 0644);
    if (fd < 0 || (offset > 0 && ::lseek(fd, static_cast<off_t>(offset), SEEK_SET) < 0))
    {
        if (fd >= 0)
        {
            ::close(fd);
        }
        finish(false, TransferErrorCode::kIOError, "open local failed");
        return;
    }

    fileFd_ = fd;
    path_ = normalized;
    offset_ = offset;
    fileSize_ = 0;
    sessionTotal_ = 0;
    transferred_ = 0;
    nextWriteOffset_ = offset;
    pendingDiskBytes_ = 0;
    pendingDiskOps_ = 0;
    diskClosing_ = false;
    upload_ = false;
    finished_ = false;
    state_ = State::kClientWaitDownloadResp;

    const std::string extra = protocol::encodeExtra(authToken_, normalized);
    sendFrame(MessageType::kDownloadReq, extra, nullptr, length, offset, 0);
    reportProgress(true);
}

void TransferSession::startStat(const std::string &remoteRelPath,
                                std::function<void(bool, uint64_t, const std::string &)> cb)
{
    if (role_ != Role::kClient || state_ != State::kIdle)
    {
        if (cb)
        {
            cb(false, 0, "busy");
        }
        return;
    }
    std::string normalized;
    if (!protocol::normalizeRelPath(remoteRelPath, &normalized))
    {
        if (cb)
        {
            cb(false, 0, "bad path");
        }
        return;
    }
    finished_ = false;
    state_ = State::kClientWaitStatResp;
    statCallback_ = std::move(cb);
    const std::string extra = protocol::encodeExtra(authToken_, normalized);
    sendFrame(MessageType::kStatReq, extra, nullptr, 0, 0, 0);
}

} // namespace transport
