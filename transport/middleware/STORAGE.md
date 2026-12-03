# 原子上传、复制、迁移与故障接管

## 单机原子发布（默认启用）

FileTransferServer / Server SDK 的服务端上传现在默认使用同一目标目录下的私有暂存文件。接收和异步 pwrite 完成后，执行文件 fsync、renameat 和父目录 fsync，再返回 UploadDone。新建目录的父目录项也会同步。

- 首次上传完成前，公开路径不存在；覆盖上传期间，下载和 stat 仍读取旧版本。
- 同路径上传使用稳定的独立锁文件互斥，不能依靠会被 rename 替换的目标 inode 加锁。
- ENOSPC、文件 fsync 失败、断连、超时或取消发生在发布前时，旧文件保持不变；正常退出清理暂存文件，启动时在取得对应锁后清理遗留暂存数据，不跟随符号链接。
- offset 上传复制已发布版本的前缀：优先使用 reflink，回退为有界缓冲复制，然后接收后缀。不会公开未完成版本；不能再靠 stat 未完成文件获取上传断点。
- 替换文件保留原文件的普通权限位，不把 0600 文件扩大为默认权限。
- rename 之后若目录 fsync 失败，客户端收到错误，但目标可能已经是完整新版本；提交边界故障属于结果不确定，不能承诺报错必然回滚。进程被杀/网络中断也可能丢失已经提交的成功响应。

该规则针对服务端上传。客户端本地下载、并行 range 下载的写入方式没有在本轮改变。`.cldt-` 开头的任意路径组件保留给内部存储，普通数据凭据不能访问。

## 启用独立磁盘副本

保留原有单机与纯路由集群模式，显式配置 `cluster_replicas=2`（支持 2..8）后启用复制存储。每个节点必须使用独立 root_dir、相同副本数、同一个专用 Redis DB 和相同 cluster_token。需要 OpenSSL 构建以进行 SHA-256 校验。

```ini
node_id=node-a
bind_ip=10.0.0.11
port=9000
root_dir=/var/lib/cldt/node-a
status_bind_ip=10.0.0.11
status_port=9100
redis_host=10.0.0.10
redis_port=6379
redis_db=0
redis_password=REPLACE_ME
redis_io_timeout_ms=1000
cluster_lease_sec=15
cluster_replicas=2
cluster_token=REPLACE_WITH_DISTINCT_RANDOM_CLUSTER_SECRET
cluster_transfer_timeout_ms=30000
require_auth=1
auth_token=REPLACE_WITH_DATA_SECRET
task_api_token=REPLACE_WITH_ADMIN_SECRET
```

cluster_token 必须是独立于数据/任务管理凭据的 16..256 位字母、数字、横线或下划线。数据端口上的内部复制请求使用该凭据，不依赖客户端 SDK 动态库。不要混用相同 node_id；租约绑定进程随机身份，第二个同名进程不能接管尚未过期的租约。

通过已有进程内 TLS 启用节点间加密：

```ini
tls_enable=1
tls_bind_ip=10.0.0.11
tls_port=9443
tls_cert_file=/etc/cldt/node-a.pem
tls_key_file=/etc/cldt/node-a.key
cluster_tls_ca_file=/etc/cldt/cluster-ca.pem
```

复制客户端验证 CA 链及节点 advertised data IP，对应证书必须包含该 IP 的 SAN。节点注册同时发布复制端口和 TLS 标志。未开启 TLS 的复制是明文，只适合受控网络；Redis 连接也需部署在受控网络中。

## 提交与一致性

每个版本以 SHA-256 命名，存放在 `.cldt-objects/<digest>`。发送方先同步并安装本地不可变对象，再用 CLDT 内部复制请求发送到其他节点；接收方重新计算完整 SHA-256，匹配后原子落盘。只有达到配置副本数，才以 Redis Lua CAS 发布 `cldt:file:<path-sha256>` 文件清单，再向客户端确认成功。

清单包含随机版本、逻辑路径、长度、内容摘要和实际持有副本的节点/存储卷身份。每次覆盖保留此前清单作为 CAS 条件，提交时还检查当前进程租约；迟到上传、补副本或迁移不能覆盖更新清单。Redis 不可用、副本不足或复制失败时拒绝提交，继续保留旧清单。少副本期间允许读取已提交版本，但不会降级确认只有一份副本的新写入。

清单与此前尽力保存的任务快照不同：文件清单是读取入口，不设 TTL。必须为 Redis 配置适合业务的持久化、备份和高可用；默认临时 Redis 测试实例不代表生产持久性。Redis 元数据彻底丢失时，不会自动从对象目录恢复逻辑文件名；仅备份数据对象不够。当前客户端连接不支持 Redis Cluster MOVED/Sentinel 自动发现，需要提供稳定 Redis endpoint；Lua 使用多个键，不能直接把它当 Redis Cluster 跨槽方案。

