# TLS 会话协程化：验收门槛

日期：2026-12-03。

## 完成定义

C++20 构建下，每个 TLS 会话由 **session 拥有的 `OwnedTask`（`TlsSession::run`）** 串行驱动握手、backend 连接、双向 relay 与关闭；`SSL*` 仅在该任务内、所属 TLS EventLoop 上使用。C++14/17 回调路径保留 `driveTls`/pump 状态机，与协程路径共享 AsyncSocket、预算、截止时间与错误分类。

## 阶段落地（代码）

| 阶段 | 状态 | 要点 |
|------|------|------|
| 1 OwnedTask / lease | 完成 | `OwnedTask` 返回 `TaskResult`；`request_stop`/`drain`；awaiter 经 `ResumeSocket` 单次 finalize；完成在所属 reactor 上恢复 |
| 2 handshake + connect | 完成 | `run()`：`SSL_accept` WANT_READ/WRITE → readiness；backend connect 与握手共享绝对 deadline |
| 3 relay + 背压 | 完成 | 单 owner 串行 SSL；`SSL_pending` + 每轮字节预算；高低水位；双向短超时交替等待防饿死；`sslWriteBuf_` 稳定重试 |
| 4 关闭收口 | 完成 | PeerEof（CleanTls/TcpEof/Reset）；client EOF 后 `shutdownWrite(backend)` 半关闭；`enterClosing` 有界 flush → quiet `SSL_shutdown` → scope drain → `SSL_free`/归还 lease |
| 指标 | 完成 | `/metrics` 与 status JSON：`tls_sessions_{active,handshaking,relaying,closing}` |

## 双构建

```bash
cmake -S . -B build_mw_coro -DCLDT_MODERN_CPP=ON -DCLDT_COROUTINE_BACKEND=ON
cmake --build build_mw_coro --parallel --target transport cldt_middleware
cp example/cldt_middleware example/cldt_middleware.coro

cmake -S . -B build_mw -DCLDT_MODERN_CPP=ON -DCLDT_COROUTINE_BACKEND=OFF
cmake --build build_mw --parallel --target transport cldt_middleware
cp example/cldt_middleware example/cldt_middleware.callback

scripts/tls_coro_smoke.sh
scripts/tls_callback_smoke.sh
```

`example/cldt_middleware` 为共享 RUNTIME_OUTPUT，交替构建会覆盖；对比用快照。

## 验证记录（2026-12-03）

| 构建 | Cache | 结果 |
|------|-------|------|
| `build_mw_coro` | `COROUTINE_BACKEND=ON` | `tls_coro_smoke.sh` PASS |
| `build_mw` | `COROUTINE_BACKEND=OFF` | `tls_callback_smoke.sh` PASS |

## 明确未纳入本轮（测试/报告）

- 阶段 1 建议单测矩阵、阶段 4 故障注入矩阵
- 双路径完整 ASan/UBSan/TSan 重跑与 5 轮性能对比报告入库

## 已知非阻塞项

- SDK worker、集群复制网络异步化
- 单 TLS EventLoop 单核加密上限（需基准后再分片）
