#include "RedisClient.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <sstream>

namespace transport
{
namespace middleware
{

RedisClient::~RedisClient() { close(); }

bool RedisClient::ok() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return fd_ >= 0;
}

void RedisClient::close()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (fd_ >= 0)
    {
        ::close(fd_);
        fd_ = -1;
    }
}

bool RedisClient::applyTimeouts(std::string *err)
{
    timeval tv{};
    tv.tv_sec = static_cast<time_t>(ioTimeoutMs_ / 1000);
    tv.tv_usec = static_cast<suseconds_t>((ioTimeoutMs_ % 1000) * 1000);
    if (::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0 ||
        ::setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) < 0)
    {
        if (err) *err = "redis setsockopt timeout failed";
        return false;
    }
    return true;
}

bool RedisClient::connect(const std::string &host,
                          uint16_t port,
                          const std::string &password,
                          int db,
                          unsigned ioTimeoutMs,
                          std::string *err)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (fd_ >= 0)
    {
        ::close(fd_);
        fd_ = -1;
    }
    ioTimeoutMs_ = ioTimeoutMs ? ioTimeoutMs : 1000;
    deadline_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(ioTimeoutMs_);
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd_ < 0)
    {
        if (err) *err = "redis socket failed";
        return false;
    }
    const int flags = ::fcntl(fd_, F_GETFL, 0);
    ::fcntl(fd_, F_SETFL, flags | O_NONBLOCK);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1)
    {
        if (err) *err = "invalid redis host";
        ::close(fd_);
        fd_ = -1;
        return false;
    }
    const int rc = ::connect(fd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS)
    {
        if (err) *err = "redis connect failed";
        ::close(fd_);
        fd_ = -1;
        return false;
    }
    if (rc < 0)
    {
        pollfd pfd{};
        pfd.fd = fd_;
        pfd.events = POLLOUT;
        const int pr = ::poll(&pfd, 1, static_cast<int>(ioTimeoutMs_));
        int soerr = 0;
        socklen_t len = sizeof(soerr);
        ::getsockopt(fd_, SOL_SOCKET, SO_ERROR, &soerr, &len);
        if (pr <= 0 || soerr != 0)
        {
            if (err) *err = "redis connect timeout/failed";
            ::close(fd_);
            fd_ = -1;
            return false;
        }
    }
    // Keep nonblocking: the entire command has one absolute deadline.
    if (!applyTimeouts(err))
    {
        ::close(fd_);
        fd_ = -1;
        return false;
    }
    // AUTH / SELECT without holding recursive lock: temporarily release by inlining call parts.
    // Unlock not possible; call() also locks — so implement auth/select inline here.
    auto sendCmd = [&](const std::vector<std::string> &args, std::string *simple) -> bool {
        std::ostringstream req;
        req << '*' << args.size() << "\r\n";
        for (const auto &a : args) req << '$' << a.size() << "\r\n" << a << "\r\n";
        const std::string data = req.str();
        if (!writeAll(data, err)) return false;
        std::string line;
        if (!readLine(&line, err)) return false;
        if (line.empty() || line[0] == '-')
        {
            if (err) *err = line.empty() ? "empty redis reply" : line.substr(1);
            return false;
        }
        if (simple && line[0] == '+') *simple = line.substr(1);
        else if (simple && line[0] == ':') *simple = line.substr(1);
        return true;
    };
    if (!password.empty())
    {
        std::string simple;
        if (!sendCmd({"AUTH", password}, &simple) || simple != "OK")
        {
            if (err && err->empty()) *err = "redis AUTH failed";
            ::close(fd_);
            fd_ = -1;
            return false;
        }
    }
    if (db != 0)
    {
        std::string simple;
        if (!sendCmd({"SELECT", std::to_string(db)}, &simple) || simple != "OK")
        {
            if (err && err->empty()) *err = "redis SELECT failed";
            ::close(fd_);
            fd_ = -1;
            return false;
        }
    }
    return true;
}

