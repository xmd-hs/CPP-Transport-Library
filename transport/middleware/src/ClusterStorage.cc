#include "ClusterStorage.h"
#include "Codec.h"
#include "Logger.h"
#include <algorithm>
#include <cerrno>
#include <climits>
#include <fcntl.h>
#include <sstream>
#include <stdexcept>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <arpa/inet.h>
#include <poll.h>
#include <signal.h>
#include <pthread.h>
#include <unistd.h>
#ifdef CLDT_MIDDLEWARE_HAS_TLS
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#endif

namespace transport { namespace middleware {
namespace {
std::string hex(const unsigned char *p,size_t n) {
    std::string s; s.reserve(n*2);
    for(size_t i=0;i<n;++i){s+="0123456789abcdef"[p[i]>>4];s+="0123456789abcdef"[p[i]&15];}
    return s;
}
std::string hex(const std::string &s) { return hex(reinterpret_cast<const unsigned char *>(s.data()),s.size()); }
std::string unhex(const std::string &s) {
    if(s.size()%2 || s.find_first_not_of("0123456789abcdef")!=std::string::npos)return {};
    std::string out;
    for(size_t i=0;i<s.size();i+=2)out+=char(std::stoi(s.substr(i,2),nullptr,16));
    return out;
}
std::string nonce() {
    unsigned char n[16];
    return ::getrandom(n,sizeof(n),0)==sizeof(n)?hex(n,sizeof(n)):std::string();
}
std::string digestString(const std::string &s) {
#ifdef CLDT_MIDDLEWARE_HAS_TLS
    unsigned char hash[32]; unsigned size=0;
    if(EVP_Digest(s.data(),s.size(),hash,&size,EVP_sha256(),nullptr)!=1)return {};
    return hex(hash,size);
#else
    return {};
#endif
}
std::string digestFile(int fd,const std::atomic_bool &stop) {
#ifdef CLDT_MIDDLEWARE_HAS_TLS
    EVP_MD_CTX *ctx=EVP_MD_CTX_new(); if(!ctx)return {};
    std::vector<char> buf(1024*1024);
    bool ok=EVP_DigestInit_ex(ctx,EVP_sha256(),nullptr)==1;
    off_t offset=0;
    while(ok && !stop) {
        const auto n=::pread(fd,buf.data(),buf.size(),offset);
        if(n<0 && errno==EINTR)continue;
        if(n<0){ok=false;break;}
        if(!n)break;
        ok=EVP_DigestUpdate(ctx,buf.data(),n)==1;offset+=n;
    }
    unsigned char hash[32];unsigned n=0;
    ok=ok && !stop && EVP_DigestFinal_ex(ctx,hash,&n)==1;
    EVP_MD_CTX_free(ctx);return ok?hex(hash,n):std::string();
#else
    return {};
#endif
}
std::string fileKey(const std::string &path) { return "cldt:file:"+digestString(path); }
std::string objectPath(const std::string &digest) { return ".cldt-objects/"+digest; }
std::string holderId(const ClusterNode &node) { return node.id+'@'+node.storageId; }
uint64_t score(const std::string &id,const std::string &path) {
    uint64_t h=14695981039346656037ull;
    for(unsigned char c:id){h^=c;h*=1099511628211ull;}
    h^=0;h*=1099511628211ull;
    for(unsigned char c:path){h^=c;h*=1099511628211ull;}
    return h;
}
// Replica transfers use bounded buffers and stop-aware nonblocking I/O. TLS
// verifies both the CA chain and advertised data IP (certificate IP SAN).
class Channel {
public:
    Channel(const ClusterNode &node,const MiddlewareConfig &config,const std::atomic_bool &stop)
        : stop_(stop),timeout_(config.clusterTransferTimeoutMs) {
        fd_=::socket(AF_INET,SOCK_STREAM|SOCK_NONBLOCK|SOCK_CLOEXEC,0);
        if(fd_<0)return;
        sockaddr_in addr{};addr.sin_family=AF_INET;addr.sin_port=htons(node.replicaPort);
        if(::inet_pton(AF_INET,node.dataIp.c_str(),&addr.sin_addr)!=1)return;
        reset();int rc=::connect(fd_,reinterpret_cast<sockaddr *>(&addr),sizeof(addr));
        if(rc<0 && errno!=EINPROGRESS)return;
        if(rc<0 && !wait(POLLOUT))return;
        int err=0;socklen_t len=sizeof(err);
        if(::getsockopt(fd_,SOL_SOCKET,SO_ERROR,&err,&len)<0 || err)return;
        if(node.replicaTls) {
#ifdef CLDT_MIDDLEWARE_HAS_TLS
            ctx_=SSL_CTX_new(TLS_client_method());
            if(!ctx_ || config.clusterTlsCaFile.empty() ||
               SSL_CTX_load_verify_locations(ctx_,config.clusterTlsCaFile.c_str(),nullptr)!=1)return;
            SSL_CTX_set_min_proto_version(ctx_,TLS1_2_VERSION);
            SSL_CTX_set_verify(ctx_,SSL_VERIFY_PEER,nullptr);
            ssl_=SSL_new(ctx_);if(!ssl_)return;
            if(X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl_),node.dataIp.c_str())!=1 || SSL_set_fd(ssl_,fd_)!=1)return;
            for(;;) {
                int n=SSL_connect(ssl_);if(n==1)break;
                int e=SSL_get_error(ssl_,n);
                if(!sslWait(e))return;
            }
            if(SSL_get_verify_result(ssl_)!=X509_V_OK)return;
#else
            return;
#endif
        }
        ok_=true;
    }
    ~Channel() {
#ifdef CLDT_MIDDLEWARE_HAS_TLS
        if(ssl_)SSL_free(ssl_);
        if(ctx_)SSL_CTX_free(ctx_);
#endif
        if(fd_>=0)::close(fd_);
    }
    bool ok() const{return ok_;}
    bool transfer(void *bytes,size_t length,bool writing) {
        reset();auto p=static_cast<char *>(bytes);
        for(size_t off=0;off<length;) {
            if(stop_)return false;
            ssize_t n;
#ifdef CLDT_MIDDLEWARE_HAS_TLS
            if(ssl_) {
                n=writing?SSL_write(ssl_,p+off,std::min<size_t>(length-off,INT_MAX)):
                    SSL_read(ssl_,p+off,std::min<size_t>(length-off,INT_MAX));
                if(n<=0){if(sslWait(SSL_get_error(ssl_,n)))continue;return false;}
            } else
#endif
            {
                n=writing ? ::send(fd_,p+off,length-off,MSG_NOSIGNAL) : ::recv(fd_,p+off,length-off,0);
                if(n<0 && errno==EINTR)continue;
                if(n<0 && (errno==EAGAIN || errno==EWOULDBLOCK)){if(wait(writing?POLLOUT:POLLIN))continue;return false;}
                if(n<=0)return false;
            }
            off+=n;
        }
        return true;
    }
    bool sendFile(int fd,uint64_t size) {
        std::vector<char> buf(256*1024);off_t offset=0;
        while(uint64_t(offset)<size && !stop_) {
#ifdef CLDT_MIDDLEWARE_HAS_TLS
            if(ssl_) {
                auto n=::pread(fd,buf.data(),std::min<uint64_t>(buf.size(),size-offset),offset);
                if(n<0 && errno==EINTR)continue;
                if(n<=0 || !transfer(buf.data(),n,true))return false;
                offset+=n;continue;
            }
#endif
            reset();
            for(;;) {
                auto n=::sendfile(fd_,fd,&offset,std::min<uint64_t>(1024*1024,size-offset));
                if(n>0)break;
                if(n<0 && errno==EINTR)continue;
                if(n<0 && (errno==EAGAIN || errno==EWOULDBLOCK) && wait(POLLOUT))continue;
                return false;
            }
        }
        return uint64_t(offset)==size && !stop_;
    }
    bool response() {
        TransferHeader header{};
        if(!transfer(&header,sizeof(header),false) || header.headerExtra>protocol::kMaxExtraLen ||
           header.type!=static_cast<uint8_t>(MessageType::kUploadDone))return false;
        Buffer buffer; buffer.append(reinterpret_cast<const char *>(&header),sizeof(header));
        std::string extra(header.headerExtra,'\0');
        if(!transfer(&extra[0],extra.size(),false))return false;
        buffer.append(extra.data(),extra.size());DecodedFrame frame;
        return Codec::tryDecode(&buffer,&frame)==DecodeStatus::kOk;
    }
private:
    void reset(){deadline_=std::chrono::steady_clock::now()+std::chrono::milliseconds(timeout_);}
    bool wait(short events) {
        while(!stop_) {
            auto left=std::chrono::duration_cast<std::chrono::milliseconds>(deadline_-std::chrono::steady_clock::now()).count();
            if(left<=0)return false;
            pollfd p{};p.fd=fd_;p.events=events;
            int rc=::poll(&p,1,std::min<long long>(left,100));
            if(rc<0 && errno==EINTR)continue;
            if(rc<0 || (p.revents&POLLNVAL))return false;
            if(rc>0)return true;
        }
        return false;
    }
    bool sslWait(int error) {
#ifdef CLDT_MIDDLEWARE_HAS_TLS
        if(error==SSL_ERROR_WANT_READ)return wait(POLLIN);
        if(error==SSL_ERROR_WANT_WRITE)return wait(POLLOUT);
#endif
        return false;
    }
    const std::atomic_bool &stop_;unsigned timeout_;int fd_=-1;bool ok_=false;
    std::chrono::steady_clock::time_point deadline_;
#ifdef CLDT_MIDDLEWARE_HAS_TLS
    SSL_CTX *ctx_=nullptr;SSL *ssl_=nullptr;
#endif
};
}

