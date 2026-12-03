# CLDT 传输中间件

独立进程，把现有 CLDT 数据面做成**中间件服务**；便携客户端 SDK 保持不变，二者互不强制依赖。

## 能力一览

| 平面 | 入口 | 作用 |
|---|---|---|
| 数据面 | `bind_ip:port` CLDT | 上传 / 下载 / Stat，与 `cloud_disk_server` 同协议 |
| 运维面 | `status_bind_ip:status_port` HTTP | `/health`、`/metrics`、`/status` |
| 任务中心 | 同一 status 端口 | `/tasks` 列表 / 查询 / 取消（见 `TASKS.md`） |
| 路径归属 | `GET /owner?path=` | 集群 Rendezvous 哈希查 owner |
| TLS | `tls_port` | 进程内 OpenSSL 终结（见 `CLUSTER.md`） |
| 策略 | 配置文件 | 鉴权、限连、上传大小、空闲超时等 |

## 兼容性

- 现有 `cldt_client_sdk` 仍可直接连**数据端口**。
- `cloud_disk_server` 继续可作为演示；中间件是偏生产形态的入口。
- `FileTransferServer` 新增能力默认关闭/不限，已链接的 C++ 调用方不主动开启则行为不变。

## 运行

```bash
# 仓库构建产物
./example/cldt_middleware conf/cldt-middleware.conf.example

# 与 cloud_disk_server 类似的 argv 形式
./example/cldt_middleware 9000 ./middleware_root 2 my-token
```

运维面自检：

```bash
curl -s http://127.0.0.1:9100/health
curl -s http://127.0.0.1:9100/status
curl -s http://127.0.0.1:9100/metrics
```

传文件（SDK 或 `cloud_disk_client`）走**数据端口**（默认 `9000`），不要连 status 端口。

## SDK 与中间件的关系

SDK 与中间件是**可分开交付**的制品，只共享 CLDT 线协议：

- 应用可嵌入 SDK，连接本中间件或原有 CLDT 服务端。
- 自研 CLDT 客户端也可连中间件，不必链接本仓库 SDK。
- HTTP 状态/任务接口是运维与管控面，不是文件上传下载 API，也不是任意应用的本地 IPC 网关。

两种服务端形态共用同一套 sendfile 下载与异步 pwrite/fsync 上传引擎。指标在传输完成时更新，不是逐包计数。文件成功以同步落盘为准。

TLS：配置项可开启**进程内 TLS 终结**（`tls_enable`，见 `CLUSTER.md`）；代理使用独立 EventLoop 和非阻塞 Channel，不按连接创建线程。`tls_max_sessions` 限制会话数；`tls_buffer_budget_bytes` 默认 64 MiB，限制本进程 TLS 会话的应用层保留/预留缓冲，不包含 OpenSSL、内核 socket 和底层 CLDT 会话内存。状态及 Prometheus 指标报告已预留预算、上限及拒绝次数；预算耗尽时新 TLS 连接在握手前关闭。`deploy/stunnel-server.conf` 仍可作为外部代理方案。

## 部署

在 Linux 上执行 `bash scripts/package_middleware.sh`，可得到含可执行文件、配置、systemd 单元、TLS 模板与运行库清单的归档。该包依赖兼容的 Linux/glibc/libstdc++，不是万能静态可执行文件。SDK 二进制包另行打包。

建议：可执行文件装到 `/usr/local/bin`，创建 `cldt` 服务账号，将 `deploy/middleware.conf` 拷到 `/etc/cldt/middleware.conf` 并设置强 token，安装 `deploy/cldt-middleware.service`。生产模板在未配置 token 时拒绝启动。systemd 会创建 `/var/lib/cldt`；进程以降权运行。对外只暴露 TLS 入口。Status 接口默认无鉴权，应放在回环或受控运维网。

SIGTERM/SIGINT 后停止接入新数据连接，健康检查进入 draining。已有连接最多约 30 秒收尾；超时排空以状态码 2 退出，可能留下部分文件。空闲长连接也计入该时限。systemd 约 35 秒后强制停止。服务端上传先写私有暂存文件并同步，再原子替换公开文件；发布前失败保留旧版本。offset 上传从已发布前缀构建暂存版本。同路径并发上传会以 Busy 拒绝；无关路径可并发，允许多个读者。CLDT 之外的写者需自行遵守 flock 或使用隔离存储。队列背压会暂停读并重试，不丢已缓冲数据；不会放宽 64MiB / 1024 操作的磁盘队列硬上限。

Status HTTP 接受带至多 8192 字节头的 GET。连接有绝对截止时间（`status_timeout_sec`，默认 5 秒，含响应排空）；最多接受 `status_max_connections`（默认 32）路。健康检查覆盖存储可访问性、空闲块与 inode，但不是端到端 fsync 探测。未知配置键与非法数字会拒绝启动。数据面空闲超时为 0 表示显式关闭超时；IO 线程数须为 1..256。

## 回归与性能

```
python3 scripts/test_middleware.py --server example/cldt_middleware --sdk-sample /path/cldt_sdk_sample
python3 scripts/compare_middleware.py --sdk-sample /path/cldt_sdk_sample --host 127.0.0.1 --output benchmarks/middleware-comparison.json
python3 transport/sdk/tests/security_regression.py --library /path/libcldt_client_sdk.so --server example/cldt_middleware --server-kind middleware
```

对比脚本在相同 SDK、鉴权、并发与 fsync 完成语义下交替测不同服务端实现；测量前有一次不计入的预热。CPU 含客户端与服务端；SHA-256 校验在计时外。本机 tmpfs 数据不能代表公网/手机/真实磁盘。上线容量评估前请在目标硬件、真实存储与 TLS 条件下复测。

任务查询/取消、鉴权与保留策略见 [TASKS.md](TASKS.md)。  
集群与进程内 TLS 见 [CLUSTER.md](CLUSTER.md)。

近期内存/恢复与 rsync 对比见 `benchmarks/performance-hardening.md`。Status 含内存池 reserved / cached-page 字节；live 分配为 0 可能表示上游统计未启用。大缓冲走系统分配，glibc 空闲回收不在 reactor 线程上做。这不构成全局内存硬限额。
