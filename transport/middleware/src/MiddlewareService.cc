#include "MiddlewareService.h"

#include <cstdio>
#include <sstream>

#include "Buffer.h"
#include "EventLoop.h"
#include "DiskIoPool.h"
#include "XmdMemory.h"
#include <sys/statvfs.h>
#include <sys/stat.h>
#include <stdexcept>
#include <unistd.h>
#include "InetAddress.h"
#include "Logger.h"
#include "TcpConnection.h"

namespace transport
{
namespace middleware
{
namespace
{

std::string jsonString(const std::string &value)
{
    std::string out = "\"";
    const char *hex = "0123456789abcdef";
    for (unsigned char c : value)
    {
        if (c == '"' || c == '\\') { out += '\\'; out += c; }
        else if (c < 32) { out += "\\u00"; out += hex[c >> 4]; out += hex[c & 15]; }
        else out += c;
    }
    return out + '"';
}

void appendHttp(std::string *out, int code, const char *reason, const std::string &body, const char *ctype)
{
    char hdr[256];
    std::snprintf(hdr,
                  sizeof(hdr),
                  "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                  code,
                  reason,
                  ctype,
                  body.size());
    out->assign(hdr);
    out->append(body);
}

} // namespace

MiddlewareService::MiddlewareService(EventLoop *loop, MiddlewareConfig config)
    : loop_(loop)
    , config_(std::move(config))
{
    std::string error;
    if (!validateConfig(config_, &error)) throw std::invalid_argument(error);
    if (config_.advertiseDataIp.empty()) config_.advertiseDataIp = config_.bindIp;
    if (config_.advertiseStatusIp.empty()) config_.advertiseStatusIp = config_.statusBindIp;
    if (config_.nodeId.empty() && !config_.redisHost.empty())
    {
        char host[256];
        ::gethostname(host, sizeof(host));
        config_.nodeId = std::string(host) + "-" + std::to_string(config_.port);
    }

    InetAddress dataAddr(config_.port, config_.bindIp);
    transfer_.reset(new FileTransferServer(loop_, dataAddr, config_.rootDir, "CldtMiddleware"));
    transfer_->setThreadNum(config_.ioThreads);
    transfer_->setIdleTimeoutSec(config_.idleTimeoutSec);
    transfer_->setMaxConnections(config_.maxConnections);
    transfer_->setMaxUploadBytes(config_.maxUploadBytes);
    tasks_ = std::make_shared<TaskRegistry>(config_.taskCapacity, config_.taskRetentionSec);

    if (!config_.redisHost.empty())
    {
        ClusterNode self;
        self.id = config_.nodeId;
        self.dataIp = config_.advertiseDataIp;
        self.dataPort = config_.port;
        self.statusIp = config_.advertiseStatusIp;
        self.statusPort = config_.statusPort;
        self.replicaPort = config_.tlsEnable?config_.tlsPort:config_.port;
        self.replicaTls = config_.tlsEnable;
        self.replicas = config_.clusterReplicas;
        if(config_.clusterReplicas)self.storageId=ClusterStorage::storageIdentity(config_.rootDir);
        cluster_ = std::make_shared<ClusterMembership>(config_.nodeId,
                                                       self,
                                                       config_.redisHost,
                                                       config_.redisPort,
                                                       config_.redisPassword,
                                                       config_.redisDb,
                                                       config_.redisIoTimeoutMs,
                                                       config_.clusterLeaseSec);
        if(config_.clusterReplicas)storage_=std::make_shared<ClusterStorage>(config_,cluster_);
    }

    const auto tasks = tasks_;
    const auto cluster = cluster_;
    const auto storage = storage_;
    const auto replicaToken = config_.clusterToken;
    transfer_->setSessionCallback([tasks, cluster, storage, replicaToken](const std::shared_ptr<TransferSession> &s) {
        if(storage)s->setStorageBackend(storage,replicaToken);
        if (cluster)
        {
            s->setPathAdmit([cluster](const std::string &path, std::string *reject) {
                ClusterNode owner;
                if (!cluster->ownerForPath(path, &owner))
                {
                    if (reject) *reject = "invalid path or cluster unavailable";
                    return false;
                }
                if (cluster->isLocalOwner(path)) return true;
                if (reject)
                {
                    *reject = "not path owner; use GET /owner?path=... -> " + owner.dataIp + ":" +
                              std::to_string(owner.dataPort);
                }
                return false;
            });
        }
        tasks->attach(s);
    });
    if (!config_.authToken.empty()) transfer_->setAuthToken(config_.authToken);
    if (config_.logTransfers)
    {
        transfer_->setDoneCallback([](bool ok, TransferErrorCode code, const std::string &msg) {
            LOG_INFO("middleware transfer done ok=%d code=%d msg=%s\n",
                     ok ? 1 : 0,
                     static_cast<int>(code),
                     msg.c_str());
        });
    }

    if (config_.statusPort > 0)
    {
        InetAddress statusAddr(config_.statusPort, config_.statusBindIp);
        statusServer_.reset(new TcpServer(loop_, statusAddr, "CldtMiddlewareStatus"));
        statusServer_->setConnectionCallback(
            std::bind(&MiddlewareService::onStatusConnection, this, std::placeholders::_1));
        statusServer_->setMessageCallback(
            std::bind(&MiddlewareService::onStatusMessage,
                      this,
                      std::placeholders::_1,
                      std::placeholders::_2,
                      std::placeholders::_3));
    }

    if (config_.tlsEnable)
    {
        tlsProxy_.reset(new MiddlewareTlsProxy(config_.tlsBindIp,
                                               config_.tlsPort,
                                               config_.bindIp,
                                               config_.port,
                                               config_.tlsCertFile,
                                               config_.tlsKeyFile,
                                               config_.tlsMaxSessions,
                                               config_.tlsHandshakeTimeoutMs,config_.tlsBufferBudgetBytes));
    }
}

MiddlewareService::~MiddlewareService()
{
    {
        std::lock_guard<std::mutex> lock(controlMutex_);
        controlStop_ = true;
        controlQueue_.clear();
    }
    controlCv_.notify_all();
    for (auto &worker : controlWorkers_) if (worker.joinable()) worker.join();
    if (tlsProxy_) tlsProxy_->stop();
    if (storage_) storage_->stop();
    if (cluster_) cluster_->stop();
    statusServer_.reset();
    for (const auto &entry : statusConnections_) loop_->cancel(entry.second);
}

void MiddlewareService::start()
{
    if (config_.requireAuth && config_.authToken.empty())
    {
        LOG_FATAL("middleware require_auth=1 but auth_token is empty\n");
    }
    if (cluster_)
    {
        std::string err;
        if (!cluster_->start(&err)) LOG_FATAL("cluster start failed: %s\n", err.c_str());
        tasks_->enableRedis(config_.redisHost,
                            config_.redisPort,
                            config_.redisPassword,
                            config_.redisDb,
                            config_.redisIoTimeoutMs,
                            config_.nodeId);
    }
    transfer_->start();
    if(storage_)storage_->start();
    if (statusServer_)
    {
        statusServer_->start();
        LOG_INFO("middleware status listen=%s:%u\n",
                 config_.statusBindIp.c_str(),
                 static_cast<unsigned>(config_.statusPort));
    }
    if (tlsProxy_)
    {
        std::string err;
        if (!tlsProxy_->start(&err)) LOG_FATAL("TLS terminator failed: %s\n", err.c_str());
    }
    LOG_INFO("middleware data listen=%s:%u root=%s threads=%d auth=%s maxConn=%zu tls=%d cluster=%d\n",
             config_.bindIp.c_str(),
             static_cast<unsigned>(config_.port),
             config_.rootDir.c_str(),
             config_.ioThreads,
             config_.authToken.empty() ? "off" : "on",
             config_.maxConnections,
             config_.tlsEnable ? 1 : 0,
             cluster_ ? 1 : 0);
}

void MiddlewareService::drain()
{
    draining_ = true;
    transfer_->stopAccepting();
}

void MiddlewareService::onStatusConnection(const TcpConnectionPtr &conn)
{
    if (!conn->connected())
    {
        auto it = statusConnections_.find(conn->name());
        if (it != statusConnections_.end())
        { loop_->cancel(it->second); statusConnections_.erase(it); }
        return;
    }
    if (statusConnections_.size() >= config_.statusMaxConnections)
    { conn->forceClose(); return; }
    std::weak_ptr<TcpConnection> weak = conn;
    statusConnections_[conn->name()] = loop_->runAfter(config_.statusTimeoutSec, [weak] {
        if (auto peer = weak.lock()) peer->forceClose();
    });
}

void MiddlewareService::onStatusMessage(const TcpConnectionPtr &conn, Buffer *buf, Timestamp)
{
    if (!statusConnections_.count(conn->name())) { conn->forceClose(); return; }
    if (conn->getContext()) { buf->retrieveAll(); return; }
    if (buf->readableBytes() > 8192)
    {
        std::string response;
        appendHttp(&response, 431, "Request Header Fields Too Large", "header too large\n", "text/plain");
        conn->setContext(std::make_shared<bool>(true));
        conn->send(response); conn->shutdown(); return;
    }
    const std::string peek(buf->peek(), buf->readableBytes());
    if (peek.find("\r\n\r\n") == std::string::npos && buf->readableBytes() < 8192)
    {
        return;
    }
    const std::string req = buf->retrieveAllAsString();
    // Keep reading enabled so peer EOF releases its connection slot promptly.
    conn->setContext(std::make_shared<bool>(true));
    handleStatusRequest(conn, req);
}

void MiddlewareService::handleStatusRequest(const TcpConnectionPtr &conn, const std::string &request)
{
    std::string path, method, version;
    std::istringstream firstLine(request.substr(0, request.find("\r\n")));
    firstLine >> method >> path >> version;
    std::string trailing;
    const bool valid = !path.empty() && path[0] == '/' &&
        (version == "HTTP/1.0" || version == "HTTP/1.1") && !(firstLine >> trailing);
    if (valid && (path == "/tasks" || path.compare(0, 7, "/tasks/") == 0 || path.compare(0, 7, "/tasks?") == 0 ||
                  path == "/owner" || path.compare(0, 7, "/owner?") == 0))
    { dispatchTaskRequest(conn, method, path, request); return; }
    if (!valid || method != "GET")
    {
        std::string response;
        appendHttp(&response, valid ? 405 : 400, valid ? "Method Not Allowed" : "Bad Request",
                   "invalid request\n", "text/plain");
        conn->send(response); conn->shutdown(); return;
    }
    const auto query = path.find('?');
    if (query != std::string::npos) path.resize(query);

    std::string resp;
    if (path == "/health" || path == "/healthz")
    {
        const std::string health = renderHealth();
        const bool ready = health == "ok\n";
        appendHttp(&resp, ready ? 200 : 503, ready ? "OK" : "Service Unavailable",
                   health, "text/plain; charset=utf-8");
    }
    else if (path == "/metrics")
    {
        appendHttp(&resp, 200, "OK", renderMetrics(), "text/plain; version=0.0.4");
    }
    else if (path == "/status" || path == "/")
    {
        appendHttp(&resp, 200, "OK", renderStatus(), "application/json");
    }
    else
    {
        appendHttp(&resp, 404, "Not Found", "not found\n", "text/plain; charset=utf-8");
    }
    conn->send(resp);
    conn->shutdown();
}

std::string MiddlewareService::renderHealth() const
{
    if (draining_) return "draining\n";
    struct stat directory{};
    struct statvfs fs{};
    if (::stat(config_.rootDir.c_str(), &directory) != 0 || !S_ISDIR(directory.st_mode) ||
        ::access(config_.rootDir.c_str(), R_OK | W_OK | X_OK) != 0 ||
        ::statvfs(config_.rootDir.c_str(), &fs) != 0 || !fs.f_bavail || !fs.f_favail)
        return "storage unavailable\n";
    return "ok\n";
}

std::string MiddlewareService::renderMetrics() const
{
    const auto s = transfer_->stats();
    const auto disk = DiskIoPool::instance().stats();
    std::ostringstream os;
    os << "# HELP cldt_middleware_active_connections Active CLDT connections\n"
       << "# TYPE cldt_middleware_active_connections gauge\n"
       << "cldt_middleware_active_connections " << s.activeConnections << "\n"
       << "# HELP cldt_middleware_accepted_connections Accepted connections\n"
       << "# TYPE cldt_middleware_accepted_connections counter\n"
       << "cldt_middleware_accepted_connections " << s.acceptedConnections << "\n"
       << "# HELP cldt_middleware_rejected_connections Rejected by max_connections\n"
       << "# TYPE cldt_middleware_rejected_connections counter\n"
       << "cldt_middleware_rejected_connections " << s.rejectedConnections << "\n"
       << "# HELP cldt_middleware_transfers_ok Successful transfers\n"
       << "# TYPE cldt_middleware_transfers_ok counter\n"
       << "cldt_middleware_transfers_ok " << s.transfersOk << "\n"
       << "# HELP cldt_middleware_transfers_fail Failed transfers\n"
       << "# TYPE cldt_middleware_transfers_fail counter\n"
       << "cldt_middleware_transfers_fail " << s.transfersFail << "\n"
       << "# HELP cldt_middleware_bytes_transferred Bytes reported on successful transfers\n"
       << "# TYPE cldt_middleware_bytes_transferred counter\n"
       << "cldt_middleware_bytes_transferred " << s.bytesTransferred << "\n";
    os << "# TYPE cldt_disk_pending_bytes gauge\ncldt_disk_pending_bytes " << disk.bytes << '\n'
       << "# TYPE cldt_disk_pending_ops gauge\ncldt_disk_pending_ops " << disk.ops << '\n'
       << "# TYPE cldt_disk_capacity_rejections counter\ncldt_disk_capacity_rejections " << disk.capacityRejections << '\n';
    if (tlsProxy_)
    {
        os << "cldt_tls_buffer_reserved_bytes " << tlsProxy_->bufferReserved() << '\n'
           << "cldt_tls_buffer_budget_bytes " << tlsProxy_->bufferLimit() << '\n'
           << "cldt_tls_buffer_rejections " << tlsProxy_->bufferRejections() << '\n'
           << "cldt_tls_sessions_active " << tlsProxy_->activeSessions() << '\n'
           << "cldt_tls_sessions_handshaking " << tlsProxy_->sessionsHandshaking() << '\n'
           << "cldt_tls_sessions_relaying " << tlsProxy_->sessionsRelaying() << '\n'
           << "cldt_tls_sessions_closing " << tlsProxy_->sessionsClosing() << '\n';
    }
    if(storage_)os << "cldt_storage_commits " << storage_->commits() << '\n'
        << "cldt_storage_repairs " << storage_->repairs() << '\n'
        << "cldt_storage_failures " << storage_->failures() << '\n';
    return os.str();
}

std::string MiddlewareService::renderStatus() const
{
    const auto s = transfer_->stats();
    const auto disk = DiskIoPool::instance().stats();
    const auto memory = xmd_memoryPool::MemoryPool::stats();
    std::ostringstream os;
    os << "{"
       << "\"service\":\"cldt-middleware\","
       << "\"bind_ip\":" << jsonString(config_.bindIp) << ","
       << "\"port\":" << config_.port << ","
       << "\"root_dir\":" << jsonString(config_.rootDir) << ","
       << "\"auth\":" << (config_.authToken.empty() ? "false" : "true") << ","
       << "\"max_connections\":" << config_.maxConnections << ","
       << "\"max_upload_bytes\":" << config_.maxUploadBytes << ","
       << "\"active_connections\":" << s.activeConnections << ","
       << "\"accepted_connections\":" << s.acceptedConnections << ","
       << "\"rejected_connections\":" << s.rejectedConnections << ","
       << "\"transfers_ok\":" << s.transfersOk << ","
       << "\"transfers_fail\":" << s.transfersFail << ","
       << "\"bytes_transferred\":" << s.bytesTransferred << ','
       << "\"disk_pending_bytes\":" << disk.bytes << ','
       << "\"disk_pending_ops\":" << disk.ops << ','
       << "\"disk_capacity_rejections\":" << disk.capacityRejections << ','
       << "\"pool_live_allocs\":" << memory.liveAllocs << ','
       << "\"pool_reserved_bytes\":" << memory.reservedBytes << ','
       << "\"pool_cached_page_bytes\":" << memory.cachedPageBytes << ','
       << "\"tls_enable\":" << (config_.tlsEnable ? "true" : "false") << ','
       << "\"tls_buffer_reserved_bytes\":" << (tlsProxy_ ? tlsProxy_->bufferReserved() : 0) << ','
       << "\"tls_buffer_budget_bytes\":" << config_.tlsBufferBudgetBytes << ','
       << "\"tls_buffer_rejections\":" << (tlsProxy_ ? tlsProxy_->bufferRejections() : 0) << ','
       << "\"tls_sessions_active\":" << (tlsProxy_ ? tlsProxy_->activeSessions() : 0) << ','
       << "\"tls_sessions_handshaking\":" << (tlsProxy_ ? tlsProxy_->sessionsHandshaking() : 0) << ','
       << "\"tls_sessions_relaying\":" << (tlsProxy_ ? tlsProxy_->sessionsRelaying() : 0) << ','
       << "\"tls_sessions_closing\":" << (tlsProxy_ ? tlsProxy_->sessionsClosing() : 0) << ','
       << "\"tls_port\":" << config_.tlsPort << ','
       << "\"cluster\":" << (cluster_ ? "true" : "false") << ','
       << "\"cluster_replicas\":" << config_.clusterReplicas << ','
       << "\"node_id\":" << jsonString(config_.nodeId)
       << "}\n";
    return os.str();
}

} // namespace middleware
} // namespace transport
