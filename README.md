# CLDT C++ Transport Library

CLDT 是提供二进制 SDK 和独立中间件的 C++ 文件传输库。应用可以嵌入客户端或服务端 SDK，也可以部署中间件，通过 CLDT 协议上传、下载和管理传输任务。

仓库保留运行所需源码、公开头文件、CMake、依赖和部署配置。测试、演示、压测脚本及历史报告不随当前源码树分发；下述数据保留开发验证结果。

## 使用方式

| 制品 | 用途 | 平台与接口 |
|---|---|---|
| Client SDK | 集成到已有客户端，连接 CLDT 服务端 | 公开 C ABI，静态或动态链接；Linux、Windows、Android、iOS 平台代码 |
| Server SDK | 嵌入已有服务端进程 | Linux C++，`cldt::server` |
| Middleware | 独立部署文件传输与任务服务 | Linux 进程 `cldt_middleware` |

三者可独立交付。Client SDK 不包含服务端；中间件不要求调用方链接本仓库 SDK。配合使用时文件走 CLDT 数据端口，任务查询和取消走 HTTP 管理端口。

跨平台源码支持不等于全部平台已通过实机验收。服务端依赖 Linux epoll；Windows 内存池包不会使服务端自动支持 Windows。Android/iOS TLS 构建需要对应平台 OpenSSL；iOS 需要 macOS/Xcode。

## 主要能力

- **传输**：上传、下载、Stat、前缀续传、连接复用和并行分段下载。
- **可靠写入**：私有暂存文件、同步落盘与原子替换；发布前失败保留旧版本，同路径上传互斥。
- **安全**：OpenSSL TLS、SDK 证书与主机名校验、token 鉴权、路径校验和根目录隔离。
- **背压**：有界磁盘队列、TLS 会话与应用缓冲预算；连接数、上传大小与空闲超时策略。
- **任务中心**：`task_id`、进度/结果查询、取消、分页与历史保留，独立管理凭证。
- **集群**：可选 Redis 注册与路径归属、SHA-256 副本校验、版本 CAS、补副本/迁移和故障接管。
- **运行观测**：`/health`、`/metrics`、`/status`；SIGTERM/SIGINT 排空连接。

复制需要显式配置。接管以实际可用的已提交副本为前提，Redis 的持久化和高可用需单独部署。

## 构建与运行

服务端推荐 Linux x86-64 / WSL2、GCC、CMake 3.16+ 和 OpenSSL 开发包。最低 C++14，现代模式支持 C++17/C++20。

```bash
sudo apt-get install build-essential cmake libssl-dev
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
./build/bin/cldt_middleware conf/cldt-middleware.conf.example
```

本地配置默认监听 `127.0.0.1:9000` 数据端口和 `127.0.0.1:9100` 管理端口，关闭鉴权和 TLS。正式部署使用 `deploy/middleware.conf`，设置强 `auth_token`、`require_auth=1`、TLS 证书和私钥。管理端口限制在回环或受控网络，任务 API 使用独立 `task_api_token`。

```bash
curl http://127.0.0.1:9100/health
curl http://127.0.0.1:9100/status
curl http://127.0.0.1:9100/metrics
cmake --install build --prefix "$PWD/install"
```

安装后的进程在 `install/bin/`，配置模板在 `install/etc/cldt/`。systemd 单元见 `deploy/cldt-middleware.service`，默认按 `/usr/local/bin/cldt_middleware` 和 `/etc/cldt/middleware.conf` 部署。

主要产物：`build/bin/cldt_middleware`、`lib/libmuduo_core.a`、`lib/libtransport.a`，以及 `build/transport/sdk/` 下的 Client SDK。底层库目前输出到源码目录 `lib/`；不同构建模式应顺序构建，避免同时覆盖输出。

### C++14 与协程

默认 `AUTO` 探测编译器/标准库能力，支持时启用 C++20 协程，否则使用兼容路径。

```bash
# C++14 callback
cmake -S . -B build14 -DCLDT_MODERN_CPP=OFF -DCLDT_COROUTINE_BACKEND=OFF

# 要求 C++20 协程；工具链不满足时配置失败
cmake -S . -B build20 -DCLDT_MODERN_CPP=ON -DCLDT_COROUTINE_BACKEND=ON
```

两种路径均保留 Reactor 与磁盘线程池。C++20 的 TLS 握手、后端连接和双向转发由会话协程驱动；C++14 使用 callback。TLS 使用独立 EventLoop 和非阻塞 socket，不按连接创建线程。客户端 SDK 仍使用其线程模型，协程不表示整个项目无线程，也不保证吞吐更高。

### 独立客户端 SDK

```bash
cmake -S transport/sdk -B build-sdk -DCMAKE_BUILD_TYPE=Release
cmake --build build-sdk --parallel
cmake --install build-sdk --prefix "$PWD/client-sdk"
```

默认静态库且启用 TLS。动态库添加 `-DCLDT_SDK_BUILD_SHARED=ON`；不含 TLS 的包添加 `-DCLDT_SDK_ENABLE_TLS=OFF`。使用方设置 `CMAKE_PREFIX_PATH` 指向安装目录，调用 `find_package(cldt_client_sdk CONFIG REQUIRED)` 并链接 `cldt::client_sdk`，无需编译实现源码。

Linux Server SDK 随根项目安装，使用 `find_package(cldt_server_sdk CONFIG REQUIRED)` 和 `cldt::server`。线程与接口约定见 [Server SDK](transport/server_sdk/README.md)。