bool RedisClient::writeAll(const std::string &data, std::string *err)
{
    size_t off = 0;
    while (off < data.size())
    {
        if (!waitReady(true, err)) return false;
        const ssize_t n = ::send(fd_, data.data() + off, data.size() - off, MSG_NOSIGNAL);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0)
        {
            if (err) *err = "redis write failed";
            return false;
        }
        off += static_cast<size_t>(n);
    }
    return true;
}

bool RedisClient::readLine(std::string *line, std::string *err)
{
    line->clear();
    char c = 0;
    while (true)
    {
        if (!waitReady(false, err)) return false;
        const ssize_t n = ::recv(fd_, &c, 1, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0)
        {
            if (err) *err = "redis read failed";
            return false;
        }
        if (c == '\n')
        {
            if (!line->empty() && line->back() == '\r') line->pop_back();
            return true;
        }
        line->push_back(c);
        if (line->size() > 16 * 1024 * 1024)
        {
            if (err) *err = "redis line too large";
            return false;
        }
    }
}

bool RedisClient::readBulk(std::string *out, std::string *err)
{
    std::string line;
    if (!readLine(&line, err) || line.empty() || line[0] != '$') return false;
    const long long len = std::stoll(line.substr(1));
    if (len < -1 || len > 1024*1024) return false;
    if (len < 0)
    {
        out->clear();
        return true;
    }
    out->assign(static_cast<size_t>(len), '\0');
    size_t off = 0;
    while (off < static_cast<size_t>(len))
    {
        if (!waitReady(false, err)) return false;
        const ssize_t n = ::recv(fd_, &(*out)[off], static_cast<size_t>(len) - off, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0)
        {
            if (err) *err = "redis bulk read failed";
            return false;
        }
        off += static_cast<size_t>(n);
    }
    char crlf[2];
    for (size_t i = 0; i < 2;) {
        if (!waitReady(false, err)) return false;
        const auto n = ::recv(fd_, crlf+i, 2-i, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) return false;
        i += static_cast<size_t>(n);
    }
    if (crlf[0] != '\r' || crlf[1] != '\n')
    {
        if (err) *err = "redis bulk trailer failed";
        return false;
    }
    return true;
}

bool RedisClient::call(const std::vector<std::string> &args,
                       std::string *simple,
                       std::string *bulk,
                       std::vector<std::string> *array,
                       std::string *err)
{
    std::lock_guard<std::mutex> lock(mutex_);
    deadline_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(ioTimeoutMs_);
    bool success = false;
    try {
    success = [&]() -> bool {
    if (fd_ < 0)
    {
        if (err) *err = "redis not connected";
        return false;
    }
    std::ostringstream req;
    req << '*' << args.size() << "\r\n";
    for (const auto &a : args) req << '$' << a.size() << "\r\n" << a << "\r\n";
    if (!writeAll(req.str(), err)) return false;

    std::string line;
    if (!readLine(&line, err) || line.empty()) return false;
    if (line[0] == '+')
    {
        if (simple) *simple = line.substr(1);
        return true;
    }
    if (line[0] == '-')
    {
        if (err) *err = line.substr(1);
        return false;
    }
    if (line[0] == '$')
    {
        const long long len = std::stoll(line.substr(1));
        if (len < -1 || len > 1024*1024) return false;
        std::string body;
        if (len < 0)
        {
            if (bulk) bulk->clear();
            return true;
        }
        body.assign(static_cast<size_t>(len), '\0');
        size_t off = 0;
        while (off < body.size())
        {
            if (!waitReady(false, err)) return false;
            const ssize_t n = ::recv(fd_, &body[off], body.size() - off, 0);
            if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            if (n <= 0)
            {
                if (err) *err = "redis bulk failed";
                return false;
            }
            off += static_cast<size_t>(n);
        }
        char crlf[2];
        for (size_t i = 0; i < 2;) {
            if (!waitReady(false, err)) return false;
            const auto n = ::recv(fd_, crlf+i, 2-i, 0);
            if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            if (n <= 0) return false;
            i += static_cast<size_t>(n);
        }
        if (crlf[0] != '\r' || crlf[1] != '\n') return false;
        if (bulk) *bulk = std::move(body);
        return true;
    }
    if (line[0] == '*')
    {
        const long long n = std::stoll(line.substr(1));
        if (n < 0 || n > 100000) return false;
        if (!array)
        {
            if (err) *err = "unexpected redis array";
            return false;
        }
        array->clear();
        for (long long i = 0; i < n; ++i)
        {
            std::string item;
            if (!readBulk(&item, err)) return false;
            array->push_back(std::move(item));
        }
        return true;
    }
    if (line[0] == ':')
    {
        if (simple) *simple = line.substr(1);
        return true;
    }
    if (err) *err = "unsupported redis reply";
    return false;
    }();
    } catch (...) { if (err) *err = "invalid Redis reply"; }
    // Never reuse a stream after a timeout, partial write or parse error.
    if (!success && fd_ >= 0) { ::close(fd_); fd_ = -1; }
    return success;
}

