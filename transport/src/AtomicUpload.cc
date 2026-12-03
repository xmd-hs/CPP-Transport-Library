#include "AtomicUpload.h"
#include "Protocol.h"
#include <cerrno>
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <algorithm>
#include <dirent.h>

namespace transport {
namespace {
int syncFd(int fd) {
    while (::fsync(fd) < 0) { if (errno != EINTR) return errno; }
    return 0;
}
// Walk using descriptors; no path component may redirect via a symlink.
int parent(const std::string &root, const std::string &path, std::string *leaf) {
    std::string normalized;
    if (!protocol::normalizeRelPath(path, &normalized)) { errno = EINVAL; return -1; }
    int dir = ::open(root.c_str(), O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if (dir < 0) return -1;
    size_t pos = 0;
    for (;;) {
        const auto slash = normalized.find('/',pos);
        const auto part = normalized.substr(pos,slash == std::string::npos ? slash : slash-pos);
        if (slash == std::string::npos) { *leaf = part; return dir; }
        if (::mkdirat(dir,part.c_str(),0755) < 0 && errno != EEXIST) {
            const int e=errno; ::close(dir); errno=e; return -1;
        }
        // Persist newly created directory entries as well as the final rename.
        if (syncFd(dir)) { const int e=errno; ::close(dir); errno=e; return -1; }
        const int next = ::openat(dir,part.c_str(),O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
        const int e=errno; ::close(dir);
        if (next < 0) { errno=e; return -1; }
        dir=next; pos=slash+1;
    }
}
}
bool isInternalStoragePath(const std::string &path) {
    size_t pos=0;
    do {
        if (path.compare(pos,6,".cldt-") == 0) return true;
        const auto slash=path.find('/',pos);
        if (slash == std::string::npos) return false;
        pos=slash+1;
    } while (pos < path.size());
    return false;
}
AtomicUpload::~AtomicUpload() {
    if (fd_ >= 0) ::close(fd_);
    if (stage_ >= 0) {
        ::unlinkat(stage_,leaf_.c_str(),0);
        ::close(stage_);
    }
    if (directory_ >= 0) {
        if (!stageName_.empty()) ::unlinkat(directory_,stageName_.c_str(),AT_REMOVEDIR);
        ::close(directory_);
    }
    if (lock_ >= 0) ::close(lock_);
}
std::shared_ptr<AtomicUpload> AtomicUpload::create(const std::string &root,
        const std::string &path,uint64_t offset,uint64_t size,int *error,
        const std::string &resumeSource) {
    auto file=std::shared_ptr<AtomicUpload>(new AtomicUpload);
    auto fail=[&](int e)->std::shared_ptr<AtomicUpload> { if(error)*error=e; return {}; };
    file->directory_=parent(root,path,&file->leaf_);
    if(file->directory_ < 0) return fail(errno);
    // A stable lock inode survives replacing the public target inode.
    if (::mkdirat(file->directory_,".cldt-locks",0700)<0 && errno!=EEXIST) return fail(errno);
    int locks=::openat(file->directory_,".cldt-locks",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(locks<0)return fail(errno);
    file->lock_=::openat(locks,file->leaf_.c_str(),O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK,0600);
    int e=errno; ::close(locks);
    if(file->lock_<0)return fail(e);
    struct stat lockStat{};
    if(::fstat(file->lock_,&lockStat)<0 || !S_ISREG(lockStat.st_mode))return fail(EINVAL);
    if(::flock(file->lock_,LOCK_EX|LOCK_NB)<0)return fail(errno);
    struct stat target{};
    bool replacing=false;
    if(::fstatat(file->directory_,file->leaf_.c_str(),&target,AT_SYMLINK_NOFOLLOW)==0) {
        if(!S_ISREG(target.st_mode))return fail(EINVAL);
        replacing=true;
    } else if(errno!=ENOENT)return fail(errno);
    unsigned char random[16];
    if(::getrandom(random,sizeof(random),0)!=sizeof(random))return fail(EIO);
    const char *hex="0123456789abcdef";
    file->stageName_=".cldt-stage-";
    for(auto c:random){file->stageName_+=hex[c>>4];file->stageName_+=hex[c&15];}
    if(::mkdirat(file->directory_,file->stageName_.c_str(),0700)<0)return fail(errno);
    file->stage_=::openat(file->directory_,file->stageName_.c_str(),O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(file->stage_<0)return fail(errno);
    file->fd_=::openat(file->stage_,file->leaf_.c_str(),O_RDWR|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0644);
    if(file->fd_<0)return fail(errno);
    // Replacing a private file must not broaden its permissions to the default.
    if(replacing && ::fchmod(file->fd_,target.st_mode&0777)<0)return fail(errno);
    if(offset) {
        int old=resumeSource.empty()
            ? ::openat(file->directory_,file->leaf_.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK)
            : protocol::openUnderRoot(root,resumeSource,O_RDONLY);
        if(old<0)return fail(errno);
        struct stat st{};
        if(::fstat(old,&st)<0 || !S_ISREG(st.st_mode) || uint64_t(st.st_size)<offset) {
            ::close(old); return fail(EINVAL);
        }
        // Copy-on-write where supported, otherwise a bounded-memory prefix copy.
        if(::ioctl(file->fd_,FICLONE,old)<0) {
            std::vector<char> buf(1024*1024);
            uint64_t copied=0;
            while(copied<offset) {
                ssize_t n=::pread(old,buf.data(),std::min<uint64_t>(buf.size(),offset-copied),copied);
                if(n<0 && errno==EINTR)continue;
                if(n<=0){e=n<0?errno:EIO;::close(old);return fail(e);}
                ssize_t sent=0;
                while(sent<n) {
                    auto w=::pwrite(file->fd_,buf.data()+sent,n-sent,copied+sent);
                    if(w<0 && errno==EINTR)continue;
                    if(w<=0){e=w<0?errno:EIO;::close(old);return fail(e);}
                    sent+=w;
                }
                copied+=n;
            }
        }
        ::close(old);
    }
    if(::ftruncate(file->fd_,size)<0)return fail(errno);
    if(error)*error=0;
    return file;
}
int AtomicUpload::sync() { return cancelled_ ? ECANCELED : syncFd(fd_); }
int AtomicUpload::publish() {
    if(published_)return 0;
    int e=sync(); if(e)return e;
    if(cancelled_)return ECANCELED;
    if(::renameat(stage_,leaf_.c_str(),directory_,leaf_.c_str())<0)return errno;
    published_=true;
    return syncFd(directory_);
}
int AtomicUpload::linkObject(const std::string &root,const std::string &path) {
    int e=sync(); if(e)return e;
    std::string leaf;
    int dir=parent(root,path,&leaf); if(dir<0)return errno;
    if(::linkat(stage_,leaf_.c_str(),dir,leaf.c_str(),0)<0)e=errno;
    if(!e)e=syncFd(dir);
    ::close(dir); return e;
}
namespace {
void cleanupDirectory(int dir,unsigned depth) {
    if(depth>128)return;
    int copy=::openat(dir,".",O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if(copy<0)return;
    DIR *entries=::fdopendir(copy);if(!entries){::close(copy);return;}
    while(auto entry=::readdir(entries)) {
        std::string name=entry->d_name;
        if(name=="." || name==".." || name==".cldt-locks")continue;
        int child=::openat(dir,name.c_str(),O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
        if(child<0)continue;
        if(name.size()==44 && name.compare(0,12,".cldt-stage-")==0 &&
           name.substr(12).find_first_not_of("0123456789abcdef")==std::string::npos) {
            bool removedFile=false;
            int locks=::openat(dir,".cldt-locks",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
            int scan=::openat(child,".",O_RDONLY|O_DIRECTORY|O_CLOEXEC);
            DIR *files=scan<0 ? nullptr : ::fdopendir(scan);
            if(!files && scan>=0)::close(scan);
            if(files) {
                while(auto item=::readdir(files)) {
                    const std::string leaf=item->d_name;
                    if(leaf=="." || leaf==".." || locks<0)continue;
                    int lock=::openat(locks,leaf.c_str(),O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
                    struct stat st{};
                    if(lock>=0 && ::fstat(lock,&st)==0 && S_ISREG(st.st_mode) && ::flock(lock,LOCK_EX|LOCK_NB)==0)
                        removedFile=::unlinkat(child,leaf.c_str(),0)==0 || removedFile;
                    if(lock>=0)::close(lock);
                }
                ::closedir(files);
            }
            if(locks>=0)::close(locks);
            // Do not remove a newly created but still empty active stage.
            if(removedFile)::unlinkat(dir,name.c_str(),AT_REMOVEDIR);
        } else if(name.compare(0,6,".cldt-")!=0 || name==".cldt-objects")cleanupDirectory(child,depth+1);
        ::close(child);
    }
    ::closedir(entries);
}
}
void cleanupAtomicUploads(const std::string &root) {
    int dir=::open(root.c_str(),O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(dir>=0){cleanupDirectory(dir,0);::close(dir);}
}
} // namespace transport
