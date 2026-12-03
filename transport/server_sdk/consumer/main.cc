#include <EventLoop.h>
#include <FileTransferServer.h>
#include <InetAddress.h>
#include <cstdlib>

int main(int argc, char **argv)
{
    if (argc != 4) return 1; // port, storage root, token
    const int port = std::atoi(argv[1]);
    if (port < 1 || port > 65535 || !*argv[3]) return 1;
    EventLoop loop;
    transport::FileTransferServer server(&loop, InetAddress(port), argv[2]);
    server.setThreadNum(2);
    server.setAuthToken(argv[3]);
    server.setMaxConnections(128);
    server.start();
    loop.loop();
}
