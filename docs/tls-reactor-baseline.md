# TLS terminator baseline (pre / post reactor)

Capture under identical config before claiming wins:

- `tls_enable=1`, fixed cert, same `tls_max_sessions` / handshake timeout
- Workload: SDK TLS upload+download of 1 MiB (see `scripts/full_feature_test.sh` §9), then a concurrency smoke of N parallel short TLS transfers
- Metrics: OS thread count of `cldt_middleware`, RSS, CPU, wall time, transfer success

**Expected after reactor migration:** thread count no longer scales ~1:1 with TLS sessions (≈ +1 TLS EventLoop thread). Reliability and P99 must not regress; single-core TLS crypto may still cap large-file throughput — shard EventLoops only with data.

| Build | TLS model | Notes |
|-------|-----------|-------|
| Pre | per-session `std::thread` + `poll` | Baseline |
| Post callback | single TLS `EventLoop` + `AsyncSocket` | Default path |
| Post + `CLDT_COROUTINE_BACKEND=ON` | same sockets; connect/read/write/wait use awaitable adapters | TLS session state machine is still callback-orchestrated |

## Reliability And Resource Checks (2026-12-03)

The reactor migration was present locally but needed additional integration and
lifetime fixes. The follow-up connects TLS backend reads to the actual socket
awaiter and fixes:

- Strong Channel/socket callback cycles; callbacks are weak, while in-flight
  connects explicitly retain their socket. Removed Channels survive the active
  poll batch and are reclaimed afterward.
- Buffer invalidation during backend writes; client reads pause while a backend
  write is in flight. TLS writes preserve retry length and allow buffer movement.
- Per-read allocation: one 16KiB backend buffer is reused per active session.
  Consumed download prefixes are compacted so storage does not grow with total
  transferred file size.
- Cross-session OpenSSL error queue contamination: clear the reactor thread's
  error queue before each SSL operation, and block SIGPIPE on the TLS thread.
- Idle cancellation: token subscribers wake the owning reactor immediately,
  with operation generations preventing stale cancellation from affecting reuse.
- Shutdown: sessions settle on the reactor; the stopping thread waits for the
  empty-session notification instead of polling and force-clearing ownership.
- C++14 multi-step callbacks: remove a self-reference in the continuation state
  that retained completed upload locks. Both admission rejection and successful
  completion now have explicit resource-lifetime regression checks.

`scripts/test_tls_reactor.py` uses the existing SDK sample for eight concurrent
8MiB upload/download pairs, checks SHA-256, then holds 48 TLS connections and
asserts that thread count increases by at most one. It checks graceful shutdown
after closing idle peers, respecting middleware's existing drain policy.
`control_faults` separately verifies stopping the proxy with partial TLS records,
non-reading clients and non-reading backends. `async_socket` checks cancellation
without readiness, deadlines, reactor affinity and releasing unused sockets.

This validates constant-thread connection handling, not a throughput speedup.
TLS crypto still shares one reactor thread, and total RSS includes OpenSSL
allocations beyond application-buffer watermarks. The configurable global
application buffer budget is implemented; it is not a total RSS hard limit.

Observed C++20 run: eight concurrent upload/download pairs all passed SHA-256;
48 held TLS sessions kept process threads at **6 before / 6 after**. This is a
local WSL test, not a production connection-capacity limit.

Final runtime validation: C++20 full regression **19/19** (85.47s), C++14
fallback full regression **19/19** (82.50s), C++20 ASan/UBSan **18/18**
(69.53s; preload recovery remains in the normal build). Socket tests check
cancellation, expiry, completion affinity, and actual awaitable dispatch. The
multi-step test checks that completed/rejected chains release captured resources.
The C++14 ASan/UBSan run also passed **18/18** after fixing the callback-state
self-reference and adding budget/lifetime tests. A 64 MiB default application
TLS buffer budget is configurable via `tls_buffer_budget_bytes`; status and
Prometheus metrics expose reserved bytes, configured limit, and admission
rejections. A dedicated saturation regression verifies the budget rejects new
handshakes and restores capacity after close. This excludes OpenSSL and kernel
buffers from its accounting.

An exploratory same-host transfer sample is recorded in
`benchmarks/tls-coroutine-comparison.json`: C++20 601 MiB/s vs C++14 604 MiB/s,
P95 234.1 vs 237.5ms, with SHA-256 passing and six threads before/after 48 idle
TLS sessions in both modes. One unpaired run in fixed order is not sufficient
to infer a coroutine speedup; observed throughput is effectively similar. The
C++14 and C++20 ASan/UBSan suites each passed **18/18**. The local root-check
build is configured with C++20 and `CLDT_COROUTINE_BACKEND=ON`. The remaining
work and strict completion gate are in
[tls-coroutine-completion-plan.md](tls-coroutine-completion-plan.md).

The replication restart fixture publishes a fresh ephemeral TLS port to avoid
an outbound connection occupying a stopped node's old test listener port.
Its concurrent topology-change workload retries only explicit routing/Busy/CAS
errors for up to five seconds, allowing membership snapshots to converge;
unknown errors still fail immediately. This does not enable automatic retries
in the production SDK or weaken file integrity checks.

For sanitizer coverage of both implementations:

```sh
CLDT_CONTROL_TEST_HOST=<local-ip> bash scripts/validate_sanitizers.sh
CLDT_CONTROL_TEST_HOST=<local-ip> CLDT_TEST_MODERN_CPP=OFF CLDT_TEST_COROUTINES=OFF \
  bash scripts/validate_sanitizers.sh
```
