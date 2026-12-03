#pragma once

#include <cstdint>
#include <mutex>
#include <chrono>
#include <string>
#include <vector>

namespace transport
{
namespace middleware
{

// Minimal Redis RESP client. Each instance serializes calls with a mutex and applies
// socket send/recv deadlines so callers never share one fd across threads unlocked.
class RedisClient
{
public:
    RedisClient() = default;
    ~RedisClient();

    // ioTimeoutMs applies to connect/send/recv. db is SELECT'd after AUTH.
    bool connect(const std::string &host,
                 uint16_t port,
                 const std::string &password,
                 int db,
                 unsigned ioTimeoutMs,
                 std::string *err);
    void close();
    bool ping(std::string *err);
    bool setEx(const std::string &key, const std::string &value, unsigned ttlSec, std::string *err);
    bool setExIfNewer(const std::string &key, const std::string &value, uint64_t revision,
                      unsigned ttlSec, std::string *err);
    bool get(const std::string &key, std::string *value, std::string *err);
    bool del(const std::string &key, std::string *err);
    bool keys(const std::string &pattern, std::vector<std::string> *out, std::string *err);
    bool eval(const std::string &script, const std::vector<std::string> &keys,
              const std::vector<std::string> &args, std::string *result, std::string *err);
    bool scan(const std::string &pattern,std::string *cursor,std::vector<std::string> *keys,std::string *err);

    bool ok() const;

private:
    bool writeAll(const std::string &data, std::string *err);
    bool readLine(std::string *line, std::string *err);
    bool readBulk(std::string *out, std::string *err);
    bool call(const std::vector<std::string> &args, std::string *simple, std::string *bulk,
              std::vector<std::string> *array, std::string *err);
    bool applyTimeouts(std::string *err);
    bool waitReady(bool writing, std::string *err);

    mutable std::mutex mutex_;
    int fd_ = -1;
    unsigned ioTimeoutMs_ = 1000;
    std::chrono::steady_clock::time_point deadline_;
};

} // namespace middleware
} // namespace transport
