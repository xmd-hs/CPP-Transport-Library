#include "ClusterMembership.h"

#include <atomic>
#include <chrono>
#include <sstream>
#include <sys/random.h>
#include <stdexcept>

#include "Logger.h"
#include "Protocol.h"

namespace transport
{
namespace middleware
{
namespace
{

std::string jsonGet(const std::string &json, const char *key)
{
    const std::string pat = std::string("\"") + key + "\":\"";
    const auto pos = json.find(pat);
    if (pos == std::string::npos) return {};
    const auto start = pos + pat.size();
    const auto end = json.find('"', start);
    if (end == std::string::npos) return {};
    return json.substr(start, end - start);
}

uint16_t jsonGetU16(const std::string &json, const char *key)
{
    const std::string pat = std::string("\"") + key + "\":";
    const auto pos = json.find(pat);
    if (pos == std::string::npos) return 0;
    return static_cast<uint16_t>(std::strtoul(json.c_str() + pos + pat.size(), nullptr, 10));
}

} // namespace

ClusterMembership::ClusterMembership(std::string nodeId,
                                     ClusterNode self,
                                     std::string redisHost,
                                     uint16_t redisPort,
                                     std::string redisPassword,
                                     int redisDb,
                                     unsigned redisIoTimeoutMs,
                                     unsigned leaseSec)
    : nodeId_(std::move(nodeId))
    , self_(std::move(self))
    , redisHost_(std::move(redisHost))
    , redisPort_(redisPort)
    , redisPassword_(std::move(redisPassword))
    , redisDb_(redisDb)
    , redisIoTimeoutMs_(redisIoTimeoutMs ? redisIoTimeoutMs : 1000)
    , leaseSec_(leaseSec ? leaseSec : 15)
{
    self_.id = nodeId_;
    redis_.reset(new RedisClient());
    unsigned char nonce[16];
    if(::getrandom(nonce,sizeof(nonce),0)!=sizeof(nonce))throw std::runtime_error("cluster identity entropy failed");
    std::string epoch;
    for(auto c:nonce){epoch+="0123456789abcdef"[c>>4];epoch+="0123456789abcdef"[c&15];}
    std::ostringstream body;
    body << "{\"id\":\"" << nodeId_ << "\",\"data_ip\":\"" << self_.dataIp
         << "\",\"data_port\":" << self_.dataPort << ",\"status_ip\":\"" << self_.statusIp
         << "\",\"status_port\":" << self_.statusPort << ",\"replica_port\":" << self_.replicaPort
         << ",\"replica_tls\":" << (self_.replicaTls?1:0) << ",\"replicas\":" << self_.replicas
         << ",\"storage_id\":\"" << self_.storageId << '"'
         << ",\"epoch\":\"" << epoch << "\"}";
    leaseValue_=body.str();
}

ClusterMembership::~ClusterMembership() { stop(); }

bool ClusterMembership::normalizePath(const std::string &path, std::string *out)
{
    return protocol::normalizeRelPath(path, out);
}

uint64_t ClusterMembership::score(const std::string &nodeId, const std::string &path)
{
    // FNV-1a 64 over nodeId + NUL + path
    uint64_t h = 14695981039346656037ull;
    auto mix = [&h](unsigned char c) {
        h ^= c;
        h *= 1099511628211ull;
    };
    for (unsigned char c : nodeId) mix(c);
    mix(0);
    for (unsigned char c : path) mix(c);
    return h;
}

bool ClusterMembership::start(std::string *err)
{
    if (!redis_->connect(redisHost_, redisPort_, redisPassword_, redisDb_, redisIoTimeoutMs_, err))
        return false;
    if (!redis_->ping(err)) return false;
    stopping_.store(false);
    if (!refreshLocked(err)) return false;
    heart_ = std::thread([this] { heartbeatLoop(); });
    LOG_INFO("cluster node=%s redis=%s:%u db=%d lease=%u\n",
             nodeId_.c_str(),
             redisHost_.c_str(),
             static_cast<unsigned>(redisPort_),
             redisDb_,
             leaseSec_);
    return true;
}

void ClusterMembership::stop()
{
    stopping_.store(true);
    if (heart_.joinable()) heart_.join();
    if (redis_) redis_->close();
}

ClusterNode ClusterMembership::self() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return self_;
}

std::vector<ClusterNode> ClusterMembership::snapshot() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if(std::chrono::steady_clock::now()-refreshed_>std::chrono::seconds(leaseSec_))return {};
    return nodes_;
}

