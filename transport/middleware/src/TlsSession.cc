#include "TlsSession.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <sys/socket.h>
#include <openssl/err.h>
#include <openssl/ssl.h>

#include "EventLoop.h"
#include "Logger.h"
#include "async/SocketIo.h"
#ifdef CLDT_USE_COROUTINES
#include "async/coroutine/CoroutineSocket.h"
#endif

namespace transport
{
namespace middleware
{

std::atomic_uint64_t TlsSession::nextId_{1};

namespace
{
constexpr size_t kIoChunk = 16 * 1024;
constexpr size_t kCloseFlushBudget = 4 * kIoChunk;
}

std::shared_ptr<TlsSession> TlsSession::create(EventLoop *loop,
                                              void *sslCtx,
                                              int clientFd,
                                              std::string backendIp,
                                              uint16_t backendPort,
                                              unsigned handshakeTimeoutMs,
                                              size_t bufferHighWater,
                                              size_t bufferLowWater,
                                              ClosedCallback onClosed,
                                              std::shared_ptr<void> bufferLease)
{
    return std::shared_ptr<TlsSession>(new TlsSession(loop,
                                                      sslCtx,
                                                      clientFd,
                                                      std::move(backendIp),
                                                      backendPort,
                                                      handshakeTimeoutMs,
                                                      bufferHighWater,
                                                      bufferLowWater,
                                                      std::move(onClosed),
                                                      std::move(bufferLease)));
}

TlsSession::TlsSession(EventLoop *loop,
                       void *sslCtx,
                       int clientFd,
                       std::string backendIp,
                       uint16_t backendPort,
                       unsigned handshakeTimeoutMs,
                       size_t bufferHighWater,
                       size_t bufferLowWater,
                       ClosedCallback onClosed,
                       std::shared_ptr<void> bufferLease)
    : loop_(loop)
    , sslCtx_(sslCtx)
    , backendIp_(std::move(backendIp))
    , backendPort_(backendPort)
    , handshakeTimeoutMs_(handshakeTimeoutMs ? handshakeTimeoutMs : 5000)
    , highWater_(bufferHighWater ? bufferHighWater : 256 * 1024)
    , lowWater_(bufferLowWater ? bufferLowWater : 64 * 1024)
    , onClosed_(std::move(onClosed))
    , id_(nextId_.fetch_add(1))
    , bufferLease_(std::move(bufferLease))
{
    client_ = async::AsyncSocket::adopt(loop_, clientFd);
    sslWriteBuf_.resize(kIoChunk);
}

TlsSession::~TlsSession()
{
    if (ssl_)
    {
        SSL_free(static_cast<SSL *>(ssl_));
        ssl_ = nullptr;
    }
}

void TlsSession::noteClientEof(PeerEof kind)
{
    if (clientEof_) return;
    clientEof_ = true;
    clientEofKind_ = kind;
}

void TlsSession::noteBackendEof(PeerEof kind)
{
    if (backendEof_) return;
    backendEof_ = true;
    backendEofKind_ = kind;
}

bool TlsSession::bothDirectionsSettled() const
{
    return clientEof_ && backendEof_ && toBackend_.size() <= toBackendOff_ && toClient_.size() <= toClientOff_ &&
           sslWriteLength_ == 0;
}

void TlsSession::maybeHalfCloseBackendWrite()
{
    if (backendWriteShutdown_ || !backend_ || !clientEof_) return;
    if (toBackend_.size() > toBackendOff_) return;
    backendWriteShutdown_ = true;
    backend_->shutdownWrite();
}

bool TlsSession::fillSslWriteStaging()
{
    if (sslWriteLength_) return true;
    if (toClientOff_ >= toClient_.size()) return false;
    const size_t n = std::min(toClient_.size() - toClientOff_, sslWriteBuf_.size());
    std::memcpy(sslWriteBuf_.data(), toClient_.data() + toClientOff_, n);
    sslWriteLength_ = n;
    return true;
}

void TlsSession::start()
{
    if (!client_ || !sslCtx_)
    {
        enterClosing();
        return;
    }
    SSL *ssl = SSL_new(static_cast<SSL_CTX *>(sslCtx_));
    if (!ssl)
    {
        enterClosing();
        return;
    }
    SSL_set_fd(ssl, client_->fd());
    SSL_set_accept_state(ssl);
    // Keep SSL_write buffer address/length stable across WANT_* retries.
    ssl_ = ssl;
    state_ = State::Handshaking;
    armHandshakeDeadline();
#ifdef CLDT_USE_COROUTINES
    sessionTask_ = run();
    sessionTask_.bindScope(socketTasks_, sessionCancel_);
    std::weak_ptr<TlsSession> weak = shared_from_this();
    sessionTask_.setOnFinished([weak] {
        if (auto self = weak.lock())
        {
            if (self->state_ != State::Closed && self->state_ != State::Closing)
                self->enterClosing();
            // Do not destroy an OwnedTask from its final_suspend callback.
            // The next reactor turn is after handle.resume() has returned.
            self->loop_->queueInLoop([weak] {
                if(auto session=weak.lock())session->sessionTask_.destroy();
            });
        }
    });
    sessionTask_.resume();
#else
    driveTls();
#endif
}

void TlsSession::armHandshakeDeadline()
{
    std::weak_ptr<TlsSession> weak = shared_from_this();
    handshakeTimer_ = loop_->runAfter(handshakeTimeoutMs_ / 1000.0, [weak] {
        if (auto self = weak.lock())
        {
            if (self->state_ == State::Handshaking || self->state_ == State::BackendConnecting)
                self->enterClosing();
        }
    });
}

void TlsSession::driveTls()
{
    if (driving_ || state_ == State::Closing || state_ == State::Closed) return;
    driving_ = true;
    SSL *ssl = static_cast<SSL *>(ssl_);
    while (state_ == State::Handshaking && ssl)
    {
        ERR_clear_error();
        const int rc = SSL_accept(ssl);
        if (rc == 1)
        {
            handshakeDone_ = true;
            if (handshakeTimer_.timer())
            {
                loop_->cancel(handshakeTimer_);
                handshakeTimer_ = TimerId();
            }
            state_ = State::BackendConnecting;
            startBackendConnect();
            break;
        }
        const int err = SSL_get_error(ssl, rc);
        if (err == SSL_ERROR_WANT_READ)
        {
            sslWantRead_ = true;
            sslWantWrite_ = false;
            if (!clientReadPending_)
            {
                clientReadPending_ = true;
                std::weak_ptr<TlsSession> weak = shared_from_this();
                waitClient(false, async::deadlineAfter(handshakeTimeoutMs_), [weak](async::IoResult r) {
                    if (auto self = weak.lock())
                    {
                        self->clientReadPending_ = false;
                        if (!r.ok() && r.error != async::IoError::kCancelled)
                            self->enterClosing();
                        else
                            self->driveTls();
                    }
                });
            }
            break;
        }
        if (err == SSL_ERROR_WANT_WRITE)
        {
            sslWantWrite_ = true;
            sslWantRead_ = false;
            if (!clientWritePending_)
            {
                clientWritePending_ = true;
                std::weak_ptr<TlsSession> weak = shared_from_this();
                waitClient(true, async::deadlineAfter(handshakeTimeoutMs_), [weak](async::IoResult r) {
                    if (auto self = weak.lock())
                    {
                        self->clientWritePending_ = false;
                        if (!r.ok() && r.error != async::IoError::kCancelled)
                            self->enterClosing();
                        else
                            self->driveTls();
                    }
                });
            }
            break;
        }
        enterClosing();
        break;
    }

    if (state_ == State::Relaying) pumpClientToBackend();
    driving_ = false;
}

void TlsSession::startBackendConnect()
{
    std::weak_ptr<TlsSession> weak = shared_from_this();
    async::socketConnect(
        loop_,
        backendIp_,
        backendPort_,
        async::deadlineAfter(handshakeTimeoutMs_),
        sessionCancel_,
        [weak, lease = socketTasks_->enter()](std::shared_ptr<async::AsyncSocket> sock, async::IoResult r) mutable {
            if (auto self = weak.lock()) self->onBackendConnected(std::move(sock), r);
            else if (sock)
                sock->close();
            lease.reset();
        });
}

void TlsSession::onBackendConnected(std::shared_ptr<async::AsyncSocket> sock, async::IoResult result)
{
    if (state_ != State::BackendConnecting)
    {
        if (sock) sock->close();
        return;
    }
    if (!result.ok() || !sock)
    {
        enterClosing();
        return;
    }
    backend_ = std::move(sock);
    toBackend_.reserve(highWater_ + kIoChunk);
    toClient_.reserve(2 * highWater_ + 2 * kIoChunk);
    backendReadBuffer_.resize(kIoChunk);
    state_ = State::Relaying;
    scheduleClientRead();
    scheduleBackendRead();
    driveTls();
    if (ssl_ && SSL_pending(static_cast<SSL *>(ssl_)) > 0) pumpClientToBackend();
}

void TlsSession::scheduleClientRead()
{
    if (state_ != State::Relaying || clientReadPending_ || clientEof_) return;
    if (backendWritePending_ || toBackend_.size() - toBackendOff_ >= highWater_) return;
    clientReadPending_ = true;
    std::weak_ptr<TlsSession> weak = shared_from_this();
    waitClient(false, async::deadlineNever(), [weak](async::IoResult r) {
        if (auto self = weak.lock())
        {
            self->clientReadPending_ = false;
            if (r.error == async::IoError::kCancelled) return;
            if (!r.ok() && r.error != async::IoError::kEof)
            {
                self->noteClientEof(PeerEof::Reset);
                self->enterClosing();
                return;
            }
            if (r.error == async::IoError::kEof) self->noteClientEof(PeerEof::TcpEof);
            if (self->writeWantRead_)
            {
                self->clientWritePending_ = false;
                self->flushToClient();
            }
            if (!self->clientWritePending_) self->pumpClientToBackend();
            if (self->state_ == State::Relaying) self->scheduleClientRead();
        }
    });
}

void TlsSession::scheduleBackendRead()
{
    if (state_ != State::Relaying || backendReadPending_ || backendEof_ || !backend_) return;
    if (toClient_.size() - toClientOff_ >= highWater_) return;
    backendReadPending_ = true;
    if (backendReadBuffer_.empty()) backendReadBuffer_.resize(kIoChunk);
    auto lifetime = shared_from_this();
    std::weak_ptr<TlsSession> weak = shared_from_this();
    auto completed = [weak, lifetime](async::IoResult r) {
        if (auto self = weak.lock())
        {
            self->backendReadPending_ = false;
            if (r.error == async::IoError::kCancelled) return;
            if (r.error == async::IoError::kEof || r.bytes == 0)
            {
                self->noteBackendEof(PeerEof::TcpEof);
                self->flushToClient();
                if (self->bothDirectionsSettled()) self->enterClosing();
                return;
            }
            if (!r.ok())
            {
                self->noteBackendEof(PeerEof::Reset);
                self->enterClosing();
                return;
            }
            self->toClient_.insert(self->toClient_.end(),
                                   self->backendReadBuffer_.data(),
                                   self->backendReadBuffer_.data() + r.bytes);
            self->flushToClient();
            self->applyBackpressure();
            if (self->state_ == State::Relaying) self->scheduleBackendRead();
        }
    };
    async::socketRead(backend_,
                      backendReadBuffer_.data(),
                      backendReadBuffer_.size(),
                      async::deadlineNever(),
                      sessionCancel_,
                      socketTasks_->track(std::move(completed)));
}

void TlsSession::pumpClientToBackend()
{
    if (state_ != State::Relaying || !ssl_ || backendWritePending_ || sslWriteLength_) return;
    SSL *ssl = static_cast<SSL *>(ssl_);
    char tmp[kIoChunk];
    size_t budget = 4 * kIoChunk;
    for (;;)
    {
        if (budget == 0) break;
        if (toBackend_.size() - toBackendOff_ >= highWater_) break;
        ERR_clear_error();
        const int n = SSL_read(ssl, tmp, sizeof(tmp));
        if (n > 0)
        {
            toBackend_.insert(toBackend_.end(), tmp, tmp + n);
            budget = budget > static_cast<size_t>(n) ? budget - static_cast<size_t>(n) : 0;
            continue;
        }
        const int err = SSL_get_error(ssl, n);
        if (err == SSL_ERROR_WANT_READ)
        {
            sslWantRead_ = true;
            break;
        }
        if (err == SSL_ERROR_WANT_WRITE)
        {
            sslWantWrite_ = true;
            if (!clientWritePending_)
            {
                clientWritePending_ = true;
                std::weak_ptr<TlsSession> weak = shared_from_this();
                waitClient(true, async::deadlineNever(), [weak](async::IoResult r) {
                    if (auto self = weak.lock())
                    {
                        self->clientWritePending_ = false;
                        self->sslWantWrite_ = false;
                        if (r.ok()) self->pumpClientToBackend();
                        else if (r.error != async::IoError::kCancelled) self->enterClosing();
                    }
                });
            }
            break;
        }
        if (err == SSL_ERROR_ZERO_RETURN)
        {
            noteClientEof(PeerEof::CleanTls);
            break;
        }
        noteClientEof(PeerEof::Reset);
        enterClosing();
        return;
    }
    flushToBackend();
    applyBackpressure();
    maybeHalfCloseBackendWrite();
    if (bothDirectionsSettled()) enterClosing();
}

void TlsSession::flushToBackend()
{
    if (!backend_ || backendWritePending_) return;
    if (toBackendOff_ >= toBackend_.size())
    {
        toBackend_.clear();
        toBackendOff_ = 0;
        maybeHalfCloseBackendWrite();
        return;
    }
    backendWritePending_ = true;
    const char *p = toBackend_.data() + toBackendOff_;
    const size_t n = toBackend_.size() - toBackendOff_;
    std::weak_ptr<TlsSession> weak = shared_from_this();
    async::socketWrite(backend_, p, n, async::deadlineNever(), sessionCancel_,
                       socketTasks_->track([weak](async::IoResult r) {
                           if (auto self = weak.lock())
                           {
                               self->backendWritePending_ = false;
                               if (!r.ok())
                               {
                                   if (r.error != async::IoError::kCancelled) self->enterClosing();
                                   return;
                               }
                               self->toBackendOff_ += r.bytes;
                               if (self->toBackendOff_ >= self->toBackend_.size())
                               {
                                   self->toBackend_.clear();
                                   self->toBackendOff_ = 0;
                               }
                               self->applyBackpressure();
                               self->maybeHalfCloseBackendWrite();
                               if (self->toBackendOff_ < self->toBackend_.size())
                                   self->flushToBackend();
                               else if (self->bothDirectionsSettled())
                                   self->enterClosing();
                               else
                               {
                                   if (self->ssl_ && SSL_pending(static_cast<SSL *>(self->ssl_)) > 0)
                                       self->pumpClientToBackend();
                                   self->scheduleClientRead();
                               }
                           }
                       }));
}

void TlsSession::flushToClient()
{
    if (!ssl_ || clientWritePending_ || state_ != State::Relaying) return;
    if (toClientOff_ >= toClient_.size() && sslWriteLength_ == 0)
    {
        toClient_.clear();
        toClientOff_ = 0;
        return;
    }
    SSL *ssl = static_cast<SSL *>(ssl_);
    if (!fillSslWriteStaging()) return;
    ERR_clear_error();
    const int w = SSL_write(ssl, sslWriteBuf_.data(), static_cast<int>(sslWriteLength_));
    if (w > 0)
    {
        const size_t wrote = static_cast<size_t>(w);
        sslWriteLength_ = 0;
        writeWantRead_ = false;
        toClientOff_ += wrote;
        if (toClientOff_ >= toClient_.size())
        {
            toClient_.clear();
            toClientOff_ = 0;
        }
        else if (toClientOff_ >= highWater_)
        {
            toClient_.erase(toClient_.begin(), toClient_.begin() + static_cast<std::ptrdiff_t>(toClientOff_));
            toClientOff_ = 0;
        }
        applyBackpressure();
        if (toClientOff_ < toClient_.size())
        {
            std::weak_ptr<TlsSession> weak = shared_from_this();
            loop_->queueInLoop([weak] {
                if (auto self = weak.lock()) self->flushToClient();
            });
        }
        else if (bothDirectionsSettled())
            enterClosing();
        else
            scheduleBackendRead();
        return;
    }
    const int err = SSL_get_error(ssl, w);
    if (err == SSL_ERROR_WANT_WRITE || err == SSL_ERROR_WANT_READ)
    {
        clientWritePending_ = true;
        writeWantRead_ = err == SSL_ERROR_WANT_READ;
        std::weak_ptr<TlsSession> weak = shared_from_this();
        auto cont = [weak](async::IoResult r) {
            if (auto self = weak.lock())
            {
                self->clientWritePending_ = false;
                if (r.ok()) self->flushToClient();
                else if (r.error != async::IoError::kCancelled) self->enterClosing();
            }
        };
        if (err == SSL_ERROR_WANT_WRITE)
            waitClient(true, async::deadlineNever(), cont);
        else if (!clientReadPending_)
        {
            clientReadPending_ = true;
            waitClient(false, async::deadlineNever(), [weak, cont](async::IoResult r) {
                if (auto self = weak.lock()) self->clientReadPending_ = false;
                cont(r);
            });
        }
        return;
    }
    enterClosing();
}

void TlsSession::applyBackpressure()
{
    if (toBackend_.size() - toBackendOff_ < lowWater_ && state_ == State::Relaying && !clientEof_)
        scheduleClientRead();
    if (toClient_.size() - toClientOff_ < lowWater_ && state_ == State::Relaying && !backendEof_)
        scheduleBackendRead();
}

void TlsSession::close() { enterClosing(); }

void TlsSession::enterClosing()
{
    if (state_ == State::Closing || state_ == State::Closed) return;
    state_ = State::Closing;
#ifdef CLDT_USE_COROUTINES
    std::weak_ptr<TlsSession> weak = shared_from_this();
    sessionTask_.drain([weak] {
        if (auto self = weak.lock())
            self->loop_->queueInLoop([weak] {
                if (auto self = weak.lock()) self->finishClosed();
            });
    });
#endif
    if (handshakeTimer_.timer())
    {
        loop_->cancel(handshakeTimer_);
        handshakeTimer_ = TimerId();
    }
    // Best-effort bounded plaintext/TLS flush before tearing down FDs. WANT_*
    // cannot be waited here; remaining bytes are dropped after this budget.
    if (ssl_ && backend_ && state_ == State::Closing)
    {
        size_t budget = kCloseFlushBudget;
        while (budget > 0 && toBackendOff_ < toBackend_.size() && backend_ && !backend_->closed())
        {
            const char *p = toBackend_.data() + toBackendOff_;
            const size_t n = std::min(toBackend_.size() - toBackendOff_, budget);
            const ssize_t w = ::send(backend_->fd(), p, n, MSG_NOSIGNAL);
            if (w <= 0) break;
            toBackendOff_ += static_cast<size_t>(w);
            budget -= static_cast<size_t>(w);
        }
        SSL *ssl = static_cast<SSL *>(ssl_);
        while (budget > 0 && (sslWriteLength_ > 0 || toClientOff_ < toClient_.size()))
        {
            if (!fillSslWriteStaging()) break;
            ERR_clear_error();
            const int w = SSL_write(ssl, sslWriteBuf_.data(), static_cast<int>(sslWriteLength_));
            if (w <= 0) break;
            sslWriteLength_ = 0;
            toClientOff_ += static_cast<size_t>(w);
            budget = budget > static_cast<size_t>(w) ? budget - static_cast<size_t>(w) : 0;
            if (toClientOff_ >= toClient_.size())
            {
                toClient_.clear();
                toClientOff_ = 0;
            }
        }
        SSL_set_quiet_shutdown(ssl, 1);
        ERR_clear_error();
        SSL_shutdown(ssl);
    }
    else if (ssl_)
    {
        SSL_set_quiet_shutdown(static_cast<SSL *>(ssl_), 1);
        ERR_clear_error();
        SSL_shutdown(static_cast<SSL *>(ssl_));
    }
    if (client_) client_->close();
    if (backend_) backend_->close();
#ifndef CLDT_USE_COROUTINES
    std::weak_ptr<TlsSession> weak = shared_from_this();
    socketTasks_->close([weak] {
        if (auto self = weak.lock())
            self->loop_->queueInLoop([weak] {
                if (auto self = weak.lock()) self->finishClosed();
            });
    });
#endif
}

void TlsSession::waitClient(bool writing, async::Deadline deadline, async::IoCompletion done)
{
    async::socketWait(client_, writing, deadline, sessionCancel_, socketTasks_->track(std::move(done)));
}

void TlsSession::finishClosed()
{
    if (state_ == State::Closed) return;
    state_ = State::Closed;
    if (ssl_)
    {
        SSL_free(static_cast<SSL *>(ssl_));
        ssl_ = nullptr;
    }
    bufferLease_.reset();
    auto cb = std::move(onClosed_);
    onClosed_ = {};
    if (cb) cb(shared_from_this());
}

#ifdef CLDT_USE_COROUTINES
async::OwnedTask TlsSession::run()
{
    auto self = shared_from_this();
    const auto handshakeDeadline = async::deadlineAfter(handshakeTimeoutMs_);
    SSL *ssl = static_cast<SSL *>(ssl_);

    while (state_ == State::Handshaking && ssl && !sessionCancel_.cancelled())
    {
        ERR_clear_error();
        const int rc = SSL_accept(ssl);
        if (rc == 1)
        {
            handshakeDone_ = true;
            if (handshakeTimer_.timer())
            {
                loop_->cancel(handshakeTimer_);
                handshakeTimer_ = TimerId();
            }
            break;
        }
        const int err = SSL_get_error(ssl, rc);
        if (err == SSL_ERROR_WANT_READ)
        {
            auto r = co_await async::waitReadable(client_, handshakeDeadline, sessionCancel_,socketTasks_);
            if (!r.ok())
            {
                enterClosing();
                co_return r.error == async::IoError::kTimeout ? async::TaskResult::TimedOut
                                                             : async::TaskResult::Failed;
            }
            continue;
        }
        if (err == SSL_ERROR_WANT_WRITE)
        {
            auto r = co_await async::waitWritable(client_, handshakeDeadline, sessionCancel_,socketTasks_);
            if (!r.ok())
            {
                enterClosing();
                co_return r.error == async::IoError::kTimeout ? async::TaskResult::TimedOut
                                                             : async::TaskResult::Failed;
            }
            continue;
        }
        enterClosing();
        co_return async::TaskResult::Failed;
    }

    if (state_ != State::Handshaking || sessionCancel_.cancelled())
    {
        enterClosing();
        co_return sessionCancel_.cancelled() ? async::TaskResult::Cancelled : async::TaskResult::Failed;
    }

    state_ = State::BackendConnecting;
    {
        auto connected =
            co_await async::connect(loop_, backendIp_, backendPort_, handshakeDeadline, sessionCancel_,socketTasks_);
        if (!connected.result.ok() || !connected.socket)
        {
            enterClosing();
            const auto e = connected.result.error;
            co_return e == async::IoError::kTimeout     ? async::TaskResult::TimedOut
                   : e == async::IoError::kCancelled    ? async::TaskResult::Cancelled
                                                        : async::TaskResult::Failed;
        }
        backend_ = std::move(connected.socket);
    }
    toBackend_.reserve(highWater_ + kIoChunk);
    toClient_.reserve(2 * highWater_ + 2 * kIoChunk);
    backendReadBuffer_.resize(kIoChunk);
    state_ = State::Relaying;

    bool sslWantClientRead = false;
    bool sslWantClientWrite = false;
    bool sslWriteRetryPending = false;
    bool sslWriteRetryReady = true;
    bool sslWriteNeedsRead = false;
    bool sslWriteNeedsWrite = false;
    bool sslReadRetryWrite = false;
    bool sslReadRetryReady = false;

    while (state_ == State::Relaying && !sessionCancel_.cancelled())
    {
        size_t budget = 4 * kIoChunk;
        sslWantClientRead = false;
        sslWantClientWrite = false;

        // Client → backend: pull decrypted bytes with a per-turn budget. Do not
        // await backend reads here — that would stall uploads when the server is silent.
        while (budget > 0 && ssl && !sslWriteRetryPending &&
               (!sslReadRetryWrite || sslReadRetryReady) && !clientEof_ &&
               toBackend_.size() - toBackendOff_ < highWater_)
        {
            if(sslReadBuffer_.empty())sslReadBuffer_.resize(kIoChunk);
            if(sslReadRetryWrite)sslReadRetryReady=false;
            ERR_clear_error();
            const int n = SSL_read(ssl, sslReadBuffer_.data(), static_cast<int>(sslReadBuffer_.size()));
            if (n > 0)
            {
                sslReadRetryWrite = false;
                sslReadRetryReady = false;
                toBackend_.insert(toBackend_.end(), sslReadBuffer_.data(), sslReadBuffer_.data() + n);
                budget = budget > static_cast<size_t>(n) ? budget - static_cast<size_t>(n) : 0;
                if (SSL_pending(ssl) > 0 && budget > 0) continue;
                break;
            }
            const int err = SSL_get_error(ssl, n);
            if (err == SSL_ERROR_WANT_READ)
            {
                sslReadRetryWrite = false;
                sslReadRetryReady = false;
                if (SSL_pending(ssl) > 0) continue;
                sslWantClientRead = true;
                break;
            }
            if (err == SSL_ERROR_WANT_WRITE)
            {
                sslWantClientWrite = true;
                sslReadRetryWrite = true;
                sslReadRetryReady = false;
                break;
            }
            if (err == SSL_ERROR_ZERO_RETURN)
            {
                noteClientEof(PeerEof::CleanTls);
                break;
            }
            noteClientEof(PeerEof::Reset);
            enterClosing();
            co_return async::TaskResult::Failed;
        }

        bool backendWantWrite=false;
        bool backendWantRead=false;
        if(state_==State::Relaying && backend_ && toBackendOff_<toBackend_.size()) {
            const auto write=backend_->tryWriteSome(toBackend_.data()+toBackendOff_,toBackend_.size()-toBackendOff_);
            if(write.ok()) {
                toBackendOff_+=write.bytes;
                budget=budget>write.bytes?budget-write.bytes:0;
                if(toBackendOff_>=toBackend_.size()){toBackend_.clear();toBackendOff_=0;}
            } else if(write.error==async::IoError::kWouldBlock)backendWantWrite=true;
            else {enterClosing();co_return write.error==async::IoError::kCancelled?
                async::TaskResult::Cancelled:async::TaskResult::Failed;}
        }
        if(state_==State::Relaying && backend_ && !backendEof_ &&
           toClient_.size()-toClientOff_<highWater_) {
            const auto read=backend_->tryReadSome(backendReadBuffer_.data(),backendReadBuffer_.size());
            if(read.ok()) {
                toClient_.insert(toClient_.end(),backendReadBuffer_.data(),backendReadBuffer_.data()+read.bytes);
                budget=budget>read.bytes?budget-read.bytes:0;
            } else if(read.error==async::IoError::kWouldBlock)backendWantRead=true;
            else if(read.error==async::IoError::kEof)noteBackendEof(PeerEof::TcpEof);
            else {noteBackendEof(PeerEof::Reset);enterClosing();co_return async::TaskResult::Failed;}
        }
        maybeHalfCloseBackendWrite();

        while (state_ == State::Relaying && ssl && !sslReadRetryWrite &&
               (!sslWriteRetryPending || sslWriteRetryReady) &&
               (sslWriteLength_ > 0 || toClientOff_ < toClient_.size()))
        {
            if (!fillSslWriteStaging()) break;
            if(sslWriteRetryPending)sslWriteRetryReady=false;
            ERR_clear_error();
            const int w = SSL_write(ssl, sslWriteBuf_.data(), static_cast<int>(sslWriteLength_));
            if (w > 0)
            {
                sslWriteLength_ = 0;
                sslWriteRetryPending = false;
                sslWriteRetryReady = true;
                sslWriteNeedsRead = false;
                sslWriteNeedsWrite = false;
                toClientOff_ += static_cast<size_t>(w);
                if (toClientOff_ >= toClient_.size())
                {
                    toClient_.clear();
                    toClientOff_ = 0;
                }
                else if (toClientOff_ >= highWater_)
                {
                    toClient_.erase(toClient_.begin(),
                                    toClient_.begin() + static_cast<std::ptrdiff_t>(toClientOff_));
                    toClientOff_ = 0;
                }
                continue;
            }
            const int err = SSL_get_error(ssl, w);
            if (err == SSL_ERROR_WANT_WRITE)
            {
                sslWantClientWrite = true;
                sslWriteRetryPending = true;
                sslWriteRetryReady = false;
                sslWriteNeedsRead = false;
                sslWriteNeedsWrite = true;
                break;
            }
            if (err == SSL_ERROR_WANT_READ)
            {
                sslWantClientRead = true;
                sslWriteRetryPending = true;
                sslWriteRetryReady = false;
                sslWriteNeedsRead = true;
                sslWriteNeedsWrite = false;
                break;
            }
            enterClosing();
            co_return async::TaskResult::Failed;
        }

        if (bothDirectionsSettled())
        {
            enterClosing();
            co_return async::TaskResult::Ok;
        }

        if (ssl && !sslWriteRetryPending && SSL_pending(ssl) > 0 && !clientEof_ &&
            toBackend_.size() - toBackendOff_ < highWater_)
        {
            co_await async::yield(loop_,socketTasks_);
            continue;
        }

        const bool canTakeClient = !clientEof_ && toBackend_.size() - toBackendOff_ < highWater_;
        const bool canTakeBackend = !backendEof_ && toClient_.size() - toClientOff_ < highWater_;
        std::vector<async::ReadyInterest> interests;
        enum class WaitKind { ClientRead,ClientWrite,BackendRead,BackendWrite };
        std::vector<WaitKind> kinds;
        auto add=[&](std::shared_ptr<async::AsyncSocket> socket,bool writing,WaitKind kind) {
            interests.push_back({std::move(socket),writing});kinds.push_back(kind);
        };
        if(((!sslWriteRetryPending && canTakeClient) || sslWantClientRead || sslWriteNeedsRead) && !sslReadRetryWrite)
            add(client_,false,WaitKind::ClientRead);
        if(sslWantClientWrite || sslReadRetryWrite || sslWriteNeedsWrite)
            add(client_,true,WaitKind::ClientWrite);
        if(backendWantRead || (canTakeBackend && toClient_.size()-toClientOff_<highWater_))
            add(backend_,false,WaitKind::BackendRead);
        if(backendWantWrite || toBackendOff_<toBackend_.size())
            add(backend_,true,WaitKind::BackendWrite);
        if(interests.empty()) {
            co_await async::yield(loop_,socketTasks_);
            continue;
        }
        auto ready=co_await async::waitReadyAny(loop_,std::move(interests),async::deadlineNever(),
            sessionCancel_,socketTasks_);
        if(ready.result.error==async::IoError::kCancelled) {
            enterClosing();co_return async::TaskResult::Cancelled;
        }
        if(ready.result.ok() && ready.completed) {
          for(size_t i=0;i<kinds.size();++i) {
            if(!(ready.readyMask & (uint64_t(1)<<i)))continue;
            const auto kind=kinds[i];
            if(kind==WaitKind::ClientWrite && sslReadRetryWrite)sslReadRetryReady=true;
            if(sslWriteRetryPending &&
               ((kind==WaitKind::ClientRead && sslWriteNeedsRead) ||
                (kind==WaitKind::ClientWrite && sslWriteNeedsWrite)))
                sslWriteRetryReady=true;
          }
        }
        if(!ready.result.ok() && ready.completed) {
            const auto kind=kinds[ready.completed-1];
            if(ready.result.error==async::IoError::kEof && kind==WaitKind::ClientRead) {
                noteClientEof(PeerEof::TcpEof);continue;
            }
            if(ready.result.error==async::IoError::kEof && kind==WaitKind::BackendRead) {
                noteBackendEof(PeerEof::TcpEof);continue;
            }
            if(kind==WaitKind::ClientRead)noteClientEof(PeerEof::Reset);
            else if(kind==WaitKind::BackendRead)noteBackendEof(PeerEof::Reset);
            enterClosing();co_return async::TaskResult::Failed;
        }
    }

    enterClosing();
    co_return sessionCancel_.cancelled() ? async::TaskResult::Cancelled : async::TaskResult::Closed;
}
#endif

} // namespace middleware
} // namespace transport
