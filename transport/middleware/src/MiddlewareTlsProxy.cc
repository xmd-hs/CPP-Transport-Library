#include "MiddlewareTlsProxy.h"

#include <condition_variable>
#include <mutex>
#include <thread>
#include <unistd.h>
#include <vector>
#include <signal.h>
#include <pthread.h>

#include <openssl/err.h>
#include <openssl/ssl.h>

#include "Acceptor.h"
#include "EventLoop.h"
#include "EventLoopThread.h"
#include "InetAddress.h"
#include "Logger.h"
#include "TlsSession.h"

namespace transport
{
namespace middleware
{

MiddlewareTlsProxy::MiddlewareTlsProxy(std::string bindIp,
                                       uint16_t tlsPort,
                                       std::string backendIp,
                                       uint16_t backendPort,
                                       std::string certFile,
                                       std::string keyFile,
                                       size_t maxSessions,
                                       unsigned handshakeTimeoutMs,size_t bufferBudgetBytes)
    : bindIp_(std::move(bindIp))
    , tlsPort_(tlsPort)
    , backendIp_(std::move(backendIp))
    , backendPort_(backendPort)
    , certFile_(std::move(certFile))
    , keyFile_(std::move(keyFile))
    , maxSessions_(maxSessions ? maxSessions : 64)
    , handshakeTimeoutMs_(handshakeTimeoutMs ? handshakeTimeoutMs : 5000)
    , bufferBudget_(std::make_shared<TlsBufferBudget>(bufferBudgetBytes))
{
}

MiddlewareTlsProxy::~MiddlewareTlsProxy() { stop(); }

bool MiddlewareTlsProxy::start(std::string *err)
{
    if (loopThread_)
    {
        if (err) *err = "TLS proxy already started";
        return false;
    }
    SSL_library_init();
    SSL_load_error_strings();
    OpenSSL_add_ssl_algorithms();

    SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx)
    {
        if (err) *err = "SSL_CTX_new failed";
        return false;
    }
    if (SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) != 1 ||
        SSL_CTX_use_certificate_chain_file(ctx, certFile_.c_str()) != 1 ||
        SSL_CTX_use_PrivateKey_file(ctx, keyFile_.c_str(), SSL_FILETYPE_PEM) != 1 ||
        SSL_CTX_check_private_key(ctx) != 1)
    {
        if (err) *err = "TLS cert/key load failed";
        SSL_CTX_free(ctx);
        return false;
    }
    SSL_CTX_set_options(ctx, SSL_OP_NO_COMPRESSION);
    sslCtx_ = ctx;
    stopping_.store(false);

    loopThread_.reset(new EventLoopThread([](EventLoop *) {
        sigset_t signals;
        sigemptyset(&signals);sigaddset(&signals,SIGPIPE);
        pthread_sigmask(SIG_BLOCK,&signals,nullptr);
    }, "tls-terminator"));
    loop_ = loopThread_->startLoop();
    if (!loop_)
    {
        if (err) *err = "TLS EventLoopThread failed";
        SSL_CTX_free(ctx);
        sslCtx_ = nullptr;
        loopThread_.reset();
        return false;
    }

    std::mutex m;
    std::condition_variable cv;
    bool done = false;
    bool ok = false;
    std::string localErr;
    loop_->runInLoop([this, &ok, &localErr, &m, &cv, &done] {
        try
        {
            InetAddress addr(tlsPort_, bindIp_);
            acceptor_.reset(new Acceptor(loop_, addr, false));
            acceptor_->setNewConnectionCallback(
                [this](int fd, const InetAddress &peer) { onNewConnection(fd, peer); });
            acceptor_->listen();
            ok = true;
        }
        catch (const std::exception &ex)
        {
            localErr = ex.what();
            ok = false;
        }
        catch (...)
        {
            localErr = "tls acceptor failed";
            ok = false;
        }
        std::lock_guard<std::mutex> lock(m);
        done = true;
        cv.notify_one();
    });
    {
        std::unique_lock<std::mutex> lock(m);
        cv.wait(lock, [&done] { return done; });
    }

    if (!ok)
    {
        if (err) *err = localErr.empty() ? "tls bind/listen failed" : localErr;
        stop();
        return false;
    }

