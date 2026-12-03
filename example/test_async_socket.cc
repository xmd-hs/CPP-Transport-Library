#include "async/AsyncSocket.h"
#include "async/SocketIo.h"
#include "EventLoop.h"
#include <sys/socket.h>
#include <unistd.h>
#include <iostream>
using namespace transport::async;
#ifdef CLDT_USE_COROUTINES
OwnedTask ownedRead(std::shared_ptr<AsyncSocket> socket,Cancellation cancel,
                    std::shared_ptr<SocketTaskScope> scope) {
    char buffer[8];
    auto result=co_await readSome(socket,buffer,sizeof(buffer),deadlineNever(),cancel,scope);
    co_return result.error==IoError::kCancelled?TaskResult::Cancelled:
        result.ok()?TaskResult::Ok:TaskResult::Failed;
}
#endif
int main() {
    EventLoop loop;
    int fds[2];if(::socketpair(AF_UNIX,SOCK_STREAM,0,fds))return 1;
    auto socket=AsyncSocket::adopt(&loop,fds[0]);
    Cancellation cancellation;
    int calls=0;bool failed=false,inlineCall=true;
    char buffer[8];
    socketRead(socket,buffer,sizeof(buffer),deadlineAfter(1000),cancellation,[&](IoResult r) {
        ++calls;
        if(inlineCall || r.error!=IoError::kCancelled || !loop.isInLoopThread())failed=true;
        socketWait(socket,false,deadlineAfter(20),Cancellation(),[&](IoResult timed) {
            ++calls;
            if(timed.error!=IoError::kTimeout)failed=true;
            socket->close();socket.reset();loop.quit();
        });
    });
    inlineCall=false;
    loop.runAfter(.01,[&]{cancellation.cancel();});
    loop.runAfter(2,[&]{failed=true;socket->close();loop.quit();});
    loop.loop();::close(fds[1]);
    if(failed || calls!=2)return 2;
    int abandoned[2];if(::socketpair(AF_UNIX,SOCK_STREAM,0,abandoned))return 3;
    auto unused=AsyncSocket::adopt(&loop,abandoned[0]);
    std::weak_ptr<AsyncSocket> weak=unused;unused.reset();::close(abandoned[1]);
    if(!weak.expired())return 4;
    int pairA[2],pairB[2];
    if(::socketpair(AF_UNIX,SOCK_STREAM,0,pairA)||::socketpair(AF_UNIX,SOCK_STREAM,0,pairB))return 5;
    auto a=AsyncSocket::adopt(&loop,pairA[0]);auto b=AsyncSocket::adopt(&loop,pairB[0]);
#ifdef CLDT_USE_COROUTINES
    char token='x';
    if(::write(pairA[1],&token,1)!=1 || ::write(pairB[1],&token,1)!=1)return 6;
    bool both=false;bool timedOut=false;
    waitReadableAnyWithCoroutine(&loop,a,b,deadlineAfter(1000),Cancellation(),{},[&](ReadyAnyResult r){
        both=r.ready==3u && r.result.ok();
        a->close();b->close();a.reset();b.reset();
        ::close(pairA[1]);::close(pairB[1]);loop.quit();
    });
    loop.runAfter(2,[&]{timedOut=true;loop.quit();});loop.loop();
    if(!both||timedOut)return 7;
    int ownedPair[2];if(::socketpair(AF_UNIX,SOCK_STREAM,0,ownedPair))return 8;
    auto ownedSocket=AsyncSocket::adopt(&loop,ownedPair[0]);
    Cancellation ownedCancel;auto scope=std::make_shared<SocketTaskScope>(ownedCancel);
    auto task=ownedRead(ownedSocket,ownedCancel,scope);task.bindScope(scope,ownedCancel);
    bool taskFinished=false,taskDrained=false;
    task.setOnFinished([&]{taskFinished=true;});task.resume();
    loop.runAfter(.01,[&]{task.drain([&]{taskDrained=true;ownedSocket->close();ownedSocket.reset();
        ::close(ownedPair[1]);loop.quit();});});
    loop.loop();
    if(!taskFinished||!taskDrained||task.result()!=TaskResult::Cancelled)return 9;
#else
    a->close();b->close();a.reset();b.reset();::close(pairA[1]);::close(pairB[1]);
#endif
    std::cout<<"PASS idle cancellation, timeout, reactor completion, socket ownership and dual-read wait\n";
}
