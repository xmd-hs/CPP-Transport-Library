#include "MiddlewareService.h"
#include "TcpConnection.h"
#include "Protocol.h"
#include "EventLoop.h"
#include "CppCompat.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <fcntl.h>
#include <map>
#include <netinet/in.h>
#include <poll.h>
#include <sstream>
#include <chrono>
#include <sys/socket.h>
#include <unistd.h>

namespace transport { namespace middleware {
namespace {
bool number(const std::string &s, uint64_t *out) {
    return compat::parseUnsigned(s.data(),s.size(),out);
}
std::string trim(std::string s) {
    const auto first = s.find_first_not_of(" \t");
    if (first == std::string::npos) return {};
    return s.substr(first, s.find_last_not_of(" \t") - first + 1);
}
bool sameSecret(const std::string &a, const std::string &b) {
    size_t diff = a.size() ^ b.size();
    for (size_t i = 0; i < b.size(); ++i) diff |= (i < a.size() ? unsigned(a[i]) : 0u) ^ unsigned(b[i]);
    return diff == 0;
}
std::string jsonField(const std::string &json, const char *key) {
    const std::string pat = std::string("\"") + key + "\":\"";
    const auto pos = json.find(pat);
    if (pos == std::string::npos) return {};
    const auto start = pos + pat.size();
    const auto end = json.find('"', start);
    if (end == std::string::npos) return {};
    return json.substr(start, end - start);
}
bool httpForwardCancel(const ClusterNode &node, const std::string &token, const std::string &taskId,
                       std::string *body, int *status, unsigned timeoutMs) {
    if (!timeoutMs) timeoutMs = 2000;
    const auto deadline = std::chrono::steady_clock::now()+std::chrono::milliseconds(timeoutMs);
    auto wait = [&](int socket, short events) {
        for (;;) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline-std::chrono::steady_clock::now()).count();
            if (left <= 0) return false;
            pollfd p{}; p.fd = socket; p.events = events;
            const int rc = ::poll(&p,1,static_cast<int>(left));
            if (rc < 0 && errno == EINTR) continue;
            return rc > 0 && !(p.revents & POLLNVAL);
        }
    };
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        ::close(fd); return false;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(node.statusPort);
    if (::inet_pton(AF_INET, node.statusIp.c_str(), &addr.sin_addr) != 1) {
        ::close(fd); return false;
    }
    const int crc = ::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
    if (crc < 0 && errno != EINPROGRESS) { ::close(fd); return false; }
    if (crc < 0) {
        if (!wait(fd,POLLOUT)) { ::close(fd); return false; }
        int soerr = 0; socklen_t len = sizeof(soerr);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &len) < 0 || soerr != 0) {
            ::close(fd); return false;
        }
    }
    std::ostringstream req;
    req << "POST /tasks/" << taskId << "/cancel HTTP/1.1\r\nHost: " << node.statusIp
        << "\r\nAuthorization: Bearer " << token
        << "\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
    const auto payload = req.str();
    for (size_t offset = 0; offset < payload.size();) {
        if (!wait(fd,POLLOUT)) { ::close(fd); return false; }
        const auto n = ::send(fd,payload.data()+offset,payload.size()-offset,MSG_NOSIGNAL);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) { ::close(fd); return false; }
        offset += static_cast<size_t>(n);
    }
    char buf[8192];
    std::string raw;
    for (;;) {
        if (!wait(fd,POLLIN)) { ::close(fd); return false; }
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n < 0) { ::close(fd); return false; }
        if (n == 0) break;
        raw.append(buf, static_cast<size_t>(n));
        if (raw.size() > 1 << 20) { ::close(fd); return false; }
    }
    ::close(fd);
    int code = 0;
    if (std::sscanf(raw.c_str(), "HTTP/1.%*d %d", &code) != 1) return false;
    if (status) *status = code;
    const auto p = raw.find("\r\n\r\n");
    if (body) *body = p == std::string::npos ? std::string() : raw.substr(p + 4);
    return true;
}
}

