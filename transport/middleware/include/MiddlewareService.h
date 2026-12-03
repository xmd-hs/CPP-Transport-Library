#pragma once

#include <memory>
#include <string>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "ClusterMembership.h"
#include "ClusterStorage.h"
#include "FileTransferServer.h"
#include "MiddlewareConfig.h"
#include "MiddlewareTlsProxy.h"
#include "TcpServer.h"
#include "TimerId.h"
#include "TaskRegistry.h"
#include <unordered_map>
#include "noncopyable.h"

namespace transport
{
namespace middleware
{

class MiddlewareService : noncopyable
{
public:
    MiddlewareService(EventLoop *loop, MiddlewareConfig config);
    ~MiddlewareService();
    void start();
    void drain();

    const MiddlewareConfig &config() const { return config_; }
    FileTransferServer &transferServer() { return *transfer_; }

private:
    void onStatusConnection(const TcpConnectionPtr &conn);
    void onStatusMessage(const TcpConnectionPtr &conn, Buffer *buf, Timestamp);
    void handleStatusRequest(const TcpConnectionPtr &conn, const std::string &request);
    void handleTaskRequest(const TcpConnectionPtr &, const std::string &, const std::string &, const std::string &);
    void dispatchTaskRequest(const TcpConnectionPtr &, std::string, std::string, std::string);
    std::string renderHealth() const;
    std::string renderMetrics() const;
    std::string renderStatus() const;

    EventLoop *loop_;
    MiddlewareConfig config_;
    std::shared_ptr<TaskRegistry> tasks_;
    std::shared_ptr<ClusterMembership> cluster_;
    std::shared_ptr<ClusterStorage> storage_;
    std::unique_ptr<FileTransferServer> transfer_;
    std::unique_ptr<TcpServer> statusServer_;
    std::unique_ptr<MiddlewareTlsProxy> tlsProxy_;
    std::unordered_map<std::string, TimerId> statusConnections_;
    bool draining_ = false;
    std::mutex controlMutex_;
    std::condition_variable controlCv_;
    std::deque<std::function<void()>> controlQueue_;
    std::vector<std::thread> controlWorkers_;
    bool controlStop_ = false;
};

} // namespace middleware
} // namespace transport
