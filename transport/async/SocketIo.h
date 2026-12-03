#pragma once
#include "async/AsyncSocket.h"
#ifdef CLDT_USE_COROUTINES
#include "async/coroutine/CoroutineSocket.h"
#endif

namespace transport { namespace async {
inline void socketWait(std::shared_ptr<AsyncSocket> socket,bool writing,Deadline deadline,Cancellation cancel,IoCompletion done) {
#ifdef CLDT_USE_COROUTINES
    waitWithCoroutine(std::move(socket),writing,deadline,cancel,std::move(done));
#else
    if(writing)socket->waitWritable(deadline,cancel,std::move(done));
    else socket->waitReadable(deadline,cancel,std::move(done));
#endif
}
inline void socketRead(std::shared_ptr<AsyncSocket> socket,void *buffer,size_t size,Deadline deadline,Cancellation cancel,IoCompletion done) {
#ifdef CLDT_USE_COROUTINES
    readWithCoroutine(std::move(socket),buffer,size,deadline,cancel,std::move(done));
#else
    socket->readSome(buffer,size,deadline,cancel,std::move(done));
#endif
}
inline void socketWrite(std::shared_ptr<AsyncSocket> socket,const void *buffer,size_t size,Deadline deadline,Cancellation cancel,IoCompletion done) {
#ifdef CLDT_USE_COROUTINES
    writeWithCoroutine(std::move(socket),buffer,size,deadline,cancel,std::move(done));
#else
    socket->writeSome(buffer,size,deadline,cancel,std::move(done));
#endif
}
inline void socketConnect(EventLoop *loop,std::string ip,uint16_t port,Deadline deadline,Cancellation cancel,
    std::function<void(std::shared_ptr<AsyncSocket>,IoResult)> done) {
#ifdef CLDT_USE_COROUTINES
    connectWithCoroutine(loop,std::move(ip),port,deadline,cancel,std::move(done));
#else
    AsyncSocket::connect(loop,ip,port,deadline,cancel,std::move(done));
#endif
}
} }