复制模式下逻辑文件由清单解析，不保证 root_dir 下存在同名公开文件。切换前的旧目录内容不会被自动导入；应保留旧根目录，通过上传接口把旧文件导入并验证后再切换调用方，不能只打开配置就认定已迁移。

## 故障接管与迁移

1. `GET /owner?path=...` 对已有文件选择当前仍存活且确实记载了该版本的副本；不会把文件哈希重映射到没有副本的任意节点。新路径仍使用 Rendezvous 选择初始节点。
2. 原节点失联、租约过期后，该接口返回存活副本。客户端重新查询并重建连接即可继续访问；在途 TCP 连接会失败，不提供无感续接或自动重放业务操作。
3. 后台每两秒以 SCAN 遍历一页清单，由当前持有者补齐所需位置的副本。新副本确认持久落盘后才 CAS 切换清单位置。原节点回归、新节点加入时同样执行迁移。
4. `.cldt-storage-id` 持久标识存储卷；同名节点换成空卷时，会产生不同卷身份，旧清单不把它视为已有副本。它必须重新接收对象后才能成为持有者。不要删除该文件来进行普通重启。

数据请求的 Redis 和复制工作在独立的 4 个工作线程执行，等待队列上限 32；副本接收的磁盘工作不依赖出站复制线程，避免双向满载互相等待。健康检查继续使用独立 reactor。网络等待检查停止信号；cluster_transfer_timeout_ms 限制一次缓冲传输/等待窗口，不是整个大文件的总时长。

## TLS 会话与应用缓冲预算

内置 TLS 代理由一个专属 EventLoop/Channel 管理会话，不为每个连接创建操作系统线程。`tls_max_sessions` 限制会话总数；`tls_buffer_budget_bytes`（默认 64 MiB，配置范围 851,968 bytes..4 GiB）以原子租约限制应用层每会话缓冲预留。默认每会话按 `3 * 256 KiB + 4 * 16 KiB` 记账；资源在会话关闭后归还。预算耗尽时新 TCP 连接在 TLS 握手前关闭，并增加拒绝计数。`/status` 与 `/metrics` 提供 `tls_buffer_reserved_bytes`、`tls_buffer_budget_bytes`、`tls_buffer_rejections`。

该预算约束的是 CLDT 中间件 TLS 会话的应用缓冲额度，不包括 OpenSSL 内部分配、内核 socket 缓冲、SDK 进程和后端 CLDT 连接的独立内存。它是准入/记账上限，不是 RSS 的硬上限；实际容量还受 `tls_max_sessions` 限制。

C++20 模式下，TLS 后端连接、socket 可读/可写等待、读写完成均通过同一非阻塞 AsyncSocket 接口的 awaitable 适配器；C++14/17 使用相同 socket 与 reactor 的回调适配器。TLS 状态机集中串行化 SSL 操作。上传/下载端到端、取消、超时和退出用例分别测试两种构建。

连接、读、写和 readiness 均提供所属 reactor awaitable；会话任务 scope 取消 I/O 后，等待已排队完成回调排空再释放 SSL/socket。缓冲租约的 admission、拒绝和释放有专门回归。该 scope 的线程安全约定为只在所属 reactor 操作，不用于跨线程取消。

副本数是进程/存储卷数，不自动识别主机或机架故障域；部署方应把副本放在不同主机/磁盘。节点租约可用性不等于逐个对象的实时健康检查；本轮没有加入持续磁盘损坏巡检。旧版本、失败提交和迁移留下的对象暂时保留，未自动删除，避免误删尚未提交或仍被读取的对象；需要规划磁盘容量和后续保留/GC 策略。不能手工清除当前清单引用的对象。

## 观测与验证

状态中提供 cluster_replicas；指标提供 cldt_storage_commits、cldt_storage_repairs、cldt_storage_failures。正确性测试：

```bash
ctest --test-dir BUILD --output-on-failure
# WSL loopback 不可达时，设置 CLDT_CONTROL_TEST_HOST 为本机接口地址
python3 scripts/test_replication.py --server example/cldt_middleware --host 192.168.3.4
python3 scripts/test_replication.py --server example/cldt_middleware --host 192.168.3.4 --tls
```

测试启动独立 Redis 和多个真实中间件进程，覆盖双副本 ACK、摘要错误拒绝、内部鉴权、覆盖上传中断、CAS 冲突、主节点 SIGKILL、少副本拒写、新节点补副本、旧节点回归、并发双向复制、节点加入迁移、空卷重建和 Redis 不可用。测试不模拟整机断电、真实硬盘损坏或跨机房网络。