bool RedisClient::waitReady(bool writing, std::string *err)
{
    for (;;) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline_ - std::chrono::steady_clock::now()).count();
        if (left <= 0) { if (err) *err = "redis command timeout"; return false; }
        pollfd pfd{}; pfd.fd = fd_; pfd.events = writing ? POLLOUT : POLLIN;
        const int rc = ::poll(&pfd, 1, static_cast<int>(left));
        if (rc < 0 && errno == EINTR) continue;
        if (rc > 0 && !(pfd.revents & POLLNVAL)) return true;
        if (err) *err = "redis command timeout/poll failure";
        return false;
    }
}

bool RedisClient::setExIfNewer(const std::string &key, const std::string &value,
                              uint64_t revision, unsigned ttlSec, std::string *err)
{
    const std::string script =
        "local old=redis.call('GET',KEYS[1]); if old then local ok,t=pcall(cjson.decode,old); "
        "if ok and tonumber(t.revision or 0)>=tonumber(ARGV[1]) then return 0 end end; "
        "redis.call('SET',KEYS[1],ARGV[2],'EX',ARGV[3]); return 1";
    std::string result;
    return call({"EVAL",script,"1",key,std::to_string(revision),value,std::to_string(ttlSec)},
                &result,nullptr,nullptr,err) && (result == "0" || result == "1");
}

bool RedisClient::ping(std::string *err)
{
    std::string simple;
    return call({"PING"}, &simple, nullptr, nullptr, err) && simple == "PONG";
}

bool RedisClient::scan(const std::string &pattern,std::string *cursor,std::vector<std::string> *keys,std::string *err) {
    std::vector<std::string> reply;
    if(!call({"EVAL","local r=redis.call('SCAN',ARGV[1],'MATCH',ARGV[2],'COUNT',64); "
        "local a={r[1]}; for _,k in ipairs(r[2]) do a[#a+1]=k end; return a","0",*cursor,pattern},
        nullptr,nullptr,&reply,err) || reply.empty())return false;
    *cursor=reply.front();keys->assign(reply.begin()+1,reply.end());return true;
}

bool RedisClient::eval(const std::string &script,const std::vector<std::string> &keys,
                      const std::vector<std::string> &args,std::string *result,std::string *err) {
    std::vector<std::string> command{"EVAL",script,std::to_string(keys.size())};
    command.insert(command.end(),keys.begin(),keys.end());
    command.insert(command.end(),args.begin(),args.end());
    return call(command,result,nullptr,nullptr,err);
}

bool RedisClient::setEx(const std::string &key, const std::string &value, unsigned ttlSec, std::string *err)
{
    std::string simple;
    return call({"SET", key, value, "EX", std::to_string(ttlSec)}, &simple, nullptr, nullptr, err) &&
           simple == "OK";
}

bool RedisClient::get(const std::string &key, std::string *value, std::string *err)
{
    return call({"GET", key}, nullptr, value, nullptr, err);
}

bool RedisClient::del(const std::string &key, std::string *err)
{
    std::string simple;
    return call({"DEL", key}, &simple, nullptr, nullptr, err);
}

bool RedisClient::keys(const std::string &pattern, std::vector<std::string> *out, std::string *err)
{
    return call({"KEYS", pattern}, nullptr, nullptr, out, err);
}

} // namespace middleware
} // namespace transport
