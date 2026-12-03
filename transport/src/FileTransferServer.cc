#include "FileTransferServer.h"

#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "Logger.h"

namespace transport
{
namespace
{

void ensureDir(const std::string &dir)
{
    if (dir.empty())
    {
        return;
    }
    struct stat st;
    if (::stat(dir.c_str(), &st) == 0)
    {
        return;
    }
    std::string cur;
    for (size_t i = 0; i < dir.size(); ++i)
    {
        cur.push_back(dir[i]);
        if (dir[i] == '/' || i + 1 == dir.size())
        {
            if (cur == "/" || cur.empty())
            {
                continue;
            }
            ::mkdir(cur.c_str(), 0755);
        }
    }
}

} // namespace

FileTransferServer::FileTransferServer(EventLoop *loop,
                                       const InetAddress &listenAddr,
                                       std::string rootDir,
                                       const std::string &nameArg)
    : server_(loop, listenAddr, nameArg)
    , rootDir_(std::move(rootDir))
    , idleTimeoutSec_(60.0)
    , maxConnections_(0)
    , maxUploadBytes_(0)
    , activeConnections_(0)
    , acceptedConnections_(0)
    , rejectedConnections_(0)
    , transfersOk_(0)
    , transfersFail_(0)
    , bytesTransferred_(0)
{
    ensureDir(rootDir_);
    cleanupAtomicUploads(rootDir_);
    server_.setConnectionCallback(
        std::bind(&FileTransferServer::onConnection, this, std::placeholders::_1));
    server_.setMessageCallback(
        std::bind(&FileTransferServer::onMessage,
                  this,
                  std::placeholders::_1,
                  std::placeholders::_2,
                  std::placeholders::_3));
}

void FileTransferServer::start()
{
    LOG_INFO("FileTransferServer start root=%s idle=%.1fs auth=%s maxConn=%zu maxUpload=%llu\n",
             rootDir_.c_str(),
             idleTimeoutSec_,
             authToken_.empty() ? "off" : "on",
             maxConnections_,
             static_cast<unsigned long long>(maxUploadBytes_));
    server_.start();
}

TransferServerStats FileTransferServer::stats() const
{
    TransferServerStats out;
    out.activeConnections = activeConnections_.load(std::memory_order_relaxed);
    out.acceptedConnections = acceptedConnections_.load(std::memory_order_relaxed);
    out.rejectedConnections = rejectedConnections_.load(std::memory_order_relaxed);
    out.transfersOk = transfersOk_.load(std::memory_order_relaxed);
    out.transfersFail = transfersFail_.load(std::memory_order_relaxed);
    out.bytesTransferred = bytesTransferred_.load(std::memory_order_relaxed);
    return out;
}

void FileTransferServer::onConnection(const TcpConnectionPtr &conn)
{
    if (conn->connected())
    {
        if (maxConnections_ > 0)
        {
            uint64_t cur = activeConnections_.load(std::memory_order_relaxed);
            while (cur < maxConnections_)
            {
                if (activeConnections_.compare_exchange_weak(
                        cur, cur + 1, std::memory_order_acq_rel, std::memory_order_relaxed))
                {
                    goto accepted;
                }
            }
            rejectedConnections_.fetch_add(1, std::memory_order_relaxed);
            LOG_INFO("reject connection name=%s active=%llu max=%zu\n",
                     conn->name().c_str(),
                     static_cast<unsigned long long>(cur),
                     maxConnections_);
            conn->forceClose();
            return;
        }
        activeConnections_.fetch_add(1, std::memory_order_relaxed);

    accepted:
        acceptedConnections_.fetch_add(1, std::memory_order_relaxed);
        auto session = makePoolShared<TransferSession>(
            TransferSession::Role::kServer, conn, rootDir_, authToken_, idleTimeoutSec_);
        if (maxUploadBytes_ > 0)
        {
            session->setMaxUploadBytes(maxUploadBytes_);
        }
        if (progressCallback_)
        {
            session->setProgressCallback(progressCallback_);
        }
        std::weak_ptr<TransferSession> weakSession = session;
        session->setDoneCallback(
            [this, weakSession](bool ok, TransferErrorCode code, const std::string &msg) {
                uint64_t bytes = 0;
                if (auto locked = weakSession.lock())
                {
                    bytes = locked->transferredBytes();
                }
                onSessionDone(ok, code, msg, bytes);
            });
        session->startIdleGuard();
        if (sessionCallback_) sessionCallback_(session);
        conn->setContext(session);
    }
    else
    {
        auto session = conn->getContext<TransferSession>();
        if (session)
        {
            session->onClosed();
            // Only accepted sessions bump the counter; rejected peers never set context.
            uint64_t prev = activeConnections_.fetch_sub(1, std::memory_order_relaxed);
            if (prev == 0)
            {
                activeConnections_.store(0, std::memory_order_relaxed);
            }
        }
        conn->setContext(std::shared_ptr<void>());
    }
}

void FileTransferServer::onSessionDone(bool ok,
                                       TransferErrorCode code,
                                       const std::string &msg,
                                       uint64_t bytes)
{
    if (ok)
    {
        transfersOk_.fetch_add(1, std::memory_order_relaxed);
        if (bytes > 0)
        {
            bytesTransferred_.fetch_add(bytes, std::memory_order_relaxed);
        }
    }
    else
    {
        transfersFail_.fetch_add(1, std::memory_order_relaxed);
    }
    if (doneCallback_)
    {
        doneCallback_(ok, code, msg);
    }
}

void FileTransferServer::onMessage(const TcpConnectionPtr &conn, Buffer *buf, Timestamp)
{
    auto session = conn->getContext<TransferSession>();
    if (session)
    {
        session->onMessage(buf);
    }
}

} // namespace transport
