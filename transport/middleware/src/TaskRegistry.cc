#include "TaskRegistry.h"
#include <iomanip>
#include <random>
#include <sstream>
#include <vector>
#include "Logger.h"

namespace transport { namespace middleware {
namespace {
int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}
std::string quote(const std::string &s) {
    std::ostringstream out; out << '"';
    for (size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = s[i];
        if (c == '"' || c == '\\') out << '\\' << c;
        else if (c < 32) out << "\\u00" << std::hex << std::setw(2) << std::setfill('0') << unsigned(c);
        else if (c < 128) out << c;
        else {
            size_t count = c >= 0xc2 && c <= 0xdf ? 2 : c >= 0xe0 && c <= 0xef ? 3 :
                           c >= 0xf0 && c <= 0xf4 ? 4 : 0;
            bool valid = count && i + count <= s.size();
            for (size_t j = 1; valid && j < count; ++j)
                valid = (static_cast<unsigned char>(s[i+j]) & 0xc0) == 0x80;
            if (valid) {
                const unsigned char next = s[i+1];
                valid = !(c == 0xe0 && next < 0xa0) && !(c == 0xed && next >= 0xa0) &&
                        !(c == 0xf0 && next < 0x90) && !(c == 0xf4 && next >= 0x90);
            }
            if (valid) { out.write(s.data()+i, count); i += count-1; }
            else out << "\\ufffd"; // arbitrary POSIX path bytes must still produce valid JSON
        }
    }
    out << '"'; return out.str();
}
bool terminal(const std::string &s) { return s != "running" && s != "cancelling"; }
}

TaskRegistry::TaskRegistry(size_t capacity, unsigned retentionSeconds)
    : capacity_(capacity), retention_(retentionSeconds) {
    std::random_device random;
    std::ostringstream prefix;
    for (int i = 0; i < 4; ++i) prefix << std::hex << std::setw(8) << std::setfill('0') << random();
    prefix_ = prefix.str() + '-';
}

TaskRegistry::~TaskRegistry() {
    persistStop_.store(true);
    persistCv_.notify_all();
    if (persistThread_.joinable()) persistThread_.join();
    if (redis_) redis_->close();
}

void TaskRegistry::enableRedis(const std::string &host,
                               uint16_t port,
                               const std::string &password,
                               int db,
                               unsigned ioTimeoutMs,
                               std::string nodeId,
                               size_t persistQueueCap) {
    nodeId_ = std::move(nodeId);
    redisHost_ = host; redisPort_ = port; redisPassword_ = password;
    redisDb_ = db; redisTimeoutMs_ = ioTimeoutMs ? ioTimeoutMs : 1000;
    persistQueueCap_ = persistQueueCap ? persistQueueCap : 1024;
    redis_.reset(new RedisClient());
    std::string err;
    if (!redis_->connect(host, port, password, db, ioTimeoutMs ? ioTimeoutMs : 1000, &err)) {
        LOG_ERROR("task redis connect failed: %s\n", err.c_str());
        // Worker reconnects later; transient Redis failure must not disable persistence forever.
    }
    persistStop_.store(false);
    persistThread_ = std::thread([this] { persistWorker(); });
}

void TaskRegistry::enqueuePersist(const Task &t) {
    if (!redis_) return;
    const std::string key = "cldt:task:" + t.id;
    const std::string body = json(t);
    {
        std::lock_guard<std::mutex> lock(persistMutex_);
        if (persistQueue_.size() >= persistQueueCap_) {
            persistQueue_.pop_front();
            persistDropped_.fetch_add(1);
        }
        persistQueue_.push_back(PersistJob{key, body, t.revision});
    }
    persistCv_.notify_one();
}

void TaskRegistry::persistWorker() {
    while (!persistStop_.load()) {
        PersistJob job;
        {
            std::unique_lock<std::mutex> lock(persistMutex_);
            persistCv_.wait(lock, [this] {
                return persistStop_.load() || !persistQueue_.empty();
            });
            if (persistStop_.load()) break;
            if (persistQueue_.empty()) continue;
            job = std::move(persistQueue_.front());
            persistQueue_.pop_front();
        }
        if (!redis_) continue;
        std::string err;
        if ((!redis_->ok() && !redis_->connect(redisHost_,redisPort_,redisPassword_,redisDb_,redisTimeoutMs_,&err)) ||
            !redis_->setExIfNewer(job.key, job.body, job.revision, retention_, &err)) {
            persistDropped_.fetch_add(1);
            LOG_ERROR("task redis persist failed: %s\n", err.c_str());
        }
    }
    // At most the single in-flight command consumes a deadline at shutdown.
    // Never turn a bounded queue into queue_size * timeout shutdown latency.
    {
        std::lock_guard<std::mutex> lock(persistMutex_);
        persistDropped_.fetch_add(persistQueue_.size());
        persistQueue_.clear();
    }
    const auto dropped = persistDropped_.load();
    if (dropped) LOG_ERROR("task persistence dropped %llu snapshots (queue/failure/shutdown)\n",
                          static_cast<unsigned long long>(dropped));
}

void TaskRegistry::attach(const std::shared_ptr<TransferSession> &session) {
    auto self = shared_from_this();
    auto sequence = std::make_shared<uint64_t>(0); // touched only by this session's reactor
    session->setTaskCallbacks(
        [self, sequence](const std::shared_ptr<TransferSession> &s, const std::string &path, bool upload) {
            return self->start(s, path, upload, sequence.get());
        },
        [self, sequence](const TransferProgress &p) { self->progress(*sequence, p); },
        [self, sequence](bool ok, TransferErrorCode code, const std::string &msg) { self->done(*sequence, ok, code, msg); });
}
void TaskRegistry::prune() {
    const auto now = std::chrono::steady_clock::now();
    while (!completed_.empty() && completed_.front().second <= now) {
        tasks_.erase(completed_.front().first); completed_.pop_front();
    }
}
bool TaskRegistry::start(const std::shared_ptr<TransferSession> &session,
                         const std::string &path, bool upload, uint64_t *sequence) {
    Task snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        prune();
        if (tasks_.size() >= capacity_) {
            if (completed_.empty()) return false; // never evict live tasks
            tasks_.erase(completed_.front().first); completed_.pop_front();
        }
        Task task;
        task.sequence = ++next_; task.id = prefix_ + std::to_string(next_);
        task.path = path; task.upload = upload; task.session = session;
        task.clientTaskId = session->clientTaskId();
        task.ownerNode = nodeId_;
        task.generation = session->taskGeneration(); task.started = task.updated = nowMs();
        session->setAnnouncedTaskId(task.id);
        snapshot = task;
        tasks_.emplace(next_, std::move(task)); *sequence = next_;
    }
    enqueuePersist(snapshot);
    return true;
}
void TaskRegistry::progress(uint64_t sequence, const TransferProgress &p) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = tasks_.find(sequence); if (it == tasks_.end() || terminal(it->second.state)) return;
    it->second.bytes = p.transferred; it->second.total = p.total; it->second.updated = nowMs();
}
void TaskRegistry::done(uint64_t sequence, bool ok, TransferErrorCode code, const std::string &message) {
    Task snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = tasks_.find(sequence); if (it == tasks_.end() || terminal(it->second.state)) return;
        auto &t = it->second;
        t.state = ok ? "succeeded" : (message == "cancelled by task API" ? "cancelled" : "failed");
        ++t.revision;
        t.code = static_cast<int>(code); t.message = message;
        if (ok) t.bytes = t.total;
        t.ended = t.updated = nowMs(); t.session.reset();
        t.expires = std::chrono::steady_clock::now() + std::chrono::seconds(retention_);
        completed_.emplace_back(sequence, t.expires);
        snapshot = t;
    }
    enqueuePersist(snapshot);
}
std::string TaskRegistry::json(const Task &t) {
    std::ostringstream out;
    out << "{\"task_id\":" << quote(t.id) << ",\"revision\":" << t.revision << ",\"sequence\":" << t.sequence
        << ",\"path\":" << quote(t.path) << ",\"direction\":" << quote(t.upload ? "upload" : "download")
        << ",\"state\":" << quote(t.state) << ",\"transferred_bytes\":" << t.bytes
        << ",\"total_bytes\":" << t.total << ",\"error_code\":" << t.code
        << ",\"message\":" << quote(t.message) << ",\"started_at_ms\":" << t.started
        << ",\"updated_at_ms\":" << t.updated << ",\"ended_at_ms\":" << t.ended
        << ",\"client_task_id\":" << quote(t.clientTaskId)
        << ",\"owner_node\":" << quote(t.ownerNode) << '}';
    return out.str();
}
std::string TaskRegistry::list(uint64_t after, size_t limit, const std::string &state) {
    std::vector<Task> snapshot; size_t retained = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_); prune();
        retained = tasks_.size();
        for (auto it = tasks_.upper_bound(after); it != tasks_.end(); ++it) {
            if (!state.empty() && state != it->second.state) continue;
            if (snapshot.size() == limit) break;
            snapshot.push_back(it->second);
        }
    }
    std::string out = "{\"tasks\":["; size_t count = 0; uint64_t cursor = after;
    for (const auto &t : snapshot) {
        if (count++) out += ',';
        out += json(t); cursor = t.sequence;
    }
    return out + "],\"next_cursor\":" + std::to_string(cursor) + ",\"retained_tasks\":" + std::to_string(retained) + "}\n";
}
std::string TaskRegistry::get(const std::string &id) {
    Task snapshot;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(mutex_); prune();
        if (id.compare(0, prefix_.size(), prefix_) == 0) {
            try {
                size_t used = 0; const auto suffix = id.substr(prefix_.size());
                auto it = tasks_.find(std::stoull(suffix, &used));
                if (used == suffix.size() && it != tasks_.end() && it->second.id == id) {
                    snapshot = it->second; found = true;
                }
            } catch (...) {}
        }
    }
    if (found) return json(snapshot) + '\n';
    if (redis_ && redis_->ok()) {
        std::string body, err;
        if (redis_->get("cldt:task:" + id, &body, &err) && !body.empty()) return body + '\n';
    }
    return {};
}
int TaskRegistry::cancel(const std::string &id, std::string *remoteOwnerJson) {
    std::shared_ptr<TransferSession> session; uint64_t generation = 0;
    int localCode = 0;
    Task snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_); prune();
        if (id.compare(0, prefix_.size(), prefix_) == 0) {
            try {
                size_t used = 0; auto suffix = id.substr(prefix_.size());
                auto it = tasks_.find(std::stoull(suffix, &used));
                if (used == suffix.size() && it != tasks_.end() && it->second.id == id) {
                    auto &t = it->second;
                    if (terminal(t.state)) return 200;
                    if (t.state == "cancelling") return 202;
                    session = t.session.lock(); generation = t.generation;
                    t.state = "cancelling"; t.updated = nowMs();
                    ++t.revision;
                    snapshot = t;
                    localCode = 202;
                }
            } catch (...) {}
        }
    }
    if (localCode == 202) {
        enqueuePersist(snapshot);
        if (session) session->cancelTask(generation);
        return 202;
    }
    if (redis_ && redis_->ok()) {
        std::string body, err;
        if (redis_->get("cldt:task:" + id, &body, &err) && !body.empty()) {
            if (remoteOwnerJson) *remoteOwnerJson = body;
            return 404; // not local; caller may forward using owner_node
        }
    }
    return 404;
}
} }
