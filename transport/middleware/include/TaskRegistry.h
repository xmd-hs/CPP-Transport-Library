#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include "TransferSession.h"
#include "RedisClient.h"

namespace transport { namespace middleware {

// Shared ownership by observers keeps callbacks safe during service shutdown.
class TaskRegistry : public std::enable_shared_from_this<TaskRegistry>
{
public:
    TaskRegistry(size_t capacity, unsigned retentionSeconds);
    ~TaskRegistry();
    void attach(const std::shared_ptr<TransferSession> &session);
    // Own Redis connection (not shared with cluster heartbeat). Persists off the hot path.
    void enableRedis(const std::string &host,
                     uint16_t port,
                     const std::string &password,
                     int db,
                     unsigned ioTimeoutMs,
                     std::string nodeId,
                     size_t persistQueueCap = 1024);
    // Auth is enforced by the HTTP caller. Cursor is an exclusive sequence number.
    std::string list(uint64_t after, size_t limit, const std::string &state);
    std::string get(const std::string &id);
    // Returns HTTP-ish code. When remoteOwnerJson is set, caller should forward cancel.
    int cancel(const std::string &id, std::string *remoteOwnerJson = nullptr);
private:
    struct Task {
        uint64_t sequence = 0, generation = 0, bytes = 0, total = 0, revision = 1;
        int code = 0;
        bool upload = false;
        std::string id, path, clientTaskId, state = "running", message, ownerNode;
        int64_t started = 0, updated = 0, ended = 0;
        std::chrono::steady_clock::time_point expires;
        std::weak_ptr<TransferSession> session;
    };
    bool start(const std::shared_ptr<TransferSession> &, const std::string &, bool, uint64_t *);
    void progress(uint64_t, const TransferProgress &);
    void done(uint64_t, bool, TransferErrorCode, const std::string &);
    void prune(); // mutex held
    void enqueuePersist(const Task &);
    void persistWorker();
    static std::string json(const Task &);
    std::mutex mutex_;
    std::map<uint64_t, Task> tasks_;
    std::deque<std::pair<uint64_t, std::chrono::steady_clock::time_point>> completed_;
    size_t capacity_;
    unsigned retention_;
    uint64_t next_ = 0;
    std::string prefix_;
    std::unique_ptr<RedisClient> redis_;
    std::string nodeId_;
    std::mutex persistMutex_;
    std::condition_variable persistCv_;
    struct PersistJob { std::string key, body; uint64_t revision; };
    std::deque<PersistJob> persistQueue_;
    size_t persistQueueCap_ = 1024;
    std::thread persistThread_;
    std::atomic_bool persistStop_{false};
    std::atomic_uint64_t persistDropped_{0};
    std::string redisHost_, redisPassword_;
    uint16_t redisPort_ = 0;
    int redisDb_ = 0;
    unsigned redisTimeoutMs_ = 1000;
};
} }
