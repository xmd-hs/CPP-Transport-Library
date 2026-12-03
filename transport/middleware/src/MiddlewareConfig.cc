#include "MiddlewareConfig.h"

#include <cctype>
#include <algorithm>
#include <cmath>
#include <arpa/inet.h>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace transport
{
namespace middleware
{
namespace
{

std::string trim(const std::string &s)
{
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b])))
    {
        ++b;
    }
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1])))
    {
        --e;
    }
    return s.substr(b, e - b);
}

bool parseBool(const std::string &v, bool *out)
{
    if (v == "1" || v == "true" || v == "TRUE" || v == "yes" || v == "on")
    {
        *out = true;
        return true;
    }
    if (v == "0" || v == "false" || v == "FALSE" || v == "no" || v == "off")
    {
        *out = false;
        return true;
    }
    return false;
}

bool parseU64(const std::string &v, uint64_t *out)
{
    if (v.empty() || v.find_first_not_of("0123456789") != std::string::npos)
    {
        return false;
    }
    try
    {
        size_t idx = 0;
        unsigned long long x = std::stoull(v, &idx, 10);
        if (idx != v.size())
        {
            return false;
        }
        *out = static_cast<uint64_t>(x);
        return true;
    }
    catch (...)
    {
        return false;
    }
}

