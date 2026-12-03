#include "async/AsyncSocket.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include "Channel.h"
#include "EventLoop.h"
#include "Logger.h"

namespace transport
{
namespace async
{
namespace
{

int setNonBlock(int fd)
{
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    return ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

double secondsUntil(Deadline deadline)
{
    if (deadline == deadlineNever()) return 86400.0 * 365;
    const auto now = SteadyClock::now();
    if (deadline <= now) return 0.0;
    return std::chrono::duration<double>(deadline - now).count();
}

} // namespace

std::shared_ptr<AsyncSocket> AsyncSocket::adopt(EventLoop *loop, int fd)
{
    if (!loop || fd < 0) return {};
    if (setNonBlock(fd) < 0) { ::close(fd); return {}; }
    auto sock = std::shared_ptr<AsyncSocket>(new AsyncSocket(loop, fd));
    sock->bindChannel();
    return sock;
}

void AsyncSocket::connect(EventLoop *loop,
                          const std::string &ip,
                          uint16_t port,
                          Deadline deadline,
                          Cancellation cancel,
                          std::function<void(std::shared_ptr<AsyncSocket>, IoResult)> done)
{
    if (!loop || !done)
    {
        if (done) done({}, IoResult{0, IoError::kConnectFailed, EINVAL});
        return;
    }
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
    {
        const int error=errno;
        loop->queueInLoop([done=std::move(done),error] {done({},IoResult{0,IoError::kConnectFailed,error});});
        return;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (::inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1)
    {
        ::close(fd);
        loop->queueInLoop([done=std::move(done)] {done({},IoResult{0,IoError::kConnectFailed,EINVAL});});
        return;
    }
    auto sock = std::shared_ptr<AsyncSocket>(new AsyncSocket(loop, fd));
    sock->connecting_ = true;
    sock->connectHold_ = sock;
    sock->connectDone_ = std::move(done);
    sock->bindChannel();

    const int rc = ::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
    if (rc == 0)
    {
        sock->connecting_ = false;
        sock->connectHold_.reset();
        auto cb = std::move(sock->connectDone_);
        sock->connectDone_ = {};
        loop->queueInLoop([sock, cb = std::move(cb)]() mutable {
            if (cb) cb(sock, IoResult{});
        });
        return;
    }
    if (errno != EINPROGRESS)
    {
        const int err = errno;
        sock->connecting_ = false;
        sock->connectHold_.reset();
        auto cb = std::move(sock->connectDone_);
        sock->connectDone_ = {};
        sock->close();
        loop->queueInLoop([cb = std::move(cb), err]() mutable {
            if (cb) cb({}, IoResult{0, IoError::kConnectFailed, err});
        });
        return;
    }

    // Outstanding connect uses the write slot (POLLOUT).
    if (!sock->beginOp(&sock->writeOp_, OpKind::kConnect, {}))
    {
        sock->connecting_ = false;
        sock->connectHold_.reset();
        auto cb = std::move(sock->connectDone_);
        sock->connectDone_ = {};
        sock->close();
        loop->queueInLoop([cb = std::move(cb)]() mutable {
            if (cb) cb({}, IoResult{0, IoError::kBusy, 0});
        });
        return;
    }
    sock->writeOp_.deadline = deadline;
    sock->writeOp_.cancel = cancel;
    sock->armDeadline(&sock->writeOp_);
    sock->updateInterest();
}

AsyncSocket::AsyncSocket(EventLoop *loop, int fd)
    : loop_(loop)
    , fd_(fd)
{
}

AsyncSocket::~AsyncSocket()
{
    close();
}

void AsyncSocket::bindChannel()
{
    channel_.reset(new Channel(loop_, fd_));
    std::weak_ptr<AsyncSocket> weak=shared_from_this();
    channel_->setReadCallback([weak](Timestamp t) { if(auto self=weak.lock())self->onRead(t); });
    channel_->setWriteCallback([weak]() { if(auto self=weak.lock())self->onWrite(); });
    channel_->setCloseCallback([weak]() { if(auto self=weak.lock())self->onCloseOrError(); });
    channel_->setErrorCallback([weak]() { if(auto self=weak.lock())self->onCloseOrError(); });
    channel_->tie(shared_from_this());
}

bool AsyncSocket::beginOp(Pending *slot, OpKind kind, IoCompletion done)
{
    if (closed_)
    {
        if (done) queueCompletion(std::move(done), IoResult{0, IoError::kClosed, 0});
        return false;
    }
    if (slot->active)
    {
        if (done) queueCompletion(std::move(done), IoResult{0, IoError::kBusy, 0});
        return false;
    }
    slot->active = true;
    slot->kind = kind;
    slot->generation = nextGeneration_++;
    slot->completion = std::move(done);
    slot->buf = nullptr;
    slot->cbuf = nullptr;
    slot->len = 0;
    return true;
}

void AsyncSocket::queueCompletion(IoCompletion cb, IoResult result)
{
    if (!cb) return;
    loop_->queueInLoop([cb = std::move(cb), result]() mutable { cb(result); });
}

void AsyncSocket::finishOp(Pending *op, IoResult result)
{
    if (!op->active) return;
    clearDeadline(op);
    op->cancel.unsubscribe(op->cancellationId);
    auto cb = std::move(op->completion);
    *op = Pending{};
    updateInterest();
    // Never invoke completion inline from the submit call stack.
    if (cb) queueCompletion(std::move(cb), result);
}

void AsyncSocket::armDeadline(Pending *op)
{
    clearDeadline(op);
    const auto generation=op->generation;
    std::weak_ptr<AsyncSocket> socket=shared_from_this();
    op->cancellationId=op->cancel.subscribe([socket,op,generation] {
        if(auto self=socket.lock())self->loop_->queueInLoop([socket,op,generation] {
            auto self=socket.lock();
            if(!self || !op->active || op->generation!=generation)return;
            if(op->kind==OpKind::kConnect) {
                auto cb=std::move(self->connectDone_);
                self->finishOp(op,IoResult{0,IoError::kCancelled,0});
                self->close();
                if(cb)cb({},IoResult{0,IoError::kCancelled,0});
            } else self->finishOp(op,IoResult{0,IoError::kCancelled,0});
        });
    });
    if (!op->active || op->deadline == deadlineNever()) return;
    const double delay = secondsUntil(op->deadline);
    const uint64_t gen = op->generation;
    Pending *slot = op;
    std::weak_ptr<AsyncSocket> weak = shared_from_this();
    op->timer = loop_->runAfter(delay, [weak, slot, gen]() {
        auto self = weak.lock();
        if (!self || !slot->active || slot->generation != gen) return;
        if (slot->kind == OpKind::kConnect)
        {
            self->connecting_ = false;
            auto cb = std::move(self->connectDone_);
            self->connectDone_ = {};
            self->finishOp(slot, IoResult{0, IoError::kTimeout, ETIMEDOUT});
            self->close();
            if (cb) cb({}, IoResult{0, IoError::kTimeout, ETIMEDOUT});
            return;
        }
        self->finishOp(slot, IoResult{0, IoError::kTimeout, ETIMEDOUT});
    });
}

void AsyncSocket::clearDeadline(Pending *op)
{
    if (op->timer.timer())
    {
        loop_->cancel(op->timer);
        op->timer = TimerId();
    }
}

void AsyncSocket::updateInterest()
{
    if (!channel_ || closed_) return;
    const bool wantRead = readOp_.active &&
                          (readOp_.kind == OpKind::kRead || readOp_.kind == OpKind::kWaitRead);
    const bool wantWrite = writeOp_.active &&
                           (writeOp_.kind == OpKind::kWrite || writeOp_.kind == OpKind::kWaitWrite ||
                            writeOp_.kind == OpKind::kConnect);
    if (wantRead != channel_->isReading()) {
        if (wantRead) channel_->enableReading(); else channel_->disableReading();
    }
    if (wantWrite != channel_->isWriting()) {
        if (wantWrite) channel_->enableWriting(); else channel_->disableWriting();
    }
}

void AsyncSocket::readSome(void *buf, size_t capacity, Deadline deadline, Cancellation cancel, IoCompletion done)
{
    if (!beginOp(&readOp_, OpKind::kRead, std::move(done))) return;
    readOp_.buf = buf;
    readOp_.len = capacity;
    readOp_.deadline = deadline;
    readOp_.cancel = cancel;
    armDeadline(&readOp_);
    updateInterest();
    tryCompleteRead();
}

void AsyncSocket::writeSome(const void *buf, size_t len, Deadline deadline, Cancellation cancel, IoCompletion done)
{
    if (!beginOp(&writeOp_, OpKind::kWrite, std::move(done))) return;
    writeOp_.cbuf = buf;
    writeOp_.len = len;
    writeOp_.deadline = deadline;
    writeOp_.cancel = cancel;
    armDeadline(&writeOp_);
    updateInterest();
    tryCompleteWrite();
}

void AsyncSocket::waitReadable(Deadline deadline, Cancellation cancel, IoCompletion done)
{
    if (!beginOp(&readOp_, OpKind::kWaitRead, std::move(done))) return;
    readOp_.deadline = deadline;
    readOp_.cancel = cancel;
    armDeadline(&readOp_);
    updateInterest();
}

void AsyncSocket::waitWritable(Deadline deadline, Cancellation cancel, IoCompletion done)
{
    if (!beginOp(&writeOp_, OpKind::kWaitWrite, std::move(done))) return;
    writeOp_.deadline = deadline;
    writeOp_.cancel = cancel;
    armDeadline(&writeOp_);
    updateInterest();
}

IoResult AsyncSocket::tryReadSome(void *buffer,size_t capacity)
{
    if(closed_ || fd_<0)return {0,IoError::kClosed,0};
    for(;;) {
        const auto n=::recv(fd_,buffer,capacity,0);
        if(n>0)return {static_cast<size_t>(n),IoError::kOk,0};
        if(n==0)return {0,IoError::kEof,0};
        if(errno==EINTR)continue;
        if(errno==EAGAIN || errno==EWOULDBLOCK)return {0,IoError::kWouldBlock,errno};
        return {0,IoError::kSystem,errno};
    }
}

IoResult AsyncSocket::tryWriteSome(const void *buffer,size_t size)
{
    if(closed_ || fd_<0)return {0,IoError::kClosed,0};
    for(;;) {
        const auto n=::send(fd_,buffer,size,MSG_NOSIGNAL);
        if(n>0)return {static_cast<size_t>(n),IoError::kOk,0};
        if(n==0)return {0,IoError::kSystem,EIO};
        if(errno==EINTR)continue;
        if(errno==EAGAIN || errno==EWOULDBLOCK)return {0,IoError::kWouldBlock,errno};
        return {0,IoError::kSystem,errno};
    }
}

void AsyncSocket::tryCompleteRead()
{
    if (!readOp_.active) return;
    if(readOp_.deadline!=deadlineNever() && SteadyClock::now()>=readOp_.deadline) {
        finishOp(&readOp_,IoResult{0,IoError::kTimeout,ETIMEDOUT});return;
    }
    if (readOp_.cancel.cancelled())
    {
        finishOp(&readOp_, IoResult{0, IoError::kCancelled, 0});
        return;
    }
    if (readOp_.kind == OpKind::kWaitRead) return; // wait for Channel

    for (;;)
    {
        const ssize_t n = ::recv(fd_, readOp_.buf, readOp_.len, 0);
        if (n > 0)
        {
            finishOp(&readOp_, IoResult{static_cast<size_t>(n), IoError::kOk, 0});
            return;
        }
        if (n == 0)
        {
            finishOp(&readOp_, IoResult{0, IoError::kEof, 0});
            return;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
        {
            updateInterest();
            return;
        }
        finishOp(&readOp_, IoResult{0, IoError::kSystem, errno});
        return;
    }
}

void AsyncSocket::tryCompleteWrite()
{
    if (!writeOp_.active) return;
    if(writeOp_.deadline!=deadlineNever() && SteadyClock::now()>=writeOp_.deadline) {
        finishOp(&writeOp_,IoResult{0,IoError::kTimeout,ETIMEDOUT});return;
    }
    if (writeOp_.cancel.cancelled())
    {
        finishOp(&writeOp_, IoResult{0, IoError::kCancelled, 0});
        return;
    }
    if (writeOp_.kind == OpKind::kWaitWrite || writeOp_.kind == OpKind::kConnect) return;

    for (;;)
    {
        const ssize_t n = ::send(fd_, writeOp_.cbuf, writeOp_.len, MSG_NOSIGNAL);
        if (n > 0)
        {
            finishOp(&writeOp_, IoResult{static_cast<size_t>(n), IoError::kOk, 0});
            return;
        }
        if (n == 0)
        {
            finishOp(&writeOp_, IoResult{0, IoError::kSystem, EIO});
            return;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
        {
            updateInterest();
            return;
        }
        finishOp(&writeOp_, IoResult{0, IoError::kSystem, errno});
        return;
    }
}

void AsyncSocket::onRead(Timestamp)
{
    if (closed_) return;
    if(readOp_.active && readOp_.deadline!=deadlineNever() && SteadyClock::now()>=readOp_.deadline) {
        finishOp(&readOp_,IoResult{0,IoError::kTimeout,ETIMEDOUT});return;
    }
    if (readOp_.active && readOp_.cancel.cancelled())
    {
        finishOp(&readOp_, IoResult{0, IoError::kCancelled, 0});
        return;
    }
    if (readOp_.active && readOp_.kind == OpKind::kWaitRead)
    {
        finishOp(&readOp_, IoResult{});
        return;
    }
    tryCompleteRead();
}

void AsyncSocket::onWrite()
{
    if (closed_) return;
    if (writeOp_.active && writeOp_.kind == OpKind::kConnect)
    {
        int err = 0;
        socklen_t len = sizeof(err);
        if(::getsockopt(fd_, SOL_SOCKET, SO_ERROR, &err, &len)<0)err=errno;
        connecting_ = false;
        auto cb = std::move(connectDone_);
        connectDone_ = {};
        auto hold=std::move(connectHold_);
        const uint64_t gen = writeOp_.generation;
        finishOp(&writeOp_, IoResult{});
        if (err != 0)
        {
            close();
            if (cb) cb({}, IoResult{0, IoError::kConnectFailed, err});
            return;
        }
        (void)gen;
        if (cb) cb(shared_from_this(), IoResult{});
        return;
    }
    if (writeOp_.active && writeOp_.cancel.cancelled())
    {
        finishOp(&writeOp_, IoResult{0, IoError::kCancelled, 0});
        return;
    }
    if (writeOp_.active && writeOp_.kind == OpKind::kWaitWrite)
    {
        finishOp(&writeOp_, IoResult{});
        return;
    }
    tryCompleteWrite();
}

void AsyncSocket::onCloseOrError()
{
    if (closed_) return;
    if (readOp_.active) finishOp(&readOp_, IoResult{0, IoError::kEof, 0});
    if (writeOp_.active)
    {
        if (writeOp_.kind == OpKind::kConnect)
        {
            connecting_ = false;
            auto cb = std::move(connectDone_);
            connectDone_ = {};
            finishOp(&writeOp_, IoResult{0, IoError::kConnectFailed, ECONNRESET});
            if (cb) cb({}, IoResult{0, IoError::kConnectFailed, ECONNRESET});
        }
        else finishOp(&writeOp_, IoResult{0, IoError::kClosed, 0});
    }
    close();
}

void AsyncSocket::shutdownWrite()
{
    if (closed_ || fd_ < 0) return;
    ::shutdown(fd_, SHUT_WR);
}

void AsyncSocket::close()
{
    if (closed_) return;
    closed_ = true;
    auto hold=std::move(connectHold_);
    if (readOp_.active) finishOp(&readOp_, IoResult{0, IoError::kClosed, 0});
    if (writeOp_.active)
    {
        if (writeOp_.kind == OpKind::kConnect && connectDone_)
        {
            auto cb = std::move(connectDone_);
            connectDone_ = {};
            finishOp(&writeOp_, IoResult{0, IoError::kClosed, 0});
            if (cb) cb({}, IoResult{0, IoError::kClosed, 0});
        }
        else finishOp(&writeOp_, IoResult{0, IoError::kClosed, 0});
    }
    if (channel_)
    {
        if(channel_->index()!=-1) {
            channel_->disableAll();
            channel_->remove();
        }
        // Channel may still be in this poll batch, including its own callback.
        // Reclaim only after EventLoop has finished dispatching active channels.
        std::shared_ptr<Channel> retired(channel_.release());
        loop_->queueInLoop([retired] {});
    }
    if (fd_ >= 0)
    {
        ::close(fd_);
        fd_ = -1;
    }
}

} // namespace async
} // namespace transport
