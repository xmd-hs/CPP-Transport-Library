# Concurrent transfer validation (2026-12-02)

Changes: accept callbacks admit at most 64 sockets; sendfile callbacks yield
after 4 MiB with syscalls capped at 1 MiB. Level-triggered epoll resumes them.
Disk submission now strictly respects each session's 4 MiB high-water mark.
The 64 MiB/1024-operation global disk queue rejects submissions above capacity;
sessions now preserve input, pause reads and retry after 10ms rather than failing
transfers immediately. No capacity enlargement is involved. Failed retries do
not count as activity, so configured idle deadlines bound stalled operations.
`CLDT_BOUNDED_REACTOR_BATCHES=OFF` enables diagnostic comparison.

## Observed results

WSL Linux interface, Release GCC15.2, tmpfs, plaintext, authenticated SDK
processes, 4 IO threads, SYNC downloads. Each wave verifies every file's SHA-256.
Stat probes run throughout transfers and verification periods; reported latency
includes SDK process startup and thus is not pure server request latency.

| Load | Verified files | Failures | Stat probes | Stat P95 / P99 ms |
|---|---:|---:|---:|---:|
| 32 clients x 16 MiB x 3 waves | 96 | 0 | 133 | 11.99 / 21.76 |
| 64 clients x 16 MiB x 8 waves | 512 | 0 | 661 | 7.14 / 35.82 |
| 128 clients x 8 MiB x 10 waves | 1280 | 0 | 799 | 13.11 / 60.74 |

128-client per-wave aggregate throughput spans 3257..5125 MiB/s. A preceding
64-client unbounded-callback run passed 512 files and reported P99 45.31 ms
versus 35.82 ms above. Runs were not randomized/interleaved, filesystem access
hardening also changed between builds, probes include verification downtime,
and packaging overlapped part of the 128-client run. Do not interpret these
as an isolated causal speedup or production P99. Raw JSON files retain samples.

## Security and integration

Server file access uses openat directory descriptors, NOFOLLOW and regular-file
checks, preventing relative symlink traversal and FIFO blocking. Missing roots
fail closed; uploads above signed 64-bit offset range are rejected. Port reuse
now follows TcpServer's explicit option instead of being enabled unconditionally.
Failed C++ stat requests deliver their callback instead of silently discarding it.
Middleware regression covers symlink/FIFO rejection in addition to prior bounds.

Eight CTest cases and the SDK's 33 security checks pass with middleware backend.
The Linux C++ Server SDK now installs headers, static archives, pool dependency,
CMake imported targets and a standalone consumer. The consumer compiles only
its own main.cc and links the installed binaries. Portable Client SDK and
middleware remain separate artifacts. ABI/compiler restrictions are documented.

## Remaining engineering priorities

1. Replace timed capacity retries with fair capacity notifications if profiling
   shows polling costs; add per-tenant quotas and overall connection-memory
   budgets. Per-session buffers are outside the global disk queue byte count.
2. Long-running mixed TLS upload/download on real SSD/HDD, measuring CPU, RSS,
   descriptor counts, request latency and errors. Current tests are short local
   validation and cannot certify commercial readiness or capacity.
3. Nonblocking flock now excludes writers and read/write overlap on the same
   inode until disk completion, including cooperating processes. Atomic
   temporary-file publication and generation checks for separate parallel
   download connections remain future work. Current API writes in place.
4. Local filesystem trust: symlinks are refused, but hardlinks/directory renames
   by local attackers require storage ownership isolation. Add business-level
   authorization rather than treating one shared token as tenant isolation.
5. Profile synchronous logging and storage metadata operations on reactor
   threads. Optimize measured hotspots without blindly expanding queues/buffers.
6. Connection reuse/TLS session reuse for small operations can reduce handshake
   and thread-start costs; requires explicit cancellation and session lifetime
   semantics, with cross-platform and downgrade regression tests.

Systemd configuration, TLS termination, Windows/Android/iOS validation and
security updates remain part of release engineering, not implied by throughput.

## Follow-up: upload backpressure and writer isolation

`concurrency-upload-32.json`: 32 clients x 8 MiB x 5 waves, 160 files,
SHA-256 PASS, zero stat failures; throughput 1957..3018 MiB/s.

`concurrency-upload-128.json`: 128 clients x 8 MiB x 3 waves, one disk worker,
384 files, SHA-256 PASS, zero stat failures. Throughput 1193..1585 MiB/s;
363 probes, P95 10.21ms / P99 21.60ms, including process startup and probes
between waves/verification. The queue rejected 10,716 capacity submissions,
demonstrating that sessions actually exercised pause/retry recovery without
failing transfers. This counter counts internal submission attempts, not failed
client operations. Timer retry overhead remains a profiling target. No claim
of production memory/latency capacity follows from local tmpfs measurements.

Middleware regressions now hold one upload open, verify conflicting upload and
download return Busy before file truncation, complete the original, verify its
bytes, then verify another upload succeeds after lock release. All eight CTest
cases pass; native integration and 33 SDK/TLS checks pass after backpressure
and locking changes. Last metrics-only changes were covered by CTest.

## Extended validation (2026-12-02)

Retry payloads are retained across disk-capacity rejections, avoiding repeated
allocation/copy of the same input. Client instances cache TLS trust contexts;
set_options invalidates the context, while every connection verifies identity.
Idle and rejected connections are forcibly reclaimed after graceful shutdown.
Middleware regression now checks reclamation with the peer still open.

| Workload | Verified files | Throughput range MiB/s | Stat P99 ms |
| --- | ---: | ---: | ---: |
| 128 upload clients, 8 MiB, 20 waves, tmpfs, one disk worker | 2560 | 1014..2249 | 24.96 |
| 32 TLS download clients, 8 MiB, 20 waves, /tmp | 640 | 1139..2528 | 87.61 |

All SHA-256 checks passed, with zero stat failures. Upload had 654 stat samples,
download 69; probes include client startup/handshake and only run during waves.
These latency results are not directly comparable to earlier idle-inclusive
sampling. Upload encountered 54,173 internal queue-capacity rejections, all
recovered. Sampled queue peak was 67,106,639 bytes (below 64 MiB) and 373 ops
(below 1024). Backend RSS peaked at 262,512 KiB, ending at 210,180 KiB versus
6,044 KiB before load: allocator retention and per-session buffers need further
memory profiling; bounded disk queues do not imply a global memory bound.
Backend FDs returned from a sampled peak of 250 to 20 (21 before).
TLS download backend RSS peaked at 10,160 KiB; FDs returned to 20.

Resources are backend-only 50 ms samples, excluding SDK processes, TLS gateway
and filesystem page cache. WSL local storage/cache and finite waves do not
measure real-network capacity, disk sustained speed, or long-term stability.
No controlled before/after speedup percentage is claimed. Raw evidence:
extended-upload-128.json and extended-tls-disk-download.json.

Linux CTest: 8/8, including peer-held idle/error slot reclamation. SDK security:
34 checks, including repeated TLS requests and trust/hostname reconfiguration.
Windows x64 and Android arm64 TLS-off builds pass; TLS runtime on those targets
and iOS compilation still require platform validation.