### 内存池依赖

内嵌 [xmdMemoryPool v2.0.0](https://github.com/xmd-hs/xmdMemoryPool/releases/tag/v2.0.0) 于 2026-12-03 刷新的 Linux GNU / Windows MSVC shared、static 四种包。上游源提交 `6b6de7598c8a7d2e932a4438394373d529005a73`，校验值见 [SHA256SUMS](third_party/SHA256SUMS-2.0.0.txt)。

默认静态链接；在新构建目录添加 `-DXMD_MEMORY_POOL_SHARED=ON` 选择动态包，运行时需能找到对应 SO/DLL。`-DMUDUO_USE_MEMORY_POOL=OFF` 关闭核心对象/容器的池适配。独立客户端 SDK 不依赖该池。

## 最新测试记录

日期：**2026-12-03**。源码精简前的开发验证结果：

| 项目 | 结果与范围 |
|---|---|
| C++20 全量 CTest | **20/20 通过**，约 88 秒，含新增双向背压回归 |
| TLS 双向背压 | 单连接同时传输各 8 MiB，socket 缓冲限制为 32 KiB；修复后连续 5 次通过，约 2.6–3.1 秒，长度与 SHA-256 一致 |
| C++14 callback | 较早一轮全量 **19/19 通过**，未包含随后新增的双向用例 |
| ASan / UBSan | 较早 C++20 全量 **18/18 通过**，排除故障注入 recovery；最后双向修复未做 sanitizer 重测 |
| 文件可靠性 | 写入/同步错误、短写、连接中断、上传超时与进程重启回归通过 |
| 集群复制 | 明文/TLS 副本、校验、版本冲突、修复、迁移与节点故障接管回归通过 |

本次精简后另从 Git 暂存内容导出干净源码树，验证完整构建、安装、独立 Client SDK 构建/安装及外部 Server SDK 消费编译均成功。安装后的中间件以 8 个 SDK TLS 客户端各上传/下载 8 MiB，全部 SHA-256 校验通过；48 个空闲 TLS 会话前后线程数保持 6。本次未重新执行已经移出源码树的全量 CTest。

### TLS 并发数据

以下在双向 readiness 修复后的 `c1f31bc` 源码上重新采样。环境：WSL Ubuntu、GCC 15.2、OpenSSL 3.5.5、20 个可见逻辑 CPU、Release C++20、更新后的内存池静态包。本机接口 `192.168.80.211`，2 个数据 I/O 线程和 1 个 TLS reactor；按并发量提高连接/会话/预算上限。

每个客户端先上传再下载一个文件，校验证书与 SHA-256。吞吐为上传/下载合计字节除以整轮墙钟时间；每行是单次样本，非重复中位数。

| 并发 | 每文件 MiB | 合计 MiB/s | P50 ms | P95 ms | P99 ms | 峰值 RSS KiB | 采样 CPU 秒 |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 32 | 8 | 451.6 | 520 | 573 | 581 | 24,112 | 1.89 |
| 64 | 8 | 387.7 | 1,245 | 1,302 | 1,318 | 33,328 | 4.31 |
| 128 | 8 | 293.3 | 3,294 | 3,449 | 3,485 | 47,904 | 11.78 |
| 256 | 4 | 257.5 | 3,709 | 4,052 | 4,090 | 94,304 | 12.76 |

四轮文件校验全部通过，进程峰值线程数均为 **6**；每轮随后建立 48 个空闲 TLS 会话，线程数仍为 6。

数据边界：

- 延迟按每次完整上传/下载计时，包含进程启动、建连与握手，不是单包 RTT。
- RSS 包含中间件用户态 OpenSSL 分配，不包含客户端与内核 socket 缓冲。
- CPU 秒覆盖采样区间和后续空闲会话建立，不能直接当作传输期间 CPU 利用率。
- 256 并发文件较小，不是严格的同负载扩展性对比。
- 本机 WSL/文件系统短样本会波动，不代表公网、实际磁盘或移动端容量。高并发吞吐下降、尾延迟上升，需要按真实负载限流。
- 当前没有证据表明协程比 callback 更快；这些数据也不是长期生产稳定性承诺。

## 目录与接口

| 路径 | 内容 |
|---|---|
| `include/`、`src/` | 网络核心、Reactor、连接与缓冲 |
| `transport/include/`、`transport/src/` | 文件协议、存储与传输实现 |
| `transport/async/` | 非阻塞 socket、协程与 callback 适配 |
| `transport/sdk/` | 可独立构建的客户端 SDK |
| `transport/middleware/` | 正式入口、任务、配置与集群实现 |
| `transport/p2p/` | 私有 DHT / 分片传输组件 |
| `cmake/` | 标准探测与 SDK 安装配置 |
| `conf/`、`deploy/` | 运行配置和 systemd 单元 |
| `third_party/` | 校验后的内存池二进制依赖 |

接入文档：[Client SDK](transport/sdk/README.md)、[Server SDK](transport/server_sdk/README.md)、[中间件](transport/middleware/README.md)、[任务 API](transport/middleware/TASKS.md)、[TLS/集群](transport/middleware/CLUSTER.md)、[原子写入/复制](transport/middleware/STORAGE.md)。

项目参考 [muduo](https://github.com/chenshuo/muduo/) 的 Reactor 设计，内存池使用 [xmdMemoryPool](https://github.com/xmd-hs/xmdMemoryPool)。
