#设置最低版本和项目名称
cmake_minimum_required(VERSION 3.16)
project(muduo-core) #锁定项目的工作目录

option(MUDUO_USE_MEMORY_POOL "Use xmdMemoryPool allocators for core objects and containers" ON)
option(XMD_MEMORY_POOL_SHARED "Link the platform shared xmdMemoryPool package" OFF)

# xmdMemoryPool 2.0.0 的头文件要求 C++14
include(cmake/ModernCpp.cmake)
set (CMAKE_CXX_STANDARD_REQUIRED True)

# v2.0.0 预编译包（2026-12-03 Release assets）：按工具链选择静态/动态包。
if(WIN32 AND MSVC)
    if(XMD_MEMORY_POOL_SHARED)
        set(XMD_MEMORY_POOL_PACKAGE_DIR "${CMAKE_SOURCE_DIR}/third_party/xmdMemoryPool-2.0.0-Windows-AMD64-MSVC-shared")
    else()
        set(XMD_MEMORY_POOL_PACKAGE_DIR "${CMAKE_SOURCE_DIR}/third_party/xmdMemoryPool-2.0.0-Windows-AMD64-MSVC-static")
    endif()
elseif(UNIX AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    if(XMD_MEMORY_POOL_SHARED)
        set(XMD_MEMORY_POOL_PACKAGE_DIR "${CMAKE_SOURCE_DIR}/third_party/xmdMemoryPool-2.0.0-Linux-x86_64-GNU-shared")
    else()
        set(XMD_MEMORY_POOL_PACKAGE_DIR "${CMAKE_SOURCE_DIR}/third_party/xmdMemoryPool-2.0.0-Linux-x86_64-GNU-static")
    endif()
else()
    message(FATAL_ERROR "No bundled xmdMemoryPool v2.0.0 package for ${CMAKE_SYSTEM_NAME}/${CMAKE_CXX_COMPILER_ID}")
endif()
list(PREPEND CMAKE_PREFIX_PATH "${XMD_MEMORY_POOL_PACKAGE_DIR}")
find_package(xmdMemoryPool 2.0.0 EXACT CONFIG REQUIRED)

#链接必要的库，比如刚刚我们写好的在src文件Cmakelists中muduo-core_lib静态库，还有全局链接库
set(LIBRARY_OUTPUT_PATH ${PROJECT_SOURCE_DIR}/lib)
#示例静态库的输出
#set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${PROJECT_SOURCE_DIR}/lib) # 设置静态库输出路径
#设置全局链接库
set(LIBS
    pthread
)

#添加子目录
add_subdirectory(src)
add_subdirectory(transport)
add_subdirectory(transport/sdk)
add_executable(cldt_middleware transport/middleware/main.cc)
target_link_libraries(cldt_middleware PRIVATE transport muduo_core ${LIBS})
set_target_properties(cldt_middleware PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/bin")
install(TARGETS cldt_middleware RUNTIME DESTINATION bin)
install(FILES deploy/middleware.conf DESTINATION etc/cldt)
include(cmake/ServerSdk.cmake)