bool ClusterMembership::refreshLocked(std::string *err)
{
    std::string renewed;
    if(!redis_->eval("local old=redis.call('GET',KEYS[1]); if old and old~=ARGV[1] then return 0 end; "
        "redis.call('SET',KEYS[1],ARGV[1],'EX',ARGV[2]); return 1",
        {"cldt:node:"+nodeId_},{leaseValue_,std::to_string(leaseSec_)},&renewed,err) || renewed!="1")return false;

    std::vector<std::string> keys;
    if (!redis_->keys("cldt:node:*", &keys, err)) return false;
    std::vector<ClusterNode> live;
    for (const auto &key : keys)
    {
        std::string json;
        if (!redis_->get(key, &json, err) || json.empty()) continue;
        ClusterNode n;
        n.id = jsonGet(json, "id");
        n.dataIp = jsonGet(json, "data_ip");
        n.statusIp = jsonGet(json, "status_ip");
        n.dataPort = jsonGetU16(json, "data_port");
        n.statusPort = jsonGetU16(json, "status_port");
        n.replicaPort = jsonGetU16(json,"replica_port");
        n.replicaTls = jsonGetU16(json,"replica_tls")!=0;
        n.replicas = jsonGetU16(json,"replicas");
        n.storageId = jsonGet(json,"storage_id");
        n.lease = json;
        if (n.id.empty() || n.dataIp.empty() || !n.dataPort) continue;
        live.push_back(n);
    }
    if (live.empty()) live.push_back(self_);
    std::lock_guard<std::mutex> lock(mutex_);
    nodes_ = std::move(live);
    refreshed_=std::chrono::steady_clock::now();
    return true;
}

void ClusterMembership::heartbeatLoop()
{
    while (!stopping_.load())
    {
        std::string err;
        if (!refreshLocked(&err))
        {
            LOG_ERROR("cluster heartbeat failed: %s\n", err.c_str());
            redis_->close();
            if (!redis_->connect(redisHost_, redisPort_, redisPassword_, redisDb_, redisIoTimeoutMs_, &err))
            {
                LOG_ERROR("cluster redis reconnect failed: %s\n", err.c_str());
            }
        }
        for (unsigned i = 0; i < 10 && !stopping_.load(); ++i)
        {
            // Renew well before expiry; a full-lease sleep creates a liveness
            // gap on every cycle as soon as Redis/network adds any latency.
            std::this_thread::sleep_for(std::chrono::milliseconds(leaseSec_ * 100 / 3));
        }
    }
}

bool ClusterMembership::ownerForPath(const std::string &path, ClusterNode *out) const
{
    std::string normalized;
    if (!normalizePath(path, &normalized)) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if(std::chrono::steady_clock::now()-refreshed_>std::chrono::seconds(leaseSec_))return false;
    if (nodes_.empty() || !out) return false;
    const ClusterNode *best = &nodes_.front();
    uint64_t bestScore = score(best->id, normalized);
    for (size_t i = 1; i < nodes_.size(); ++i)
    {
        const uint64_t s = score(nodes_[i].id, normalized);
        if (s > bestScore || (s == bestScore && nodes_[i].id < best->id))
        {
            best = &nodes_[i];
            bestScore = s;
        }
    }
    *out = *best;
    return true;
}

bool ClusterMembership::isLocalOwner(const std::string &path) const
{
    ClusterNode owner;
    if (!ownerForPath(path, &owner)) return false;
    return owner.id == nodeId_;
}

} // namespace middleware
} // namespace transport
