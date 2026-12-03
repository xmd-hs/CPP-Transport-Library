# Performance and recovery validation, 2026-12-02

## Memory diagnosis and change

The upload workload uses 128 clients, 8 MiB files, 12 waves and one disk worker.
The backend runs in WSL Linux; files are on tmpfs. Each wave verifies SHA-256.
Resource snapshots are taken from /proc; queue and allocator snapshots come
from the middleware status endpoint. Peaks sampled every 50 ms can miss spikes.

| Variant | RSS peak KiB | RSS after 5 seconds idle KiB | Pool reserved bytes |
| --- | ---: | ---: | ---: |
| Original payload and network pool allocations | 248628 | 198556 | 246513664 |
| System allocation for disk payloads and large network buffers | 190024 | 142384 | 7798784 |
| Same allocation change plus idle system allocator reclaim | 189448 | 13664 | 7372800 |

All variants completed 1536 uploads with correct hashes and zero probe failures.
Final connection and pending-disk counts were zero; FDs returned to 20. The
pool's reserved-byte reduction and glibc reclaim response identify allocator
retention as a major contributor. Upstream release allocation counters can be
disabled: zero live_allocs is not proof that no allocations or leaks exist.
This experiment does not replace heap/leak instrumentation.

Large network buffers (at least 64 KiB) now use the system allocator; small
objects and buffers retain the pool. Disk payloads use std::string. A disk
worker calls glibc malloc_trim after one idle second with no outstanding disk
operations, once per work burst across workers. It never trims on a reactor
callback or every allocation. Other libc implementations skip this reclaim.
Reclaim is process-wide on glibc, including in applications embedding Server SDK.
The idle check is a snapshot, so new work may begin during reclaim. Assess its
effect on workloads that alternate bursts with approximately one-second gaps.

## Latency decisions

Disk write reservations are released when completion processing begins, before
the completion can submit more work. A completion can then cancel its session's
10 ms fallback retry and immediately resume buffered writes. Sessions without
their own completion retain the bounded fallback; no unbounded capacity queue
or broadcast wakeup was introduced.

An interleaved experiment compared 4 MiB and 1 MiB sendfile callback budgets:
128 download clients, 8 MiB, 12 waves per run, three runs per variant, same SDK.
The probe reuses one SDK instance but opens a fresh connection per request.
This removes process startup from stat latency while keeping connection costs.

| Budget | P99 across three runs ms | P95 across three runs ms |
| --- | --- | --- |
| 4 MiB baseline | 20.79, 22.95, 21.82 | 17.78, 18.67, 17.63 |
| 1 MiB experiment | 26.65, 25.36, 24.09 | 18.14, 16.71, 15.07 |

The 1 MiB change did not improve P99, so the final default remains 4 MiB.
CLDT_SENDFILE_CALLBACK_BYTES is available for target-specific experiments.
The experiments also include completion changes, so they cannot isolate a
sendfile-only effect. There is no claimed general tail-latency speedup.
TLS trust configuration caching retains per-connection certificate/identity
verification; reload options or recreate the client after replacing CA files.
Connection pooling and TLS session resumption remain separate future features.
Transfer logging is disabled in benchmarks; synchronous application logging
cost is therefore outside their conclusions.

## Fair external comparison

scripts/compare_rsync.py compares the actual SDK/middleware with rsync 3.4.1.
Both use authenticated plain TCP, the same source/filesystem, 8 clients and
32 MiB complete files, no compression or delta transfer, and receiver fsync
before success. Each run removes old targets. One warmup is excluded; execution
order alternates across five measured rounds. Hashing is outside timed regions.
Rsync reverse DNS lookup is disabled and TCP_NODELAY enabled: an initial
approximately 20-second DNS delay was diagnosed and excluded from comparison.

Final results are in rsync-final-comparison.json. WSL /tmp and filesystem caches
participate; results do not represent sustained physical SSD bandwidth. Rsync
has different checksum, process, metadata and publication semantics. Its worker
CPU is not included in the harness's parent process accounting; CPU comparisons
are explicitly unsupported. This is a throughput comparison, not an assertion
that the protocols offer identical features or security.

## Fault and lifecycle regression

scripts/test_recovery.py uses a temporary LD_PRELOAD shim compiled from
scripts/fault_io.c. Only designated test filenames are affected. It covers:

- ENOSPC on pwrite and EIO on fsync, with failure reported instead of success.
- Zero-byte pwrite treated as failure, not an infinite loop.
- EINTR and short pwrite recovered with exact file contents.
- TCP RST during upload, releasing queued work and the file lock.
- Stalled upload expiry while the client keeps its socket open.
- SIGKILL during upload followed by restart and successful replacement.

Every fault is followed by successful upload/download and hash verification;
resources must drain before reuse. It does not simulate host power loss or fill
the real disk. Interrupted destination files can remain partial: atomic file
publication is not implemented by these changes.

Fatal socket sends/reads and SO_ERROR now initiate close, rather than relying
on a later EOF or transfer idle timer. Close is idempotent. A socketpair
regression refuses peer reads while keeping peer writes open, verifying both
send overloads close exactly once without an idle guard. Existing SDK security
tests cover cancellation, stalled TLS upload, callback delivery and client reuse.

## Reproduction and scope

Use scripts/final_validation.sh with the root build directory, SDK executable,
SDK shared library and Linux host IP. It rebuilds with the final 4 MiB budget,
runs CTest, continuous plain/TLS mixed workloads, overloaded upload, external
comparison, SDK security and fault recovery, then creates local binary packages.
Each mixed workload runs for at least 120 seconds plus hash checks and cooldown;
raw output records actual wall time, transfer time, per-wave CPU/RSS/FD samples,
queue peaks, completed files and probe percentiles.

Finite local runs establish observed behavior, not a production memory bound,
absence of all leaks, hours-long stability, WAN capacity or mobile behavior.
Current queue limits exclude connection buffers and allocator overhead. Admission
budgets, tenant authorization, atomic publication, real disks/networks and
platform runtime testing remain release requirements.
