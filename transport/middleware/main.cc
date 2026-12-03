#include <cstdio>
#include <cstdlib>
#include <string>
#include <csignal>
#include <chrono>

#include "EventLoop.h"
#include "Logger.h"
#include "MiddlewareConfig.h"
#include "MiddlewareService.h"

using transport::middleware::MiddlewareConfig;
using transport::middleware::MiddlewareService;
using transport::middleware::applyArgv;

namespace { volatile std::sig_atomic_t stopping = 0;
void requestStop(int) { stopping = 1; } }

int main(int argc, char *argv[])
{
    MiddlewareConfig cfg;
    std::string configPath;
    std::string err;
    if (!applyArgv(argc, argv, &cfg, &configPath, &err) ||
        !transport::middleware::validateConfig(cfg, &err))
    {
        std::fprintf(stderr, "cldt-middleware config error: %s\n", err.c_str());
        std::fprintf(stderr,
                     "usage:\n"
                     "  %s <config.conf>\n"
                     "  %s [port] [root] [threads] [token]\n",
                     argv[0],
                     argv[0]);
        return 1;
    }

    EventLoop loop;
    MiddlewareService service(&loop, cfg);
    service.start();
    std::signal(SIGTERM, requestStop);
    std::signal(SIGINT, requestStop);
    bool draining = false;
    std::chrono::steady_clock::time_point deadline;
    loop.runEvery(0.1, [&] {
        if (!stopping) return;
        if (!draining)
        {
            draining = true;
            service.drain();
            deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        }
        if (service.transferServer().stats().activeConnections == 0) loop.quit();
        // A supervisor may force termination after the documented drain period.
        else if (std::chrono::steady_clock::now() >= deadline) std::_Exit(2);
    });

    std::printf("cldt-middleware data=%s:%u status=%s:%u root=%s config=%s\n",
                cfg.bindIp.c_str(),
                static_cast<unsigned>(cfg.port),
                cfg.statusBindIp.c_str(),
                static_cast<unsigned>(cfg.statusPort),
                cfg.rootDir.c_str(),
                configPath.empty() ? "(argv/defaults)" : configPath.c_str());
    loop.loop();
    return 0;
}
