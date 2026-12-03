#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "TimerId.h"
#include "async/AsyncSocket.h"
#include "async/IoTypes.h"
#include "async/SocketTaskScope.h"
#include "noncopyable.h"
#ifdef CLDT_USE_COROUTINES
#include "async/coroutine/OwnedTask.h"
#endif

class EventLoop;

namespace transport
{
namespace middleware
{

// Single TLS terminator session on the TLS EventLoop. Owns SSL* and both
// sockets; handshake/read/write retry state is serialized by the owning reactor.
class TlsSession : public std::enable_shared_from_this<TlsSession>, noncopyable
{
public:
    using ClosedCallback = std::function<void(std::shared_ptr<TlsSession>)>;

    enum class Phase
    {
        Accepted = 0,
        Handshaking,
        BackendConnecting,
        Relaying,
        Closing,
        Closed
    };

    // How a peer direction ended. Used for half-close policy (not metrics alone).
    enum class PeerEof
    {
        None = 0,
        CleanTls, // SSL_ERROR_ZERO_RETURN / close_notify
        TcpEof,   // orderly TCP FIN / read EOF
        Reset,    // RST / hard error
        Cancelled
    };

    static std::shared_ptr<TlsSession> create(EventLoop *loop,
                                             void *sslCtx,
                                             int clientFd,
                                             std::string backendIp,
                                             uint16_t backendPort,
                                             unsigned handshakeTimeoutMs,
                                             size_t bufferHighWater,
                                             size_t bufferLowWater,
                                             ClosedCallback onClosed,
                                             std::shared_ptr<void> bufferLease = {});

    ~TlsSession();

    void start();
    void close();
    uint64_t id() const { return id_; }
    Phase phase() const { return state_; }
#ifdef CLDT_USE_COROUTINES
    async::TaskResult taskResult() const { return sessionTask_ ? sessionTask_.result() : async::TaskResult::Failed; }
#endif

private:
    using State = Phase;

    TlsSession(EventLoop *loop,
               void *sslCtx,
               int clientFd,
               std::string backendIp,
               uint16_t backendPort,
               unsigned handshakeTimeoutMs,
               size_t bufferHighWater,
               size_t bufferLowWater,
               ClosedCallback onClosed,
               std::shared_ptr<void> bufferLease);

    void driveTls();
    void startBackendConnect();
    void onBackendConnected(std::shared_ptr<async::AsyncSocket> sock, async::IoResult result);
    void pumpClientToBackend();
    void scheduleClientRead();
    void scheduleBackendRead();
    void flushToBackend();
    void flushToClient();
    void applyBackpressure();
    void maybeHalfCloseBackendWrite();
    bool bothDirectionsSettled() const;
    void noteClientEof(PeerEof kind);
    void noteBackendEof(PeerEof kind);
    void enterClosing();
    void finishClosed();
    void armHandshakeDeadline();
    void waitClient(bool writing, async::Deadline deadline, async::IoCompletion done);
    bool fillSslWriteStaging();
#ifdef CLDT_USE_COROUTINES
    async::OwnedTask run();
#endif

    EventLoop *loop_;
    void *sslCtx_;
    void *ssl_ = nullptr; // SSL*
    std::shared_ptr<async::AsyncSocket> client_;
    std::shared_ptr<async::AsyncSocket> backend_;
    std::string backendIp_;
    uint16_t backendPort_;
    unsigned handshakeTimeoutMs_;
    size_t highWater_;
    size_t lowWater_;
    ClosedCallback onClosed_;
    State state_ = State::Accepted;
    uint64_t id_;
    TimerId handshakeTimer_;
    async::Cancellation sessionCancel_;
    std::shared_ptr<async::SocketTaskScope> socketTasks_ = std::make_shared<async::SocketTaskScope>(sessionCancel_);

    std::shared_ptr<void> bufferLease_;
    std::vector<char> toBackend_;
    std::vector<char> toClient_;
    size_t toBackendOff_ = 0;
    size_t toClientOff_ = 0;

    bool clientReadPending_ = false;
    bool backendReadPending_ = false;
    bool clientWritePending_ = false;
    bool backendWritePending_ = false;
    bool sslWantRead_ = false;
    bool sslWantWrite_ = false;
    bool handshakeDone_ = false;
    bool clientEof_ = false;
    bool backendEof_ = false;
    bool backendWriteShutdown_ = false;
    bool driving_ = false;
    bool writeWantRead_ = false;
    PeerEof clientEofKind_ = PeerEof::None;
    PeerEof backendEofKind_ = PeerEof::None;
    size_t sslWriteLength_ = 0;
    std::vector<char> backendReadBuffer_;
    std::vector<char> sslReadBuffer_; // stable SSL_read WANT_WRITE retry storage
    std::vector<char> sslWriteBuf_; // stable SSL_write retry staging (OpenSSL contract)
#ifdef CLDT_USE_COROUTINES
    async::OwnedTask sessionTask_;
#endif

    static std::atomic_uint64_t nextId_;
};

} // namespace middleware
} // namespace transport
