#include "MiddlewareTlsProxy.h"
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <iostream>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace transport::middleware;
static int listenOn(uint16_t port) {
  int fd=::socket(AF_INET,SOCK_STREAM,0); if(fd<0)return -1;
  int one=1; setsockopt(fd,SOL_SOCKET,SO_REUSEADDR,&one,sizeof(one));
  sockaddr_in a{};a.sin_family=AF_INET;a.sin_addr.s_addr=htonl(INADDR_LOOPBACK);a.sin_port=htons(port);
  if(bind(fd,reinterpret_cast<sockaddr*>(&a),sizeof(a))||listen(fd,8)){::close(fd);return -1;} return fd;
}
int main(int argc,char**argv) {
  if(argc!=4){std::cerr<<"usage: test_tls_relay tls_port cert key\n";return 2;}
  const auto tlsPort=static_cast<uint16_t>(std::stoi(argv[1]));
  int backend=listenOn(static_cast<uint16_t>(tlsPort-1));if(backend<0)return 3;
  std::thread echo([&]{int fd=accept(backend,nullptr,nullptr);if(fd<0)return;
    char b[16384];for(;;){ssize_t n=recv(fd,b,sizeof(b),0);if(n<=0)break;
      size_t off=0;while(off<static_cast<size_t>(n)){ssize_t w=send(fd,b+off,static_cast<size_t>(n)-off,MSG_NOSIGNAL);if(w<=0)goto done;off+=static_cast<size_t>(w);}
    } done: shutdown(fd,SHUT_WR);close(fd);
  });
  MiddlewareTlsProxy proxy("127.0.0.1",tlsPort,"127.0.0.1",static_cast<uint16_t>(tlsPort-1),argv[2],argv[3],8,5000,8*1024*1024);
  std::string err;if(!proxy.start(&err)){std::cerr<<err<<"\n";close(backend);echo.join();return 4;}
  std::cout<<"READY\n"<<std::flush;
  std::this_thread::sleep_for(std::chrono::seconds(90));
  proxy.stop();close(backend);if(echo.joinable())echo.join();return 0;
}