    LOG_INFO("middleware TLS terminator (reactor) listen=%s:%u -> %s:%u max_sessions=%zu handshake_ms=%u\n",
             bindIp_.c_str(),
             static_cast<unsigned>(tlsPort_),
             backendIp_.c_str(),
             static_cast<unsigned>(backendPort_),
             maxSessions_,
             handshakeTimeoutMs_);
    return true;
}

void MiddlewareTlsProxy::onNewConnection(int sockfd, const InetAddress &)
{
    if (stopping_.load())
    {
        ::close(sockfd);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (sessions_.size() >= maxSessions_)
        {
            ::close(sockfd);
            return;
        }
    }

    auto lease=bufferBudget_->acquire(3*bufferHighWater_+4*16*1024);
    if(!lease){::close(sockfd);return;}
    auto session = TlsSession::create(
        loop_,
        sslCtx_,
        sockfd,
        backendIp_,
        backendPort_,
        handshakeTimeoutMs_,
        bufferHighWater_,
        bufferLowWater_,
        [this](std::shared_ptr<TlsSession> s) { removeSession(s); },std::move(lease));
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_.load() || sessions_.size() >= maxSessions_)
        {
            session->close();
            return;
        }
        sessions_[session->id()] = session;
    }
    session->start();
}

void MiddlewareTlsProxy::removeSession(const std::shared_ptr<TlsSession> &session)
{
    if (!session) return;
    std::lock_guard<std::mutex> lock(mutex_);
    sessions_.erase(session->id());
    if(sessions_.empty())sessionsClosed_.notify_all();
}

size_t MiddlewareTlsProxy::activeSessions() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return sessions_.size();
}

namespace
{
size_t countPhase(const std::unordered_map<uint64_t, std::shared_ptr<TlsSession>> &sessions,
                  TlsSession::Phase phase)
{
    size_t n = 0;
    for (const auto &kv : sessions)
    {
        if (kv.second && kv.second->phase() == phase) ++n;
    }
    return n;
}
} // namespace

size_t MiddlewareTlsProxy::sessionsHandshaking() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return countPhase(sessions_, TlsSession::Phase::Handshaking) +
           countPhase(sessions_, TlsSession::Phase::BackendConnecting) +
           countPhase(sessions_, TlsSession::Phase::Accepted);
}

size_t MiddlewareTlsProxy::sessionsRelaying() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return countPhase(sessions_, TlsSession::Phase::Relaying);
}

size_t MiddlewareTlsProxy::sessionsClosing() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return countPhase(sessions_, TlsSession::Phase::Closing);
}

void MiddlewareTlsProxy::stop()
{
    stopping_.store(true);
    if (!loopThread_)
    {
        if (sslCtx_)
        {
            SSL_CTX_free(static_cast<SSL_CTX *>(sslCtx_));
            sslCtx_ = nullptr;
        }
        return;
    }

    if (loop_)
    {
        std::mutex m;
        std::condition_variable cv;
        bool done = false;
        loop_->runInLoop([this, &m, &cv, &done] {
            if (acceptor_)
            {
                acceptor_->stop();
                acceptor_.reset();
            }
            std::vector<std::shared_ptr<TlsSession>> copy;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (auto &kv : sessions_) copy.push_back(kv.second);
            }
            for (auto &s : copy)
                if (s) s->close();
            std::lock_guard<std::mutex> lock(m);
            done = true;
            cv.notify_one();
        });
        {
            std::unique_lock<std::mutex> lock(m);
            cv.wait(lock, [&done] { return done; });
        }
        {
            // Session destruction stays on the reactor; never force-clear the
            // map from the stopping thread while queued I/O is still settling.
            std::unique_lock<std::mutex> lock(mutex_);
            sessionsClosed_.wait(lock,[this]{return sessions_.empty();});
        }
        loop_->quit();
        loop_ = nullptr;
    }

    loopThread_.reset();
    if (sslCtx_)
    {
        SSL_CTX_free(static_cast<SSL_CTX *>(sslCtx_));
        sslCtx_ = nullptr;
    }
}

} // namespace middleware
} // namespace transport
