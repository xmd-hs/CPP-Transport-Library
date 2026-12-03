#pragma once

#include <cstdint>
#include <string>

namespace transport
{
namespace middleware
{

struct MiddlewareConfig
{
    std::string bindIp = "127.0.0.1";
    uint16_t port = 9000;
    std::string rootDir = "./middleware_root";
    int ioThreads = 2;
    std::string authToken;
    bool requireAuth = false;
    double idleTimeoutSec = 60.0;
    size_t maxConnections = 128;
    uint64_t maxUploadBytes = 0; // 0 = unlimited
    std::string statusBindIp = "127.0.0.1";
    uint16_t statusPort = 9100;
    bool logTransfers = true;
    size_t statusMaxConnections = 32;
    double statusTimeoutSec = 5;
    std::string taskApiToken;
    size_t taskCapacity = 4096;
    unsigned taskRetentionSec = 3600;

    // In-process TLS terminator (optional). Relays to bindIp:port plaintext CLDT.
    bool tlsEnable = false;
    std::string tlsBindIp = "0.0.0.0";
    uint16_t tlsPort = 9443;
    std::string tlsCertFile;
    std::string tlsKeyFile;

    // Cluster (optional). Empty redis_host => single-node mode.
    std::string nodeId; // auto-generated when empty and cluster enabled
    std::string redisHost;
    uint16_t redisPort = 6379;
    std::string redisPassword;
    int redisDb = 0; // SELECT db; tests should use an isolated index
    unsigned redisIoTimeoutMs = 1000;
    unsigned clusterLeaseSec = 15;
    size_t tlsMaxSessions = 64;
    size_t tlsBufferBudgetBytes = 64 * 1024 * 1024;
    unsigned tlsHandshakeTimeoutMs = 5000;
    // Advertised addresses for other nodes / clients (defaults to bind/status binds).
    std::string advertiseDataIp;
    std::string advertiseStatusIp;
    // 0 preserves legacy path-only clustering. >=2 enables durable file replicas.
    unsigned clusterReplicas = 0;
    std::string clusterToken;
    std::string clusterTlsCaFile;
    unsigned clusterTransferTimeoutMs = 30000;
};

bool loadConfigFile(const std::string &path, MiddlewareConfig *out, std::string *err);
bool validateConfig(const MiddlewareConfig &config, std::string *err);
bool applyArgv(int argc, char *argv[], MiddlewareConfig *out, std::string *configPath, std::string *err);

} // namespace middleware
} // namespace transport
