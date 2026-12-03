#pragma once
#include "StorageBackend.h"
#include "ClusterMembership.h"
#include "MiddlewareConfig.h"
#include "EventLoop.h"
#include <condition_variable>
#include <deque>

namespace transport { namespace middleware {
// Immutable replicas + an atomically CAS-published Redis manifest per logical file.
class ClusterStorage : public StorageBackend {
public:
    ClusterStorage(MiddlewareConfig config,std::shared_ptr<ClusterMembership> membership);
    ~ClusterStorage();
    void start();
    void stop();
    bool execute(EventLoop *,std::function<int()>,std::function<void(int)>) override;
    int resolve(const std::string &,bool,uint64_t,std::string *,std::shared_ptr<void> *) override;
    int commit(const std::string &,const std::shared_ptr<AtomicUpload> &,const std::shared_ptr<void> &) override;
    int verifyReplica(const std::string &,int) override;
    std::string resumeSource(const std::shared_ptr<void> &) override;
    bool ownerForPath(const std::string &,ClusterNode *);
    uint64_t commits() const { return commits_.load(); }
    uint64_t repairs() const { return repairs_.load(); }
    uint64_t failures() const { return failures_.load(); }
    static std::string storageIdentity(const std::string &root);
private:
    struct Manifest {
        std::string version,path,digest;
        uint64_t size=0;
        std::vector<std::string> holders;
    };
    struct Guard { std::string expected,source; };
    struct Job { EventLoop::AsyncOperation operation; std::function<int()> work; std::function<void(int)> done; };
    bool connect(RedisClient &);
    bool load(RedisClient &,const std::string &,std::string *,Manifest *);
    std::vector<ClusterNode> liveNodes(RedisClient &);
    std::vector<ClusterNode> desired(const std::string &,std::vector<ClusterNode>);
    bool select(const Manifest &,const std::vector<ClusterNode> &,ClusterNode *);
    bool replace(RedisClient &,const std::string &,const std::string &,const Manifest &);
    int replicate(const ClusterNode &,const std::string &,int,uint64_t);
    void worker();
    void repairLoop();
    void repair(const std::string &);
    static bool decode(const std::string &,Manifest *);
    static std::string encode(const Manifest &);
    MiddlewareConfig config_;
    std::shared_ptr<ClusterMembership> membership_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Job> jobs_;
    std::vector<std::thread> workers_;
    std::thread repairThread_;
    std::atomic_bool stopping_{false};
    std::atomic<uint64_t> commits_{0},repairs_{0},failures_{0};
};
} }