bool applyKey(const std::string &key, const std::string &value, MiddlewareConfig *out, std::string *err)
{
    if (key == "bind_ip")
    {
        out->bindIp = value;
        return true;
    }
    if (key == "port")
    {
        uint64_t x = 0;
        if (!parseU64(value, &x) || x == 0 || x > 65535)
        {
            *err = "invalid port";
            return false;
        }
        out->port = static_cast<uint16_t>(x);
        return true;
    }
    if (key == "root_dir")
    {
        out->rootDir = value;
        return true;
    }
    if (key == "io_threads")
    {
        uint64_t x = 0;
        if (!parseU64(value, &x) || x == 0 || x > 256)
        {
            *err = "invalid io_threads";
            return false;
        }
        out->ioThreads = static_cast<int>(x);
        return true;
    }
    if (key == "auth_token")
    {
        out->authToken = value;
        return true;
    }
    if (key == "task_api_token") { out->taskApiToken = value; return true; }
    if (key == "task_capacity" || key == "task_retention_sec")
    {
        uint64_t x = 0;
        if (!parseU64(value, &x) || x == 0 || x > (key == "task_capacity" ? 100000u : 604800u))
        { *err = "invalid " + key; return false; }
        if (key == "task_capacity") out->taskCapacity = static_cast<size_t>(x);
        else out->taskRetentionSec = static_cast<unsigned>(x);
        return true;
    }
    if (key == "require_auth")
    {
        return parseBool(value, &out->requireAuth) ? true : (*err = "invalid require_auth", false);
    }
    if (key == "idle_timeout_sec")
    {
        try
        {
            size_t used = 0;
            out->idleTimeoutSec = std::stod(value, &used);
            if (used != value.size() || !std::isfinite(out->idleTimeoutSec) ||
                out->idleTimeoutSec < 0 || out->idleTimeoutSec > 86400)
            {
                *err = "invalid idle_timeout_sec";
                return false;
            }
            return true;
        }
        catch (...)
        {
            *err = "invalid idle_timeout_sec";
            return false;
        }
    }
    if (key == "max_connections")
    {
        uint64_t x = 0;
        if (!parseU64(value, &x))
        {
            *err = "invalid max_connections";
            return false;
        }
        out->maxConnections = static_cast<size_t>(x);
        return true;
    }
    if (key == "max_upload_bytes")
    {
        uint64_t x = 0;
        if (!parseU64(value, &x))
        {
            *err = "invalid max_upload_bytes";
            return false;
        }
        out->maxUploadBytes = x;
        return true;
    }
    if (key == "status_bind_ip")
    {
        out->statusBindIp = value;
        return true;
    }
    if (key == "status_port")
    {
        uint64_t x = 0;
        if (!parseU64(value, &x) || x > 65535)
        {
            *err = "invalid status_port";
            return false;
        }
        out->statusPort = static_cast<uint16_t>(x);
        return true;
    }
    if (key == "log_transfers")
    {
        return parseBool(value, &out->logTransfers) ? true : (*err = "invalid log_transfers", false);
    }
    if (key == "status_max_connections" || key == "status_timeout_sec")
    {
        uint64_t x = 0;
        if (!parseU64(value, &x) || x == 0 || x > 65535)
        { *err = "invalid " + key; return false; }
        if (key == "status_max_connections") out->statusMaxConnections = static_cast<size_t>(x);
        else out->statusTimeoutSec = static_cast<double>(x);
        return true;
    }
    if (key == "tls_enable") return parseBool(value, &out->tlsEnable) ? true : (*err = "invalid tls_enable", false);
    if (key == "tls_bind_ip") { out->tlsBindIp = value; return true; }
    if (key == "tls_port")
    {
        uint64_t x = 0;
        if (!parseU64(value, &x) || x == 0 || x > 65535) { *err = "invalid tls_port"; return false; }
        out->tlsPort = static_cast<uint16_t>(x);
        return true;
    }
    if (key == "tls_cert_file") { out->tlsCertFile = value; return true; }
    if (key == "tls_key_file") { out->tlsKeyFile = value; return true; }
    if (key == "node_id") { out->nodeId = value; return true; }
    if (key == "cluster_token") { out->clusterToken = value; return true; }
    if (key == "cluster_tls_ca_file") { out->clusterTlsCaFile = value; return true; }
    if (key == "cluster_replicas" || key == "cluster_transfer_timeout_ms") {
        uint64_t x=0;
        if(!parseU64(value,&x) || (key=="cluster_replicas" ? (x!=0 && (x<2 || x>8)) : (x<100 || x>600000)))
        { *err="invalid "+key; return false; }
        if(key=="cluster_replicas")out->clusterReplicas=static_cast<unsigned>(x);
        else out->clusterTransferTimeoutMs=static_cast<unsigned>(x);
        return true;
    }
    if (key == "redis_host") { out->redisHost = value; return true; }
    if (key == "redis_port")
    {
        uint64_t x = 0;
        if (!parseU64(value, &x) || x == 0 || x > 65535) { *err = "invalid redis_port"; return false; }
        out->redisPort = static_cast<uint16_t>(x);
        return true;
    }
    if (key == "redis_password") { out->redisPassword = value; return true; }
    if (key == "redis_db")
    {
        uint64_t x = 0;
        if (!parseU64(value, &x) || x > 15) { *err = "invalid redis_db"; return false; }
        out->redisDb = static_cast<int>(x);
        return true;
    }
    if (key == "redis_io_timeout_ms")
    {
        uint64_t x = 0;
        if (!parseU64(value, &x) || x < 50 || x > 60000) { *err = "invalid redis_io_timeout_ms"; return false; }
        out->redisIoTimeoutMs = static_cast<unsigned>(x);
        return true;
    }
    if (key == "tls_max_sessions")
    {
        uint64_t x = 0;
        if (!parseU64(value, &x) || x == 0 || x > 10000) { *err = "invalid tls_max_sessions"; return false; }
        out->tlsMaxSessions = static_cast<size_t>(x);
        return true;
    }
    if(key=="tls_buffer_budget_bytes") {
        uint64_t x=0;
        if(!parseU64(value,&x) || x<851968 || x>uint64_t(4)*1024*1024*1024 || x>SIZE_MAX) {
            *err="invalid tls_buffer_budget_bytes";return false;
        }
        out->tlsBufferBudgetBytes=static_cast<size_t>(x);return true;
    }
    if (key == "tls_handshake_timeout_ms")
    {
        uint64_t x = 0;
        if (!parseU64(value, &x) || x < 100 || x > 120000) { *err = "invalid tls_handshake_timeout_ms"; return false; }
        out->tlsHandshakeTimeoutMs = static_cast<unsigned>(x);
        return true;
    }
    if (key == "cluster_lease_sec")
    {
        uint64_t x = 0;
        if (!parseU64(value, &x) || x < 3 || x > 300) { *err = "invalid cluster_lease_sec"; return false; }
        out->clusterLeaseSec = static_cast<unsigned>(x);
        return true;
    }
    if (key == "advertise_data_ip") { out->advertiseDataIp = value; return true; }
    if (key == "advertise_status_ip") { out->advertiseStatusIp = value; return true; }
    *err = "unknown configuration key: " + key;
    return false;
}

} // namespace

