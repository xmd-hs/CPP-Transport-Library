#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <string>
#include <unordered_map>

#include "noncopyable.h"
#include "TlsBufferBudget.h"

class Acceptor;
class EventLoop;
class EventLoopThread;
class InetAddress;

namespace transport
{
namespace middleware
{

class TlsSession;

// In-process OpenSSL TLS terminator on a dedicated EventLoopThread.
// Clients speak TLS on tls_port; plaintext is relayed to the local CLDT data port.
class MiddlewareTlsProxy : noncopyable
{
public:
    MiddlewareTlsProxy(std::string bindIp,
                       uint16_t tlsPort,
                       std::string backendIp,
                       uint16_t backendPort,
                       std::string certFile,
                       std::string keyFile,
                       size_t maxSessions = 64,
                       unsigned handshakeTimeoutMs = 5000,
                       size_t bufferBudgetBytes = 64 * 1024 * 1024);
    ~MiddlewareTlsProxy();

    bool start(std::string *err);
    void stop();

    size_t activeSessions() const;
    size_t sessionsHandshaking() const;
    size_t sessionsRelaying() const;
    size_t sessionsClosing() const;
    size_t bufferReserved() const{return bufferBudget_->used();}
    size_t bufferLimit() const{return bufferBudget_->limit();}
    uint64_t bufferRejections() const{return bufferBudget_->rejected();}

private:
    void onNewConnection(int sockfd, const InetAddress &peer);
    void removeSession(const std::shared_ptr<TlsSession> &session);

    std::string bindIp_;
    uint16_t tlsPort_;
    std::string backendIp_;
    uint16_t backendPort_;
    std::string certFile_;
    std::string keyFile_;
    size_t maxSessions_;
    unsigned handshakeTimeoutMs_;
    size_t bufferHighWater_ = 256 * 1024;
    size_t bufferLowWater_ = 64 * 1024;
    std::shared_ptr<TlsBufferBudget> bufferBudget_;

    void *sslCtx_ = nullptr; // SSL_CTX*
    std::unique_ptr<EventLoopThread> loopThread_;
    EventLoop *loop_ = nullptr;
    std::unique_ptr<Acceptor> acceptor_;
    mutable std::mutex mutex_;
    std::condition_variable sessionsClosed_;
    std::unordered_map<uint64_t, std::shared_ptr<TlsSession>> sessions_;
    std::atomic_bool stopping_{false};
};

} // namespace middleware
} // namespace transport
