#include "Protocol.h"

#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>

namespace transport
{
namespace protocol
{

int openUnderRoot(const std::string &rootDir, const std::string &relPath,
                  int flags, bool createParents)
{
    std::string path;
    if (!normalizeRelPath(relPath, &path)) { errno = EINVAL; return -1; }
    int directory = ::open(rootDir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (directory < 0) return -1;
    size_t begin = 0;
    for (;;)
    {
        const auto slash = path.find('/', begin);
        const std::string part = path.substr(begin, slash == std::string::npos ? slash : slash-begin);
        if (slash == std::string::npos)
        {
            const int file = ::openat(directory, part.c_str(), flags | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0644);
            const int saved = errno;
            ::close(directory);
            if (file < 0) { errno = saved; return -1; }
            struct stat st{};
            if (::fstat(file, &st) != 0 || !S_ISREG(st.st_mode))
            { ::close(file); errno = EINVAL; return -1; }
            return file;
        }
        if (createParents && ::mkdirat(directory, part.c_str(), 0755) < 0 && errno != EEXIST)
        { const int saved = errno; ::close(directory); errno = saved; return -1; }
        const int next = ::openat(directory, part.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        const int saved = errno;
        ::close(directory);
        if (next < 0) { errno = saved; return -1; }
        directory = next;
        begin = slash + 1;
    }
}

bool resolveUnderRoot(const std::string &rootDir,
                      const std::string &relPath,
                      std::string *absOut)
{
    if (!absOut)
    {
        return false;
    }
    std::string normalized;
    if (!normalizeRelPath(relPath, &normalized))
    {
        return false;
    }

    std::string root = rootDir.empty() ? "." : rootDir;
    char rootReal[PATH_MAX];
    if (::realpath(root.c_str(), rootReal) == nullptr)
    {
        return false;
    }

    std::string joined = rootReal;
    if (joined.back() != '/')
    {
        joined.push_back('/');
    }
    joined.append(normalized);

    std::string probe = joined;
    while (!probe.empty())
    {
        char realBuf[PATH_MAX];
        if (::realpath(probe.c_str(), realBuf) != nullptr)
        {
            const std::string real(realBuf);
            const std::string rootPrefix(rootReal);
            if (real.size() < rootPrefix.size() ||
                real.compare(0, rootPrefix.size(), rootPrefix) != 0)
            {
                return false;
            }
            if (real.size() > rootPrefix.size() && rootPrefix.back() != '/' &&
                real[rootPrefix.size()] != '/')
            {
                return false;
            }
            break;
        }
        const auto slash = probe.find_last_of('/');
        if (slash == std::string::npos || slash == 0)
        {
            break;
        }
        probe.resize(slash);
    }
    *absOut = joined;
    return true;
}

} // namespace protocol
} // namespace transport