bool validateConfig(const MiddlewareConfig &c, std::string *err)
{
    in_addr address{};
    const char *error = nullptr;
    if(c.tlsBufferBudgetBytes<851968 || uint64_t(c.tlsBufferBudgetBytes)>uint64_t(4)*1024*1024*1024)
        error="invalid tls_buffer_budget_bytes";
    else if (inet_pton(AF_INET, c.bindIp.c_str(), &address) != 1 ||
        inet_pton(AF_INET, c.statusBindIp.c_str(), &address) != 1) error = "invalid IPv4 bind address";
    else if (!c.port || c.statusPort == c.port) error = "invalid/conflicting ports";
    else if (c.rootDir.empty()) error = "empty root_dir";
    else if (c.ioThreads < 1 || c.ioThreads > 256) error = "invalid io_threads";
    else if (!std::isfinite(c.idleTimeoutSec) || c.idleTimeoutSec < 0 || c.idleTimeoutSec > 86400) error = "invalid idle_timeout_sec";
    else if (!c.statusMaxConnections || !std::isfinite(c.statusTimeoutSec) || c.statusTimeoutSec <= 0) error = "invalid status limits";
    else if (c.authToken.size() > 256 || c.authToken.find('\0') != std::string::npos) error = "invalid auth_token";
    else if (c.maxUploadBytes > static_cast<uint64_t>(INT64_MAX)) error = "max_upload_bytes exceeds file offset range";
    else if (c.requireAuth && c.authToken.empty()) error = "require_auth needs auth_token";
    else if (!c.taskCapacity || c.taskCapacity > 100000 || !c.taskRetentionSec || c.taskRetentionSec > 604800)
        error = "invalid task limits";
    else if (c.taskApiToken.size() > 256 || c.taskApiToken.find_first_of("\r\n\t ") != std::string::npos ||
             std::any_of(c.taskApiToken.begin(), c.taskApiToken.end(), [](unsigned char c) { return c < 33 || c > 126; }))
        error = "invalid task_api_token";
    else if (c.tlsEnable && (c.tlsCertFile.empty() || c.tlsKeyFile.empty() || !c.tlsPort ||
                             c.tlsPort == c.port || c.tlsPort == c.statusPort))
        error = "tls_enable requires cert/key and a distinct tls_port";
    else if (!c.redisHost.empty() && (!c.redisPort || c.clusterLeaseSec < 3))
        error = "invalid redis/cluster settings";
    else if (c.clusterReplicas && (c.redisHost.empty() || c.clusterToken.size()<16 || c.clusterToken.size()>256 ||
             c.clusterToken==c.authToken || c.clusterToken==c.taskApiToken ||
             c.clusterToken.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_")!=std::string::npos))
        error = "replicated storage requires Redis and a distinct 16..256 character cluster_token";
    else if (c.clusterReplicas && c.tlsEnable && c.clusterTlsCaFile.empty())
        error = "TLS replication requires cluster_tls_ca_file";
#ifndef CLDT_MIDDLEWARE_HAS_TLS
    else if (c.clusterReplicas) error = "replicated storage requires an OpenSSL build";
#endif
    else if (!c.nodeId.empty() && (c.nodeId.size()>128 ||
             c.nodeId.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.")!=std::string::npos))
        error = "invalid node_id";
    if (error && err) *err = error;
    return !error;
}

bool loadConfigFile(const std::string &path, MiddlewareConfig *out, std::string *err)
{
    if (!out)
    {
        if (err)
        {
            *err = "null config";
        }
        return false;
    }
    std::ifstream in(path.c_str());
    if (!in)
    {
        if (err)
        {
            *err = "cannot open config: " + path;
        }
        return false;
    }
    std::string line;
    size_t lineNo = 0;
    while (std::getline(in, line))
    {
        ++lineNo;
        line = trim(line);
        if (line.empty() || line[0] == '#')
        {
            continue;
        }
        const auto eq = line.find('=');
        if (eq == std::string::npos)
        {
            if (err)
            {
                std::ostringstream os;
                os << "line " << lineNo << ": expected key=value";
                *err = os.str();
            }
            return false;
        }
        const std::string key = trim(line.substr(0, eq));
        const std::string value = trim(line.substr(eq + 1));
        std::string localErr;
        if (!applyKey(key, value, out, &localErr))
        {
            if (err)
            {
                std::ostringstream os;
                os << "line " << lineNo << ": " << localErr;
                *err = os.str();
            }
            return false;
        }
    }
    return true;
}

bool applyArgv(int argc, char *argv[], MiddlewareConfig *out, std::string *configPath, std::string *err)
{
    if (!out)
    {
        if (err)
        {
            *err = "null config";
        }
        return false;
    }
    if (argc >= 2 && argv[1] && argv[1][0] != '\0')
    {
        const std::string a1 = argv[1];
        // Numeric first arg keeps cloud_disk_server-style usage: port [root] [threads] [token]
        bool numeric = true;
        for (char c : a1)
        {
            if (!std::isdigit(static_cast<unsigned char>(c)))
            {
                numeric = false;
                break;
            }
        }
        if (!numeric)
        {
            if (configPath)
            {
                *configPath = a1;
            }
            if (!loadConfigFile(a1, out, err))
            {
                return false;
            }
            return true;
        }
        try
        {
            uint64_t port = 0;
            if (!parseU64(a1, &port) || port == 0 || port > 65535) throw std::invalid_argument("port");
            out->port = static_cast<uint16_t>(port);
        }
        catch (...)
        {
            if (err)
            {
                *err = "invalid port argument";
            }
            return false;
        }
        if (argc >= 3)
        {
            out->rootDir = argv[2];
        }
        if (argc >= 4)
        {
            uint64_t threads = 0;
            if (!parseU64(argv[3], &threads) || threads == 0 || threads > 256)
            { if (err) *err = "invalid io_threads"; return false; }
            out->ioThreads = static_cast<int>(threads);
        }
        if (argc >= 5)
        {
            out->authToken = argv[4];
        }
    }
    return true;
}

} // namespace middleware
} // namespace transport
