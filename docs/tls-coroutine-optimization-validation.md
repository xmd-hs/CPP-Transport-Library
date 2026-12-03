# TLS 协程路径优化与验证记录

日期：2026-12-03

## 本轮调整

- 删除 `TlsSession` 中重复的 `sslReadBuffer_` 成员声明，修复 C++20 构建失败。
- TLS 协程遇到 `SSL_read` / `SSL_write` 的 `WANT_READ` 或 `WANT_WRITE` 时，记录原操作需要的 readiness。对应 socket 就绪前不重试该 SSL 操作，避免因另一个 socket 活跃而反复调用 OpenSSL。
- 保留单 TLS EventLoop、每轮处理预算、双向 readiness 等待、socket task scope 和 TLS 缓冲预算机制。
- 更新 `benchmarks/tls-coroutine-comparison.json`，用 5 轮交替顺序的测试替换此前单轮比较。

## 验证结果

- C++20 coroutine Release 构建成功；完整 CTest **19/19** 通过，耗时约 84 秒。
- C++14 callback Release 构建成功；完整 CTest **19/19** 通过，耗时约 84 秒。
- C++20 ASan/UBSan 构建通过；设置当前 WSL 地址后 CTest **18/18** 通过（按脚本设计排除依赖 fault-injection shim 的 recovery）。
- 最后一次 `WANT_READ/WANT_WRITE` 状态修正后，ASan/UBSan TLS 子集再次通过 **4/4**。
- 最近一次 readiness 重试调整后，C++20 TLS 定向用例 **4/4** 通过：TLS budget、配置/指标、SDK TLS 上传下载与空闲连接线程数检查、TLS 集群复制。
- 48 个空闲 TLS 会话前后 middleware 线程数保持 **6**；传输文件 SHA-256 全部一致。
- TLS coroutine/callback 五轮交替压测吞吐中位数分别为 **435.2 MiB/s** 和 **470.2 MiB/s**。该环境样本波动较大；当前数据没有显示协程路径更快，不应据此声称性能提升。

## 适用范围与待补项

这轮验证覆盖了 SDK 上传/下载、空闲会话、TLS 复制与基本取消/预算测试。现有 TLS 端到端脚本没有构造同一连接上的慢读端全双工长流，也没有测更高并发下 CPU、系统 RSS 和尾延迟；这些需要单独补压测后才能给出生产容量结论。当前正确性门槛通过，但 coroutine backend 仍需关注每轮 readiness await 的状态分配开销，并基于 profiling 决定是否继续减少分配。
