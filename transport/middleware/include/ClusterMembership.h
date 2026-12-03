#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "RedisClient.h"
#include "noncopyable.h"

namespace transport
{
namespace middleware
{

struct ClusterNode
{
    std::string id;
    std::string dataIp;
    uint16_t dataPort = 0;
    std::string statusIp;
    uint16_t statusPort = 0;
    uint16_t replicaPort = 0;
    bool replicaTls = false;
    unsigned replicas = 0;
    std::string storageId;
    std::string lease;
};

// Redis-backed node registry + rendezvous hashing for path ownership.
// Owns an exclusive RedisClient used only by the heartbeat thread / start().
class ClusterMembership : noncopyable
{
public:
    ClusterMembership(std::string nodeId,
                      ClusterNode self,
                      std::string redisHost,
                      uint16_t redisPort,
                      std::string redisPassword,
                      int redisDb,
                      unsigned redisIoTimeoutMs,
                      unsigned leaseSec);
    ~ClusterMembership();

    bool start(std::string *err);
    void stop();

    ClusterNode self() const;
    std::vector<ClusterNode> snapshot() const;
    // Rendezvous (highest random weight) over live nodes. Path is normalized first.
    bool ownerForPath(const std::string &path, ClusterNode *out) const;
    bool isLocalOwner(const std::string &path) const;
    std::string leaseValue() const { return leaseValue_; }

private:
    void heartbeatLoop();
    bool refreshLocked(std::string *err);
    static uint64_t score(const std::string &nodeId, const std::string &path);
    static bool normalizePath(const std::string &path, std::string *out);

    std::string nodeId_;
    ClusterNode self_;
    std::string redisHost_;
    uint16_t redisPort_;
    std::string redisPassword_;
    int redisDb_ = 0;
    unsigned redisIoTimeoutMs_ = 1000;
    unsigned leaseSec_;
    std::unique_ptr<RedisClient> redis_;
    mutable std::mutex mutex_;
    std::vector<ClusterNode> nodes_;
    std::thread heart_;
    std::atomic_bool stopping_{false};
    std::string leaseValue_;
    std::chrono::steady_clock::time_point refreshed_;
};

} // namespace middleware
} // namespace transport