ClusterStorage::ClusterStorage(MiddlewareConfig config,std::shared_ptr<ClusterMembership> membership)
    :config_(std::move(config)),membership_(std::move(membership)){}
ClusterStorage::~ClusterStorage(){stop();}
std::string ClusterStorage::storageIdentity(const std::string &root) {
    int directory=::open(root.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    if(directory<0)throw std::runtime_error("cannot open storage root");
    int file=::openat(directory,".cldt-storage-id",O_RDWR|O_CREAT|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK,0600);
    struct stat st{};
    std::string identity;
    if(file>=0 && ::flock(file,LOCK_EX)==0 && ::fstat(file,&st)==0 && S_ISREG(st.st_mode)) {
        if(st.st_size==0) {
            identity=nonce();
            if(identity.empty() || ::write(file,identity.data(),identity.size())!=32 || ::fsync(file)<0 || ::fsync(directory)<0)identity.clear();
        } else if(st.st_size==32) {
            identity.resize(32);
            if(::pread(file,&identity[0],32,0)!=32 || identity.find_first_not_of("0123456789abcdef")!=std::string::npos)identity.clear();
        }
    }
    if(file>=0)::close(file);
    ::close(directory);
    if(identity.empty())throw std::runtime_error("invalid or unsynced storage identity");
    return identity;
}
void ClusterStorage::start() {
    for(int i=0;i<4;++i)workers_.emplace_back([this]{worker();});
    repairThread_=std::thread([this]{repairLoop();});
}
void ClusterStorage::stop() {
    stopping_=true;cv_.notify_all();
    if(repairThread_.joinable())repairThread_.join();
    for(auto &thread:workers_)if(thread.joinable())thread.join();
}
bool ClusterStorage::execute(EventLoop *loop,std::function<int()> work,std::function<void(int)> done) {
    auto operation=loop->beginAsyncOperation();if(!operation)return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if(stopping_ || jobs_.size()>=32)return false;
    jobs_.push_back({std::move(operation),std::move(work),std::move(done)});cv_.notify_all();return true;
}
void ClusterStorage::worker() {
    // OpenSSL socket writes may raise SIGPIPE; never deliver it to the process.
    sigset_t set;sigemptyset(&set);sigaddset(&set,SIGPIPE);pthread_sigmask(SIG_BLOCK,&set,nullptr);
    for(;;) {
        Job job;
        {std::unique_lock<std::mutex> lock(mutex_);cv_.wait(lock,[this]{return stopping_ || !jobs_.empty();});
         if(jobs_.empty())return;
         job=std::move(jobs_.front());jobs_.pop_front();}
        int e=ECANCELED;
        try{if(!stopping_)e=job.work();}catch(...){e=EIO;}
        if(e && e!=ENOENT && e!=EBUSY)++failures_;
        auto done=std::move(job.done);job.operation.post([done,e]{done(e);});
    }
}
bool ClusterStorage::connect(RedisClient &redis) {
    std::string error;
    return !stopping_ && redis.connect(config_.redisHost,config_.redisPort,config_.redisPassword,
        config_.redisDb,config_.redisIoTimeoutMs,&error);
}
bool ClusterStorage::decode(const std::string &raw,Manifest *m) {
    if(raw.empty())return false;
    std::istringstream in(raw);std::string encoded,size;
    if(!std::getline(in,m->version) || !std::getline(in,encoded) || !std::getline(in,m->digest) || !std::getline(in,size))return false;
    m->path=unhex(encoded);std::string normalized;
    if(m->version.size()!=32 || m->version.find_first_not_of("0123456789abcdef")!=std::string::npos ||
       m->digest.size()!=64 || m->digest.find_first_not_of("0123456789abcdef")!=std::string::npos ||
       !protocol::normalizeRelPath(m->path,&normalized) || normalized!=m->path || isInternalStoragePath(m->path) ||
       size.empty() || size.find_first_not_of("0123456789")!=std::string::npos)return false;
    try{m->size=std::stoull(size);}catch(...){return false;}
    if(m->size>uint64_t(INT64_MAX))return false;
    m->holders.clear();std::string holder;
    while(std::getline(in,holder)) {
        const auto at=holder.find('@');
        if(at==std::string::npos || at==0 || at>128 || holder.size()!=at+33 ||
           holder.substr(0,at).find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.")!=std::string::npos ||
           holder.substr(at+1).find_first_not_of("0123456789abcdef")!=std::string::npos)return false;
        if(std::find(m->holders.begin(),m->holders.end(),holder)==m->holders.end())m->holders.push_back(holder);
        if(m->holders.size()>32)return false;
    }
    return !m->holders.empty();
}
std::string ClusterStorage::encode(const Manifest &m) {
    std::string out=m.version+'\n'+hex(m.path)+'\n'+m.digest+'\n'+std::to_string(m.size)+'\n';
    for(auto &id:m.holders)out+=id+'\n';
    return out;
}
bool ClusterStorage::load(RedisClient &redis,const std::string &path,std::string *raw,Manifest *m) {
    std::string error;
    return redis.get(fileKey(path),raw,&error) && (raw->empty() || (decode(*raw,m) && m->path==path));
}
std::vector<ClusterNode> ClusterStorage::liveNodes(RedisClient &redis) {
    std::vector<ClusterNode> nodes;std::string error,lease;
    for(auto &node:membership_->snapshot()) {
        if(node.replicas!=config_.clusterReplicas || !node.replicaPort || node.storageId.empty())continue;
        if(!redis.get("cldt:node:"+node.id,&lease,&error))return {};
        if(!lease.empty() && lease==node.lease)nodes.push_back(node);
    }
    return nodes;
}
std::vector<ClusterNode> ClusterStorage::desired(const std::string &path,std::vector<ClusterNode> nodes) {
    std::sort(nodes.begin(),nodes.end(),[&](const ClusterNode &a,const ClusterNode &b){
        auto x=score(a.id,path),y=score(b.id,path);return x==y?a.id<b.id:x>y;
    });
    if(nodes.size()>config_.clusterReplicas)nodes.resize(config_.clusterReplicas);
    return nodes;
}
bool ClusterStorage::select(const Manifest &m,const std::vector<ClusterNode> &live,ClusterNode *out) {
    if(m.holders.empty()) {
        auto nodes=desired(m.path,live);if(nodes.empty())return false;*out=nodes.front();return true;
    }
    for(auto &id:m.holders)for(auto &n:live)if(holderId(n)==id){*out=n;return true;}
    return false;
}
bool ClusterStorage::ownerForPath(const std::string &path,ClusterNode *out) {
    std::string normalized;if(!out || !protocol::normalizeRelPath(path,&normalized) || isInternalStoragePath(normalized))return false;
    RedisClient redis;Manifest m;std::string raw;
    if(!connect(redis) || !load(redis,normalized,&raw,&m))return false;
    if(raw.empty())m.path=normalized;
    return select(m,liveNodes(redis),out);
}
int ClusterStorage::resolve(const std::string &path,bool write,uint64_t offset,
    std::string *physical,std::shared_ptr<void> *guard) {
    std::string normalized;if(!protocol::normalizeRelPath(path,&normalized) || isInternalStoragePath(normalized))return EINVAL;
    RedisClient redis;Manifest m;auto g=std::make_shared<Guard>();
    if(!connect(redis) || !load(redis,normalized,&g->expected,&m))return EIO;
    if(g->expected.empty())m.path=normalized;
    auto live=liveNodes(redis);ClusterNode owner;
    if(!select(m,live,&owner))return EHOSTUNREACH;
    if(owner.id!=config_.nodeId)return EXDEV;
    if(write) {
        if(live.size()<config_.clusterReplicas)return ENOSPC;
        if(offset && g->expected.empty())return ENOENT;
        if(offset && offset>m.size)return EINVAL;
        if(offset)g->source=objectPath(m.digest);
        *physical=normalized;
    } else {
        if(g->expected.empty())return ENOENT;
        *physical=objectPath(m.digest);
    }
    *guard=g;return 0;
}
std::string ClusterStorage::resumeSource(const std::shared_ptr<void> &guard) {
    return guard?std::static_pointer_cast<Guard>(guard)->source:std::string();
}
bool ClusterStorage::replace(RedisClient &redis,const std::string &path,const std::string &expected,const Manifest &next) {
    std::string result,error;
    return !stopping_ && redis.eval(
        "if (redis.call('GET',KEYS[1]) or '')~=ARGV[1] then return 0 end; "
        "if redis.call('GET',KEYS[2])~=ARGV[3] then return 0 end; "
        "redis.call('SET',KEYS[1],ARGV[2]); return 1",
        {fileKey(path),"cldt:node:"+config_.nodeId},{expected,encode(next),membership_->leaseValue()},&result,&error) && result=="1";
}
int ClusterStorage::replicate(const ClusterNode &node,const std::string &digest,int fd,uint64_t size) {
    Channel channel(node,config_,stopping_);if(!channel.ok())return EHOSTUNREACH;
    auto request=Codec::encodeFrame(MessageType::kReplicaUploadReq,
        protocol::encodeExtra(config_.clusterToken,objectPath(digest)),nullptr,0,0,size);
    if(!channel.transfer(&request[0],request.size(),true) || !channel.sendFile(fd,size) || !channel.response())return EIO;
    return 0;
}
int ClusterStorage::verifyReplica(const std::string &path,int fd) {
    return path==objectPath(digestFile(fd,stopping_))?0:EBADMSG;
}
int ClusterStorage::commit(const std::string &path,const std::shared_ptr<AtomicUpload> &file,const std::shared_ptr<void> &guard) {
    if(!guard || stopping_)return ECANCELED;
    auto g=std::static_pointer_cast<Guard>(guard);
    Manifest next;next.path=path;next.digest=digestFile(file->fd(),stopping_);next.version=nonce();
    struct stat st{};
    if(next.digest.empty() || next.version.empty() || ::fstat(file->fd(),&st)<0)return EIO;
    next.size=st.st_size;
    RedisClient redis;if(!connect(redis))return EIO;
    auto live=liveNodes(redis);Manifest old;std::string current;
    if(!load(redis,path,&current,&old) || current!=g->expected)return EBUSY;
    if(current.empty())old.path=path;
    ClusterNode owner;
    if(!select(old,live,&owner) || owner.id!=config_.nodeId)return EBUSY;
    auto targets=desired(path,live);
    // The writer is always one durable copy, even while placement is migrating.
    targets.erase(std::remove_if(targets.begin(),targets.end(),[this](const ClusterNode &n){return n.id==config_.nodeId;}),targets.end());
    if(targets.size()<config_.clusterReplicas-1)return ENOSPC;
    targets.resize(config_.clusterReplicas-1);
    int e=file->linkObject(config_.rootDir,objectPath(next.digest));
    if(e==EEXIST) {
        int existing=protocol::openUnderRoot(config_.rootDir,objectPath(next.digest),O_RDONLY);
        if(existing<0)return errno;
        bool valid=digestFile(existing,stopping_)==next.digest;::close(existing);
        if(!valid)return EBADMSG;
        e=0;
    }
    if(e)return e;
    next.holders.push_back(holderId(membership_->self()));
    for(auto &node:targets) {
        if(stopping_)return ECANCELED;
        e=replicate(node,next.digest,file->fd(),next.size);if(e)return e;
        next.holders.push_back(holderId(node));
    }
    e=file->sync();if(e)return e;
    // Metadata is the visibility/commit point. Only fully synced, hash-verified
    // replicas appear in it. A stale writer cannot replace a newer manifest.
    if(!replace(redis,path,g->expected,next))return EBUSY;
    ++commits_;return 0;
}
void ClusterStorage::repair(const std::string &key) {
    RedisClient redis;if(!connect(redis))return;
    Manifest m;std::string raw,error;
    if(!redis.get(key,&raw,&error) || !decode(raw,&m) || key!=fileKey(m.path))return;
    auto live=liveNodes(redis);ClusterNode owner;
    if(!select(m,live,&owner) || owner.id!=config_.nodeId)return;
    int fd=protocol::openUnderRoot(config_.rootDir,objectPath(m.digest),O_RDONLY);
    if(fd<0){++failures_;return;}
    struct Close { int fd; ~Close(){::close(fd);} } close{fd};
    auto targets=desired(m.path,live);
    if(targets.size()<config_.clusterReplicas)return;
    std::vector<std::string> placement;
    bool changed=false;
    for(auto &node:targets) {
        if(stopping_)return;
        if(std::find(m.holders.begin(),m.holders.end(),holderId(node))==m.holders.end()) {
            if(replicate(node,m.digest,fd,m.size)){++failures_;return;}
            changed=true;
        }
        placement.push_back(holderId(node));
    }
    if(placement==m.holders && !changed)return;
    m.holders=std::move(placement);m.version=nonce();if(m.version.empty())return;
    if(replace(redis,m.path,raw,m))++repairs_;
}
void ClusterStorage::repairLoop() {
    sigset_t set;sigemptyset(&set);sigaddset(&set,SIGPIPE);pthread_sigmask(SIG_BLOCK,&set,nullptr);
    // Bounded SCAN pages; never issue KEYS over the file namespace.
    std::string cursor="0";
    while(!stopping_) {
        RedisClient redis;std::string error;
        if(connect(redis)) {
            std::vector<std::string> keys;
            if(redis.scan("cldt:file:*",&cursor,&keys,&error))for(auto &key:keys) {
                if(stopping_)break;
                try{repair(key);}catch(...){++failures_;}
            }
        }
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait_for(lock,std::chrono::seconds(2),[this]{return stopping_.load();});
    }
}
} }
