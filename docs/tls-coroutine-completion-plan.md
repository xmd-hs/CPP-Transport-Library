# TLS 会话协程化：完成计划与验收门槛

日期：2026-12-03。本文定义“TLS 完全适配协程”的结束条件，避免把 C++20 编译通过、或若干 socket awaitable 被调用，误认为 TLS 会话流程已经协程化。

## 结论与剩余范围

当前 TLS 代理已是单独的 Reactor/EventLoop + Channel 驱动，不再每 TLS 连接创建线程。AsyncSocket 提供非阻塞 connect/read/write/readiness、绝对 deadline、取消和同所属 Reactor 完成。C++20 下这些 socket 操作由协程 awaitable 适配；C++14/17 使用相同操作的回调适配。TLS 应用缓冲预算、会话数上限、指标、任务 scope 与退出排空已实现。已有 SDK TLS 并发上传/下载、缓冲预算及明文/TLS 复制测试。

**还未完成的关键项是 `TlsSession` 自身的异步流程仍由回调状态机 `driveTls`、`pumpClientToBackend`、`flushToBackend`、`flushToClient` 编排。** 当前每个 socket 等待可由一个小协程包装后再调用回调。要称作“TLS 会话协程化完成”，C++20 分支应由单个、受 scope 管理的会话协程承担握手、backend 连接、双向 relay 和有序关闭。SSL 状态推进和 readiness 重试也要纳入协程流程。回调兼容分支继续使用同一状态机语义，不维护另一套协议/缓冲实现。

建议按 **4 个实现阶段 + 最终发布门槛**完成。每阶段可单独 review、测试和回滚；除非阶段验收失败，不重做已通过的基础设施。

## 已有能力：不作为待办重复实现

- [x] 专用 TLS EventLoop 和 Acceptor/Channel；TLS 会话不按连接创建操作系统线程。
- [x] AsyncSocket：connect、readSome、writeSome、readiness wait、deadline、取消、generation、reactor-affine completion。
- [x] C++20 awaitable 与 C++14/17 callback 共用 socket backend；TLS connect/read/write/wait 已可走适配器。
- [x] TLS 连接数限制与全局应用缓冲预算 `tls_buffer_budget_bytes`；预算用量、上限及拒绝计数可观测。
- [x] 会话任务 scope 取消 I/O 并等待已登记的完成回调排空；服务关闭等待会话在 reactor 上释放。
- [x] SDK TLS 上传/下载端到端和 48 条空闲连接时线程数检查。
- [x] 普通及 ASan/UBSan 两种模式均有 C++20/C++14 回归记录。

保留已发现的边界：全局预算记账应用层预留缓冲，不包含 OpenSSL、内核、SDK 或后端 CLDT 进程的总 RSS。线程数与吞吐验证是本机单次样本，不构成容量或提速承诺。

## 阶段 1：可拥有、可取消的协程任务

先把当前 `SocketTask` 的 detached coroutine 包装提升为明确的 `Task` / session task ownership。**session 是会话任务唯一 owner**；task scope 保存 join/drain 状态。禁止协程捕获 awaiter 自身裸指针而在操作取消后仍可能被访问；awaiter frame 必须由 operation lease 持有，完成/取消/异常/服务关闭只能走一次 finalization。

完成时应满足：

- session task 返回最终结果，owner 能 `request_stop` 并 `join/drain`；不以无人管理 detached coroutine 为主路径。
- awaiter 的 socket、buffer、SSL/session state 和 cancellation registration 生命周期覆盖挂起期；operation generation 使迟到通知无害。
- completion 只在 socket 所属 reactor 恢复；提交时不得 inline resume。
- admission rejection 不遗留 frame/lease；已接受操作被取消时必有一次结果，或 scope 明确等到执行器完成后才销毁资源。
- callback 与 coroutine 路径统一规定所有权、错误映射、取消和线程亲和。

