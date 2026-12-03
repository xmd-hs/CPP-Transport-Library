# 内存池性能诊断与修复计划

日期：2026-12-02。本文区分已测结果与待验证原因；不把 RSS、分配微基准和文件吞吐当成同一个指标。本文只记录诊断与后续方案，不修改内存池实现。

## 结论

**目前没有证据证明内存池整体慢于系统分配器。**小块、同线程分配释放时池明显更快；较大块时系统分配器在部分尺寸更快；整库传输也呈现上传、下载不同结果。高并发上传后 RSS 明显下降，说明原路径内存保留较高；这不能单独证明分配延迟或总吞吐更优。

仓库提供的是 xmdMemoryPool 2.0.0 预编译静态库与头文件，不含池实现源码。因此本项目可以优化哪些对象进入池、对象如何释放、池何时回收；不能仅依据当前仓库就声称已修复上游 size-class、central-cache 或 thread-cache 算法。

## 已观察到的证据

### 分配微基准

`PERFORMANCE.md` 中的历史 1.0.0 数据不是当前 2.0.0 的证据。当前 `example/bench_allocator.cc` 按线程预热、保持 32 个存活块、五轮交错取中位数，并触碰每块首尾以避免编译器消除。计时包含线程退出，但测试同线程释放，不测跨线程释放和长期保留，也不等同于文件传输。

已知 2.0.0 微基准结果（百万次 alloc/free 对每秒）：

| 单次分配大小 | 线程 | 池 | 系统分配器 | 可复核观察 |
| ---: | ---: | ---: | ---: | --- |
| 64 B | 1 | 148.75 | 51.04 | 池快约 2.9 倍 |
| 256 B | 4 | 351.59 | 132.25 | 池快约 2.7 倍 |
| 4 KiB | 4 | 89.06 | 78.96 | 接近，池略快 |
| 64 KiB | 4 | 42.18 | 74.42 | 系统分配器快约 1.8 倍 |
| 256 KiB | 4 | 9.24 | 2.42 | 池快约 3.8 倍 |
| 1 MiB | 4 | 0.88 | 1.91 | 系统分配器快约 2.2 倍 |

结果非单调，不能用“块越大系统分配器越快”作为规则。需要检查上游 512 KiB 小块池边界和大块缓存路径，并补测边界尺寸。当前只覆盖 1、4 线程，没有跨线程 free。

### 传输内存保留

三次 128 并发上传对照均为 8 MiB 文件、12 轮、一个磁盘 worker、每轮 SHA-256 校验。资源来自 WSL `/proc` 与 middleware 状态端点，50ms 采样可能漏掉短峰值：

| 配置 | RSS 峰值 | 5 秒空闲后 RSS | 池预留字节 |
| --- | ---: | ---: | ---: |
| 网络缓冲和磁盘 payload 都使用池 | 248,628 KiB | 198,556 KiB | 246,513,664 |
| 大网络缓冲与磁盘 payload 改用系统分配器 | 190,024 KiB | 142,384 KiB | 7,798,784 |
| 上项基础上等待空闲回收 | 189,448 KiB | 13,664 KiB | 7,372,800 |

每个配置完成 1,536 次传输，哈希通过；收尾时活跃连接与磁盘队列均为零，服务端 FD 回到 20。此证据支持：大块突发分配留在 xmdMemoryPool/其缓存中的 RSS 是主要问题之一；切换大块路径并回收后可显著降低常驻内存。它**不能区分**池的分配 CPU 成本、thread-cache 页面策略、glibc arena 缓存、连接缓冲生命周期和碎片来源。上游 release 包统计可能关闭，`liveAllocs=0` 不能证明没有分配或泄漏。

### 整库吞吐公平对比

与 rsync 3.4.1 的五轮交错测试使用相同 WSL `/tmp` 文件系统、8 并发、32 MiB 完整文件、认证明文 TCP、接收端 fsync 和成功后 SHA-256。中位数：CLDT 上传 3,273 MiB/s、下载 7,260 MiB/s；rsync 上传 3,841 MiB/s、下载 3,167 MiB/s。CLDT 上传较低、下载较高。两者协议、校验、元数据和发布语义不同，rsync 子进程 CPU 未被 harness 完整计入，因此不做 CPU 对比。缓存/WSL 结果不能代替真实盘和公网比较，也不能把这些差异归因于内存分配器。

数据见 `benchmarks/rsync-final-comparison.json`、`benchmarks/memory-before.json`、`benchmarks/memory-after.json`、`benchmarks/memory-idle-reclaim.json` 和 `PERFORMANCE.md`。

## 为什么池在某些路径不合适

