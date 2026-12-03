#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "Timestamp.h"
#include "TimerId.h"
#include "async/IoTypes.h"
#include "noncopyable.h"

class Channel;
class EventLoop;

namespace transport
{
namespace async
{

// Non-blocking socket owned by one EventLoop. At most one read and one write
// outstanding. Submit/close and buffer ownership belong to that reactor;
// completions are queued, including immediate read/write and connect errors.
class AsyncSocket : public std::enable_shared_from_this<AsyncSocket>, noncopyable
{
public:
    static std::shared_ptr<AsyncSocket> adopt(EventLoop *loop, int fd);

    // Creates a non-blocking socket and connects; completion reports connect result.
    // On success the same shared_ptr is ready for read/write; on failure fd is closed.
    static void connect(EventLoop *loop,
                        const std::string &ip,
                        uint16_t port,
                        Deadline deadline,
                        Cancellation cancel,
                        std::function<void(std::shared_ptr<AsyncSocket>, IoResult)> done);

    ~AsyncSocket();

    EventLoop *loop() const { return loop_; }
    int fd() const { return fd_; }
    bool closed() const { return closed_; }

    void readSome(void *buf, size_t capacity, Deadline deadline, Cancellation cancel, IoCompletion done);
    void writeSome(const void *buf, size_t len, Deadline deadline, Cancellation cancel, IoCompletion done);
    void waitReadable(Deadline deadline, Cancellation cancel, IoCompletion done);
    void waitWritable(Deadline deadline, Cancellation cancel, IoCompletion done);
    // Reactor-thread-only nonblocking probe. Returns kWouldBlock on EAGAIN.
    IoResult tryReadSome(void *buffer,size_t capacity);
    IoResult tryWriteSome(const void *buffer,size_t size);

    // Half-close the write side (SHUT_WR). Read side remains usable until EOF/close.
    void shutdownWrite();
    void close();

private:
    enum class OpKind
    {
        kNone,
        kRead,
        kWrite,
        kWaitRead,
        kWaitWrite,
        kConnect
    };

    struct Pending
    {
        OpKind kind = OpKind::kNone;
        uint64_t generation = 0;
        void *buf = nullptr;
        const void *cbuf = nullptr;
        size_t len = 0;
        Deadline deadline = deadlineNever();
        Cancellation cancel;
        IoCompletion completion;
        TimerId timer;
        bool active = false;
        uint64_t cancellationId = 0;
    };

    AsyncSocket(EventLoop *loop, int fd);
    void bindChannel();
    void onRead(Timestamp);
    void onWrite();
    void onCloseOrError();
    void tryCompleteRead();
    void tryCompleteWrite();
    void finishOp(Pending *op, IoResult result);
    void armDeadline(Pending *op);
    void clearDeadline(Pending *op);
    void updateInterest();
    bool beginOp(Pending *slot, OpKind kind, IoCompletion done);
    void queueCompletion(IoCompletion cb, IoResult result);

    EventLoop *loop_;
    int fd_;
    bool closed_ = false;
    bool connecting_ = false;
    std::unique_ptr<Channel> channel_;
    Pending readOp_;
    Pending writeOp_;
    uint64_t nextGeneration_ = 1;
    std::function<void(std::shared_ptr<AsyncSocket>, IoResult)> connectDone_;
    std::shared_ptr<AsyncSocket> connectHold_;
};

} // namespace async
} // namespace transport