建议补单元测试：协程在每个挂起点停止、取消与超时同 tick、重复取消、executor 拒绝、shutdown 时回调尚未派发、异常及 late completion；每项检查 frame、scope lease、Channel、FD 和 SSL 数量回归零。

## 阶段 2：把 TLS handshake 与 backend connect 写成协程流程

C++20 分支增加 `TlsSession::run()` 生命周期任务：创建 SSL、运行握手、连接后端，再进入 relay。`SSL_accept` 返回 `WANT_READ` / `WANT_WRITE` 时分别 `co_await` 同一 client socket readiness 操作，重试同一个 SSL 状态；connect 使用绝对 deadline，并和 handshake deadline 共享清楚定义的时间预算。

TLS accept 仍由 Acceptor/Channel callback 收到 fd，再创建受 session owner 管理的 Task。Acceptor 本身不是阻塞任务，无需为了“协程化”废弃 Reactor。

安全规则：

- 单个 TLS session 的 `SSL*` 只可由所属 TLS EventLoop 上的串行 TLS driver 使用。
- 同一 SSL 对象不允许握手、read、write 三个协程并发调用。实现可用一个 session driver 调度各方向，或使用单会话 SSL 操作队列；不能靠多个 `co_await` 猜测无竞争。
- `SSL_get_error` 必须紧接产生错误的 SSL 调用，在同一线程检查；每次 SSL 操作前清理并隔离 OpenSSL thread error queue。
- `WANT_READ` 与 `WANT_WRITE` 可以交叉返回；只等待对应 readiness 并重试原 SSL 操作。SSL_write retry 的 buffer 地址/内容/长度按 OpenSSL 约定保持稳定。
- `SSL_pending()` 有解密数据时继续推进读侧，避免没有新 epoll readiness 时挂住。

callback 分支仍调用现有 handshake 状态机；共用证书上下文、截止时间、TLS 配置和错误分类。若为测试而添加同步状态推进接口，只限非生产测试 helper，不能把阻塞 TLS 引入 reactor。

## 阶段 3：单 owner relay 协程与有界双向背压

将 callback 入口收敛为两种 backend 适配器：C++20 coroutine driver 与 C++14/17 callback driver。C++20 driver 顺序表达双向 relay 与 TLS 操作仲裁；backend 的非阻塞读写通过 AsyncSocket awaitable。若实现两个方向的 relay task，它们不得直接并发调用同一个 SSL；必须把 SSL 操作投递给该 session 的单一 serializer。

沿用已有双缓冲、高低水位、chunk/每轮工作预算和全局 `TlsBufferBudget`，清晰定义：

- backend 读被 client writer 阻塞时停止 read；TLS client 解密数据待发送时，backend writer 停滞要停止继续 SSL_read。
- 达低水位后恢复对应方向；短读/短写保留 offset。
- EOF、TLS `close_notify`、裸 TCP EOF/RST 有不同状态；client 半关闭时按策略 flush 已收数据和 backend 写端关闭，不能直接丢弃另一方向剩余字节。
- 不因 `SSL_pending()` 形成无限 reactor 内循环；每次推进有读写字节预算，未完成工作排回下一轮。
- 缓冲预算 lease 从接入时记账，资源确实释放后归还；指标可反映握手中、转发中、取消中的 session 资源。

不把线程池 `fsync`、大文件 hash 等阻塞运算搬进 TLS reactor。本阶段不改 SDK C ABI、CLDT wire protocol、服务端数据 Reactor 或磁盘线程池。

## 阶段 4：关闭、EOF 和故障注入收口

把所有关闭原因统一到 session task cancellation / shutdown path：

1. 标记 closing、停止接收新操作、取消握手/idle/IO timer。
2. 取消 socket 操作并让 awaiter 恢复为 cancelled/closed；已开始的文件传输交给既有数据面处理。
3. 按有界预算 flush 可安全发送的数据；TLS shutdown 不等待对端无限久。
4. Task join/drain；确认 operation registrations 清零后才 `SSL_free`、关闭 Channel/FD、释放 buffer lease。
5. reactor 上从 sessions map 移除并唤醒代理 stop waiter。