1. **尺寸路径不同。**xmdMemoryPool 头文件暴露 8 字节对齐、512 KiB 小块边界和大块 API，但实现未包含在仓库。微基准在 64 KiB 和 1 MiB 出现系统分配优势，在 256 KiB 又相反，说明应测尺寸类别与并发方式，不能凭一个大块阈值推断。
2. **分配与释放线程可能不同。**事件循环线程创建连接/会话/回调状态，磁盘 worker 处理写入，完成回调再回到 reactor。生产/消费跨线程释放与现有“同线程 malloc/free”微基准不一致，可能触及 remote-free、central-cache 归还或锁路径；目前没有跨线程基准数据证实或量化。
3. **传输完成后仍保留容量。**大队列和大 vector 在 burst 中增长后，释放对象不保证 RSS 立刻下降。旧配置 5 秒后仍保留约 194 MiB RSS 和约 235 MiB 池预留。新测试说明改走系统分配器后 glibc idle trim 能归还大量 RSS；这是保留策略差异，不等同于内存泄漏。
4. **大块对象短命且频繁。**写入 payload、扩容后的网络 buffer 是突发大块。池可减少 malloc/free，却也可能缓存许多页面；系统 allocator 的大块映射/归还行为可能更适合本负载。需同时测分配次数、耗时、minor faults、RSS 和传输吞吐。
5. **现有微基准适用范围窄。**固定 live-set、同线程释放、计时包含线程 join；不代表跨线程 reactor、短命 client、真实传输或 idle RSS。

## 建议修复顺序

### 1. 先测量，不改上游库

在独立构建树扩展基准：大小覆盖 16 B 到 2 MiB 对数区间，密集采样 32/48/64/80/128/256/512 KiB 边界；分别测同线程释放、单 producer/多 consumer、随机 consumer、分配线程退出后的 RSS。每个配置交错至少 7 轮，记录 p50/p95/p99 操作耗时、吞吐、RSS、minor faults、池 reserved/cached bytes。先确认目标平台曲线，避免猜阈值。

### 2. 在本项目增加可配置的分配路由

不重写全局 new/delete。按请求字节数和对齐路由：小型、短命、通常在线程本地释放的对象走池；超过实测阈值的 Buffer/vector capacity、磁盘 payload、TLS/协议批量载荷走系统 allocator。为 `makePoolUnique`、`makePoolShared`、`PoolByteVector` 统一分配/释放规则，避免类型大小/对齐不同造成释放器不匹配。构建期阈值须可回滚，并保证 consumer 的 header、宏定义与静态库 ABI 一致。

### 3. 处理跨线程释放

单独测 reactor producer / disk worker consumer / remote-free。若池 remote-free 明显慢或增长，优先减少不必要的线程间对象所有权转移，或将短命控制块路由到系统分配器；也可在项目层增加有界 worker-local 回收。只有取得上游源码并通过同一 benchmark 证明收益，才考虑修改池内部 central cache/thread cache。

### 4. 建立可预测回收

使用空闲定时器、负载结束显式 trim 或有上限的 per-worker cache 回收突发空闲页面。不要在 reactor 热路径同步全局 trim；测 trim 后下一波吞吐、P99、锁等待和 page faults，防止 RSS 降低却让新 burst 承受缺页/初始化成本。分别验证 xmd 的 `releaseUnused` 与 glibc `malloc_trim` 的调用范围、频率和代价。

### 5. 三套端到端 A/B

相同源代码、ABI、编译参数、文件系统、SYNC/fsync 语义和并发数，对比：A. 全池；B. 全系统 allocator；C. 按实测阈值混合。测小对象 stat、高并发上传、sendfile 下载、TLS mixed、burst 后空闲 RSS 和至少 30 分钟 soak。同步报告吞吐、hash/错误、CPU、RSS、P99。仅在跨轮次收益稳定且无明显回归时改默认策略。

## 验收条件

- pool/system/mixed 至少 7 轮交错；保存原始 JSON、编译器、libc、CPU、WSL/内核和磁盘类型。
- 小块路径不显著退化；大块 RSS 峰值和 5 秒 idle RSS 受控；mixed 的 P99 与吞吐无不可接受回退。
- ASan/UBSan、分配释放压力、跨线程 free、异常析构/over-aligned 类型、真实文件 hash 和取消/断线恢复全通过。
- 不以 `liveAllocs=0` 判断无泄漏；有插桩时使用 heap profiler/leak sanitizer 复核。
- Server SDK 必须和它使用的阈值宏/allocator inline 实现一起重编；不同阈值 header 与旧二进制不能混用。

## 当前边界

此前 1 MiB sendfile callback 对照没有改善 P99，因此保留 4 MiB 默认。纯 TCP 3 分钟 mixed workload 约 33,728 次传输、P99 16.2ms；TLS/stunnel mixed 约 25,344 次、P99 42.3ms。两组无传输失败且连接/FD 最终回落，但测试条件不同，不能据此证明 TLS 下分配器回归。磁盘队列的 64 MiB/1024 操作上限也不包含所有连接 buffer 和 allocator overhead。

仍需真实 SSD/HDD、跨机网络、系统级内存/CPU profiling 和更长稳定性测试，才能给出商用容量与内存上限结论。

