# 中间件任务 API

每次通过鉴权的上传、下载请求创建一个 task。stat、空闲连接、鉴权失败或无法解析的帧不创建任务。任务接纳后发生的参数/文件错误记为 failed。

Client SDK **不依赖**任务中心：不配置 `client_task_id`、不读 `last_server_task_id` 时，行为与连 `cloud_disk_server` 相同。中间件在 UploadDone / DownloadResp 的 extra 中可选公告 `task_id`（旧客户端忽略 extra）；请求 extra 可带可选 `client_task_id`（第三方关联）。任务 HTTP API 仍是独立管理面，凭证与数据面 `auth_token` 分离。

## 配置和权限

```ini
task_api_token=replace-with-a-separate-admin-secret
task_capacity=4096
task_retention_sec=3600
```

任务 API 复用 status HTTP 端口。task_api_token 为空时访问返回 503，内部仍记录任务；所有任务接口都必须提供 Authorization: Bearer TOKEN，缺失或错误返回 401。数据端 auth_token 不会自动获得任务管理权限。密钥最多 256 个不含空白的可打印 ASCII 字符。

这是单一管理者接口：该凭证能查看和取消本进程的全部任务，没有多租户身份或用户归属隔离，不应发给普通 SDK 客户端。管理端口保持回环/受控管理网访问；远程访问需受信 TLS 代理。原有 health/metrics/status 策略保持原样。

## 接口

| 请求 | 行为 |
| --- | --- |
| GET /tasks?limit=50&cursor=0&state=running | 按创建 sequence 升序分页；参数均可省略 |
| GET /tasks/{task_id} | 返回快照；不存在、过期、淘汰、旧进程 ID 返回 404 |
| POST /tasks/{task_id}/cancel | 已请求或正在取消返回 202，已终态返回 200 |

```bash
curl -H "Authorization: Bearer $CLDT_TASK_API_TOKEN" \
  'http://127.0.0.1:9100/tasks?limit=20&state=running'
curl -H "Authorization: Bearer $CLDT_TASK_API_TOKEN" \
  http://127.0.0.1:9100/tasks/TASK_ID
curl -X POST -H "Authorization: Bearer $CLDT_TASK_API_TOKEN" \
  http://127.0.0.1:9100/tasks/TASK_ID/cancel
```

列表结构为 {"tasks":[...],"next_cursor":123,"retained_tasks":456}。
cursor 是不包含该项的 sequence 下界，不是 task_id。把 next_cursor 传到下一页；空页结束本次扫描。并发创建和淘汰使分页不具备事务快照保证。limit 为 1..100，重复/未知/非法参数返回 400。state 支持 running、cancelling、succeeded、failed、cancelled。

任务字段：task_id、sequence、path、direction（upload/download）、state、transferred_bytes、total_bytes、error_code、message、started_at_ms、updated_at_ms、ended_at_ms、client_task_id。时间为 Unix epoch 毫秒，未完成 ended_at_ms=0；过期计算使用单调时钟。ID 由随机进程前缀和递增序号构成，是标识而非凭证。快照不包含密钥。client_task_id 来自客户端可选关联串，可能为空。

path 保留合法 UTF-8，非法 POSIX 文件名字节以 Unicode 替换字符显示；始终使用 task_id 操作任务，不使用显示路径作为唯一标识。

## 进度和完成语义

进度在所属 reactor 每 100ms 采样，结束时补最终更新。快任务可能第一次查询就已完成。续传/范围请求的 total_bytes 是本次传输段字节数，不包含已有前缀；准备文件失败时 total_bytes 可能为 0。

上传 transferred_bytes 是已完成 pwrite 字节；succeeded 需要 fsync 成功。下载 transferred_bytes 是本机 socket/sendfile 已接受字节；不证明远端落盘、哈希验证或业务消费，下载成功只表示服务端发送完成。失败或取消后的字节数是保守快照，可能不含收尾期间才完成的写入。

取消是异步的：先标记 cancelling，再投递到所属 reactor，停止新工作、关闭连接，等待已提交磁盘操作/回调完成并释放文件锁后标记 cancelled。阻塞的磁盘操作无法强制中断。取消和正常完成竞争时，已完成操作可以保持 succeeded/failed；重复取消幂等。generation 检查避免旧取消请求影响复用连接的下一次传输。

取消不会删除、回滚部分文件。SDK 通过原有连接中断错误获知失败，协议未增加远端 task/cancel 错误码。HTTP error_code 是服务端 TransferErrorCode（成功 0，I/O 错误及取消为 5），不是 SDK 的 2000 偏移状态；以 state 区分 cancelled。

## 容量、历史和重启

task_capacity 默认 4096，范围 1..100000，包括活跃和历史任务。满时淘汰最早结束的任务，不淘汰 running/cancelling；全部活跃时，新上传/下载在打开文件前返回原协议 Busy。task_retention_sec 范围 1..604800 秒；终态任务按完成后的 TTL 过期，在任务接纳/查询/取消时惰性清理。历史可能因容量压力提前淘汰；没有 HTTP 查询时表仍有界。

任务只保存在内存，重启全部清空；不提供持久队列、重试调度或重启恢复。SDK 原有续传/范围功能继续有效，每次请求是新的 task。

管理端仍可通过 `GET /tasks` 发现 ID。配合使用时：SDK 可在完成后调用 `cldt_client_last_server_task_id` 读取中间件公告的 id；也可用 `cldt_client_set_client_task_id` 写入自己的关联串（出现在任务 JSON 的 `client_task_id`）。查询/取消继续用任务 HTTP（curl 或可选 `cldt_task_admin`），不要把 `task_api_token` 打进普通终端用户应用。

## 性能与验证

任务观察者在 FileTransferServer 可选；只有中间件启用任务表。独立 Server SDK 不自动承担任务跟踪开销。registry 锁保护短元数据更新/快照复制，JSON 格式化在锁外；结束队列负责过期和淘汰，接纳不扫描全部历史。分页限制返回数量，HTTP 沿用 8192 字节请求头限制、连接上限与超时。

scripts/test_tasks.py 覆盖鉴权、解析边界、容量拒绝、进度/分页、并发幂等取消、待完成磁盘操作的安全取消、连接复用、成功失败、历史淘汰/TTL、慢下载及重启清空。完整回归：ctest --test-dir BUILD --output-on-failure。