需注入：半条 TLS header/record、错误 TLS record、握手慢客户端、backend connect refused/stall、客户端不读、客户端慢上传、backend 不读/慢写、backend EOF 与 TLS close_notify、RST、同时 full duplex、budget exhaustion、SIGTERM 活跃会话、shutdown 与 timeout/cancel 同时发生。每个失败注入后再成功传一份文件，检查 listener、SSL、FD、协程帧及预算均可复用/回到基线。

## 最终验收：两条构建路径同语义，性能结论有重复样本

### 正确性和安全性

- 通过 SDK 对真实 TLS middleware 上传、下载、stat、覆盖上传、同连接复用；每个结果 SHA-256 相同。
- 取消/超时后上传原子发布语义不变：未提交时旧版本保留。
- 证书及 SDK hostname verification 回归不变；错误 auth token、非法 TLS 和数据断连失败关闭。
- slow reader/writer 期间健康与状态 reactor 仍响应；队列、会话数、buffer budget 有界。
- ASan/UBSan 两种模式均通过；建议额外以 TSan 对 TLS session owner、task scope 和 budget lease 单独运行。

### 两套构建

```bash
cmake -S . -B build-coro -DCLDT_MODERN_CPP=ON -DCLDT_COROUTINE_BACKEND=ON
cmake --build build-coro --parallel
CLDT_CONTROL_TEST_HOST=<local-ip> ctest --test-dir build-coro --output-on-failure

cmake -S . -B build-callback -DCLDT_MODERN_CPP=OFF -DCLDT_COROUTINE_BACKEND=OFF
cmake --build build-callback --parallel
CLDT_CONTROL_TEST_HOST=<local-ip> ctest --test-dir build-callback --output-on-failure
```

两边验证相同状态转移、错误码大类、超时、取消、内存预算及文件结果。接口只能不同在等待表达方式；不能出现一边的 bug 修复未移植到另一边。

### 性能与容量

使用同机器、同 TLS cert、同 SDK library、相同 8/32/64/128 并发、1/8/64 MiB 文件、相同 `tls_max_sessions` / buffer budget / fsync 语义。至少 warmup 1 轮，C++14/20 交替顺序，各跑 5 个测量轮；同时报告中位数与波动范围：吞吐、传输 P50/P95/P99、CPU、峰值 RSS、TLS session 数、线程数、buffer reserved/rejections、失败率、握手时延。包含慢客户端与双向混合负载，不把单次 WSL/tmpfs 数据当作生产承诺。

成功标准不是要求 coroutine 必须更快。需要证明：线程数不随连接数增长；内存预算确实封顶应用缓冲；正确性/延迟没有显著退化；吞吐差异能用重复样本解释。若 C++20 引入的额外 frame allocation 造成退化，应优化 Task/awaiter 分配或保留回调路径作为同等正式后端，不以标准号强制选快慢实现。

## 当前已知边界

- 当前 socket awaitables 有，但 TLS session 的主状态机仍主要是 callback (`driveTls`, `pumpClientToBackend`, `flushToClient`)；这正是核心剩余改造。
- SDK TLS worker/thread 模型和集群复制网络 worker 不属于本轮 TLS 会话收尾，单独建后续任务评估，不作为“TLS 协程全部完成”的阻塞项。
- 当前一条 TLS EventLoop 的加密工作仍由单线程串行执行。若大带宽负载单核 CPU 饱和，后续应以基准数据设计多 TLS EventLoop shard，而不是让单 reactor 超预算工作。
- `tls_buffer_budget_bytes` 只计算应用缓冲预留，不是进程 RSS 总额。
- 对外 Client SDK C ABI、Server SDK ABI 和 wire protocol 保持兼容。

**定义为完成的条件：阶段 1–4 均实现，C++20 的实际 TLS session 生命周期由拥有/可 join 的协程任务驱动，C++14/17 callback 兼容路径全量等价，最终验收矩阵和重复性能报告一并入库。**
