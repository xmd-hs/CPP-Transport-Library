#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "TcpServer.h"
#include "TransferCallbacks.h"
#include "TransferSession.h"
#include "noncopyable.h"

namespace transport
{

struct TransferServerStats
{
    uint64_t activeConnections = 0;
    uint64_t acceptedConnections = 0;
    uint64_t rejectedConnections = 0;
    uint64_t transfersOk = 0;
    uint64_t transfersFail = 0;
    uint64_t bytesTransferred = 0;
};

class FileTransferServer : noncopyable
{
public:
    FileTransferServer(EventLoop *loop,
                       const InetAddress &listenAddr,
                       std::string rootDir,
                       const std::string &nameArg = "FileTransferServer");

    void setThreadNum(int numThreads) { server_.setThreadNum(numThreads); }
    void setAuthToken(const std::string &token) { authToken_ = token; }
    void setIdleTimeoutSec(double sec) { idleTimeoutSec_ = sec; }
    // 0 = unlimited (default). Over-limit peers are force-closed before a session starts.
    void setMaxConnections(size_t n) { maxConnections_ = n; }
    // 0 = unlimited (default). Applied to each new server session.
    void setMaxUploadBytes(uint64_t bytes) { maxUploadBytes_ = bytes; }
    void setProgressCallback(const TransferProgressCallback &cb) { progressCallback_ = cb; }
    void setDoneCallback(const TransferDoneCallback &cb) { doneCallback_ = cb; }
    // Optional per-session instrumentation, configured before start().
    void setSessionCallback(std::function<void(const std::shared_ptr<TransferSession> &)> cb)
    { sessionCallback_ = std::move(cb); }
    void start();
    void stopAccepting() { server_.stopAccepting(); }

    TransferServerStats stats() const;

private:
    void onConnection(const TcpConnectionPtr &conn);
    void onMessage(const TcpConnectionPtr &conn, Buffer *buf, Timestamp);
    void onSessionDone(bool ok, TransferErrorCode code, const std::string &msg, uint64_t bytes);

    TcpServer server_;
    std::string rootDir_;
    std::string authToken_;
    double idleTimeoutSec_;
    size_t maxConnections_;
    uint64_t maxUploadBytes_;
    TransferProgressCallback progressCallback_;
    TransferDoneCallback doneCallback_;
    std::function<void(const std::shared_ptr<TransferSession> &)> sessionCallback_;

    std::atomic<uint64_t> activeConnections_;
    std::atomic<uint64_t> acceptedConnections_;
    std::atomic<uint64_t> rejectedConnections_;
    std::atomic<uint64_t> transfersOk_;
    std::atomic<uint64_t> transfersFail_;
    std::atomic<uint64_t> bytesTransferred_;
};

} // namespace transport
