set(TRANSPORT_SRCS
    src/AtomicUpload.cc
    src/ProtocolPosix.cc
    src/Codec.cc
    src/DiskIoPool.cc
    src/TransferSession.cc
    src/FileTransferServer.cc
    src/FileTransferClient.cc
    middleware/src/MiddlewareConfig.cc
    middleware/src/MiddlewareService.cc
    middleware/src/MiddlewareTlsProxy.cc
    middleware/src/TlsSession.cc
    middleware/src/RedisClient.cc
    async/AsyncSocket.cc
    middleware/src/ClusterMembership.cc
    middleware/src/ClusterStorage.cc
    middleware/src/TaskRegistry.cc
    middleware/src/TaskHttp.cc
    p2p/src/Sha1.cc
    p2p/src/NodeId.cc
    p2p/src/RoutingTable.cc
    p2p/src/KademliaNode.cc
    p2p/src/TorrentMeta.cc
    p2p/src/PieceStore.cc
    p2p/src/PeerWire.cc
    p2p/src/PeerSession.cc
    p2p/src/TorrentSession.cc
)

# Thread vs coroutine async backends live in separate directories; compile exactly one.
if(CLDT_USE_COROUTINES)
    list(APPEND TRANSPORT_SRCS async/coroutine/AsyncWork.cc)
else()
    list(APPEND TRANSPORT_SRCS async/thread/AsyncWork.cc)
endif()

add_library(transport_wire STATIC src/ProtocolWire.cc)
target_include_directories(transport_wire
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include/cldt/server>
)
if(MSVC)
    target_compile_options(transport_wire PRIVATE /utf-8)
endif()

add_library(transport STATIC ${TRANSPORT_SRCS})

target_include_directories(transport
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/middleware/include>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/p2p/include>
        $<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include/cldt/server>
)

find_package(OpenSSL)
if(OpenSSL_FOUND)
    set(CLDT_SERVER_HAS_OPENSSL ON CACHE INTERNAL "Server archive links OpenSSL Crypto" FORCE)
    # SSL required for in-process TLS terminator; Crypto kept for P2P digests.
    target_link_libraries(transport PUBLIC transport_wire muduo_core ${LIBS} OpenSSL::SSL OpenSSL::Crypto)
    target_compile_definitions(transport PUBLIC P2P_HAVE_OPENSSL=1 CLDT_MIDDLEWARE_HAS_TLS=1)
else()
    set(CLDT_SERVER_HAS_OPENSSL OFF CACHE INTERNAL "Server archive links OpenSSL Crypto" FORCE)
    target_link_libraries(transport PUBLIC transport_wire muduo_core ${LIBS})
    message(WARNING "OpenSSL not found: middleware TLS terminator will not link; disable tls_enable")
endif()
target_compile_options(transport PRIVATE -Wall)

set_target_properties(transport PROPERTIES
    ARCHIVE_OUTPUT_DIRECTORY ${PROJECT_SOURCE_DIR}/lib
)
