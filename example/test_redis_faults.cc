#include "RedisClient.h"
#include "MiddlewareTlsProxy.h"
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <thread>

using transport::middleware::RedisClient;
int main(int argc, char **argv) {
    if ((argc == 6 || argc == 7) && std::string(argv[1]) == "tls") {
        const char *host = argc == 7 ? argv[6] : "127.0.0.1";
        transport::middleware::MiddlewareTlsProxy proxy(host,std::atoi(argv[2]),
            host,std::atoi(argv[3]),argv[4],argv[5],8,5000);
        std::string error;
        if (!proxy.start(&error)) { std::cerr << error; return 8; }
        std::cout << "READY" << std::endl;
        std::this_thread::sleep_for(std::chrono::seconds(2));
        const auto start = std::chrono::steady_clock::now();
        proxy.stop();
        if (std::chrono::steady_clock::now()-start > std::chrono::seconds(1)) return 9;
        std::cout << "PASS TLS bounded stop" << std::endl;
        return 0;
    }
    if (argc < 3 || argc > 5) return 2;
    RedisClient redis; std::string error, body;
    const auto port = static_cast<uint16_t>(std::atoi(argv[1]));
    const char *host = argc >= 4 ? argv[3] : "127.0.0.1";
    const char *password = argc == 5 ? argv[4] : "";
    if (!redis.connect(host,port,password,0,300,&error)) { std::cerr << error << '\n'; return 3; }
    if (std::string(argv[2]) == "version") {
        const std::string key = "cldt:test:version";
        if (!redis.setExIfNewer(key,"{\"revision\":3,\"state\":\"cancelled\"}",3,30,&error) ||
            !redis.setExIfNewer(key,"{\"revision\":1,\"state\":\"running\"}",1,30,&error) ||
            !redis.setExIfNewer(key,"{\"revision\":2,\"state\":\"cancelling\"}",2,30,&error) ||
            !redis.get(key,&body,&error) || body.find("cancelled") == std::string::npos) {
            std::cerr << error; return 4;
        }
        redis.del(key,&error);
    } else {
        const auto started = std::chrono::steady_clock::now();
        if (redis.ping(&error) || redis.ok() || redis.ping(&error)) return 5;
        const auto elapsed = std::chrono::steady_clock::now()-started;
        if (elapsed > std::chrono::milliseconds(900)) return 6;
        if (!redis.connect(host,port,"",0,300,&error) || !redis.ping(&error)) return 7;
    }
    std::cout << "PASS " << argv[2] << '\n';
}