void MiddlewareService::dispatchTaskRequest(const TcpConnectionPtr &conn, std::string method,
                                           std::string target, std::string request) {
    std::lock_guard<std::mutex> lock(controlMutex_);
    if (controlStop_ || controlQueue_.size() >= 32) {
        conn->send("HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        conn->shutdown(); return;
    }
    if (controlWorkers_.empty()) {
        for (int i = 0; i < 2; ++i) controlWorkers_.emplace_back([this] {
            for (;;) {
                std::function<void()> job;
                {
                    std::unique_lock<std::mutex> guard(controlMutex_);
                    controlCv_.wait(guard, [this] { return controlStop_ || !controlQueue_.empty(); });
                    if (controlStop_) return;
                    job = std::move(controlQueue_.front()); controlQueue_.pop_front();
                }
                try { job(); }
                catch (...) { /* The request deadline closes the peer on failure. */ }
            }
        });
    }
    std::weak_ptr<TcpConnection> peer = conn;
    controlQueue_.emplace_back([this, peer, method, target, request] {
        if (auto connection = peer.lock()) handleTaskRequest(connection, method, target, request);
    });
    controlCv_.notify_one();
}

void MiddlewareService::handleTaskRequest(const TcpConnectionPtr &conn, const std::string &method,
                                         const std::string &target, const std::string &request) {
    auto reply = [&](int code, const std::string &body) {
        const char *reason = code == 200 ? "OK" : code == 202 ? "Accepted" : code == 400 ? "Bad Request" :
            code == 401 ? "Unauthorized" : code == 404 ? "Not Found" : code == 405 ? "Method Not Allowed" : "Service Unavailable";
        std::ostringstream response;
        response << "HTTP/1.1 " << code << ' ' << reason << "\r\nContent-Type: application/json\r\n"
            << "Cache-Control: no-store\r\nConnection: close\r\nContent-Length: " << body.size() << "\r\n";
        if (code == 401) response << "WWW-Authenticate: Bearer\r\n";
        response << "\r\n" << body;
        const auto bytes = response.str();
        // Only the owning reactor touches connection state. The service joins
        // control workers before its EventLoop can be destroyed.
        conn->getLoop()->queueInLoop([conn, bytes] {
            if (conn->connected()) { conn->send(bytes); conn->shutdown(); }
        });
    };
    std::map<std::string, std::string> headers;
    const auto end = request.find("\r\n\r\n");
    size_t pos = request.find("\r\n") + 2;
    bool valid = end != std::string::npos;
    while (valid && pos < end) {
        const auto next = request.find("\r\n", pos);
        const auto line = request.substr(pos, next-pos);
        const auto colon = line.find(':');
        if (colon == std::string::npos || colon == 0) { valid = false; break; }
        auto key = line.substr(0, colon);
        if (key.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != std::string::npos)
        { valid = false; break; }
        std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return std::tolower(c); });
        if (!headers.emplace(key, trim(line.substr(colon+1))).second) { valid = false; break; }
        pos = next+2;
    }
    if (!valid || headers.count("transfer-encoding") ||
        (headers.count("content-length") && headers["content-length"] != "0") || request.size() != end+4)
    { reply(400, "{\"error\":\"invalid request headers/body\"}\n"); return; }

    auto pathOnly = target.substr(0, target.find('?'));
    if (pathOnly == "/owner") {
        if (method != "GET") { reply(405, "{\"error\":\"method not allowed\"}\n"); return; }
        std::string filePath;
        auto query = target.find('?');
        if (query != std::string::npos) {
            std::istringstream input(target.substr(query + 1));
            std::string param;
            while (std::getline(input, param, '&')) {
                const auto equal = param.find('=');
                if (equal == std::string::npos) continue;
                if (param.substr(0, equal) == "path") filePath = param.substr(equal + 1);
            }
        }
        if (filePath.empty()) { reply(400, "{\"error\":\"path required\"}\n"); return; }
        std::string normalized;
        if (!protocol::normalizeRelPath(filePath, &normalized))
        { reply(400, "{\"error\":\"invalid path\"}\n"); return; }
        ClusterNode owner;
        if (cluster_) {
            if (!(storage_?storage_->ownerForPath(normalized,&owner):cluster_->ownerForPath(normalized, &owner)))
            { reply(503, "{\"error\":\"cluster unavailable\"}\n"); return; }
        } else {
            owner.id = config_.nodeId.empty() ? "local" : config_.nodeId;
            owner.dataIp = config_.advertiseDataIp.empty() ? config_.bindIp : config_.advertiseDataIp;
            owner.dataPort = config_.port;
            owner.statusIp = config_.advertiseStatusIp.empty() ? config_.statusBindIp : config_.advertiseStatusIp;
            owner.statusPort = config_.statusPort;
        }
        std::ostringstream body;
        body << "{\"path\":\"" << normalized << "\",\"node_id\":\"" << owner.id
             << "\",\"data_ip\":\"" << owner.dataIp << "\",\"data_port\":" << owner.dataPort
             << ",\"status_ip\":\"" << owner.statusIp << "\",\"status_port\":" << owner.statusPort
             << ",\"local\":" << (!cluster_ || owner.id==config_.nodeId ? "true" : "false")
             << "}\n";
        reply(200, body.str());
        return;
    }

    if (config_.taskApiToken.empty())
    { reply(503, "{\"error\":\"task API disabled; configure task_api_token\"}\n"); return; }
    if (!sameSecret(headers["authorization"], "Bearer " + config_.taskApiToken))
    { reply(401, "{\"error\":\"unauthorized\"}\n"); return; }
    auto path = pathOnly;
    if (path == "/tasks") {
        if (method != "GET") { reply(405, "{\"error\":\"method not allowed\"}\n"); return; }
        uint64_t cursor = 0, limit = 50; std::string state;
        std::map<std::string, std::string> params;
        auto query = target.find('?');
        if (query != std::string::npos) {
            std::istringstream input(target.substr(query+1)); std::string param;
            while (std::getline(input, param, '&')) {
                const auto equal = param.find('=');
                if (equal == std::string::npos || !params.emplace(param.substr(0,equal),param.substr(equal+1)).second)
                { reply(400, "{\"error\":\"invalid query\"}\n"); return; }
            }
        }
        for (const auto &p : params) {
            if (p.first == "cursor") valid = number(p.second, &cursor);
            else if (p.first == "limit") valid = number(p.second, &limit) && limit > 0 && limit <= 100;
            else if (p.first == "state") {
                state = p.second;
                valid = state == "running" || state == "cancelling" || state == "succeeded" || state == "failed" || state == "cancelled";
            } else valid = false;
            if (!valid) { reply(400, "{\"error\":\"invalid query\"}\n"); return; }
        }
        reply(200, tasks_->list(cursor, static_cast<size_t>(limit), state)); return;
    }
    if (target.find('?') != std::string::npos) { reply(400, "{\"error\":\"unexpected query\"}\n"); return; }
    std::string id = path.substr(7);
    const std::string suffix = "/cancel";
    const bool cancel = id.size() > suffix.size() && id.compare(id.size()-suffix.size(),suffix.size(),suffix) == 0;
    if (cancel) id.resize(id.size()-suffix.size());
    if (id.empty() || id.size() > 64 || id.find_first_not_of("0123456789abcdef-") != std::string::npos)
    { reply(404, "{\"error\":\"task not found\"}\n"); return; }
    if (method != (cancel ? "POST" : "GET")) { reply(405, "{\"error\":\"method not allowed\"}\n"); return; }
    if (cancel) {
        std::string remote;
        const int code = tasks_->cancel(id, &remote);
        if (code != 404 || remote.empty() || !cluster_) {
            const auto body = code == 404 ? std::string() : tasks_->get(id);
            reply(body.empty() ? 404 : code, body.empty() ? "{\"error\":\"task not found\"}\n" : body);
            return;
        }
        const std::string ownerId = jsonField(remote, "owner_node");
        ClusterNode owner;
        bool found = false;
        for (const auto &n : cluster_->snapshot()) {
            if (n.id == ownerId) { owner = n; found = true; break; }
        }
        if (!found || ownerId == config_.nodeId) {
            reply(404, "{\"error\":\"task not found\"}\n"); return;
        }
        std::string body; int status = 0;
        if (!httpForwardCancel(owner, config_.taskApiToken, id, &body, &status, config_.redisIoTimeoutMs))
        { reply(503, "{\"error\":\"forward cancel failed\"}\n"); return; }
        reply(status == 0 ? 502 : status, body.empty() ? "{\"error\":\"forward empty\"}\n" : body);
    } else {
        const auto body = tasks_->get(id);
        reply(body.empty() ? 404 : 200, body.empty() ? "{\"error\":\"task not found\"}\n" : body);
    }
}
} }
