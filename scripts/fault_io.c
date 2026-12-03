#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* Test-only preload: fail specific test files without exhausting host storage. */
static int matches(int fd, const char *name)
{
    char link[64], path[4096];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    ssize_t n = readlink(link, path, sizeof(path)-1);
    if (n < 0) return 0;
    path[n] = 0;
    const char *base = strrchr(path, '/');
    return base && strcmp(base + 1, name) == 0;
}

ssize_t pwrite(int fd, const void *data, size_t count, off_t offset)
{
    if (matches(fd, "task-slow.bin")) usleep(500000);
    if (matches(fd, "disk-full.bin")) { errno = ENOSPC; return -1; }
    if (matches(fd, "zero-write.bin")) return 0;
    static _Atomic int interrupted;
    if (matches(fd, "interrupted.bin") && !atomic_exchange(&interrupted, 1))
    { errno = EINTR; return -1; }
    if (matches(fd, "short-write.bin") && count > 4096) count = 4096;
    ssize_t (*real_write)(int, const void *, size_t, off_t) = dlsym(RTLD_NEXT, "pwrite");
    return real_write(fd, data, count, offset);
}

int fsync(int fd)
{
    if (matches(fd, "sync-fail.bin")) { errno = EIO; return -1; }
    int (*real_sync)(int) = dlsym(RTLD_NEXT, "fsync");
    return real_sync(fd);
}
