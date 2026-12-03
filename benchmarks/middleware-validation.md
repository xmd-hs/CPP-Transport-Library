# Middleware validation (2026-12-02)

SDK and service are independent artifacts sharing CLDT. This run verifies the
SDK client against the standalone middleware, not just its HTTP health port.

## Correctness

`scripts/test_middleware.py` passes:

- Negative connection limits, zero/invalid IO threads, port overflow, NaN/Inf/
  trailing garbage timeouts, unknown keys, missing required token rejected.
- SDK authenticated upload/download with byte equality, wrong-token rejection,
  upload-size cap with original file preserved, exact completed-byte metrics.
- JSON with a quote in the storage directory round-trips correctly.
- Data and HTTP connection caps, slow-header deadline, HTTP 400/405/404/431.
- Storage disappearance gives health 503; graceful shutdown reports draining,
  finishes an in-flight upload, persists its contents and exits successfully.
- Original seven CTest cases pass. Integration is also registered with CTest
  when SDK examples and Python are enabled.
- All 33 existing SDK security checks pass with middleware as the real backend
  behind stunnel, including authenticated TLS uploads/downloads and SHA-256.
  Raw results are in `middleware-security-regression.json`.

## Performance

`middleware-comparison.json` retains raw records. WSL Ubuntu, Release GCC15.2,
4 SDK processes each transferring 128 MiB, tmpfs, local interface
192.168.80.211, plaintext with token authentication, 2 reactor threads and 4 disk
workers, SYNC completion. One excluded warmup, then 3 interleaved rounds.
SHA-256 succeeds on every result. Generation and hashing are outside timing;
client startup, connections, transfers and fsync are inside. CPU includes SDK
clients and server. Total measured bytes per direction per run: 512 MiB.

| Backend | Upload median MiB/s | Download median MiB/s | Upload CPU sec | Download CPU sec |
|---|---:|---:|---:|---:|
| Original CLDT service | 2454.93 | 7070.96 | 0.9692 | 0.3026 |
| Middleware | 3493.53 | 7233.52 | 0.6645 | 0.2728 |

Both reuse the same sendfile and async disk engine. Upload short-run variance
is substantial (original 1476..3705, middleware 2914..3681 MiB/s). Middleware
transfer logs and its HTTP listener are disabled for this throughput run;
the original example logs completion, so logging is another confounder. These
figures do not establish a stable speedup, TLS throughput, P99 latency, memory
capacity, slow-disk fairness, or WAN/mobile performance. A service capacity
claim requires target-hardware sustained load with TLS and monitoring enabled.

## Deployment artifact

`scripts/package_middleware.sh` produces a Linux x86_64 executable archive,
production configuration requiring a secret token, systemd unit, stunnel TLS
template, runtime dependency list, and SHA-256 sidecar. SDK packages remain
separate. Local output: `build/releases/middleware/` (ignored by Git).
The archive is ABI-dependent, not a fully static cross-distribution executable.
No new GitHub release is published by these changes.
