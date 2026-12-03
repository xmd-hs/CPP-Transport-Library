# Linux C++ Server SDK

Client SDK embeds into client applications. Server SDK embeds a CLDT listener
into an existing Linux C++ service. Middleware is a separately deployable
process using the same server engine. None requires the client SDK at runtime.

Build the repository in Release, then install into a dedicated prefix:

```
cmake --install /path/build --prefix /path/cldt-server-sdk
cmake -S /path/cldt-server-sdk/examples/server -B /tmp/server-consumer -DCMAKE_PREFIX_PATH=/path/cldt-server-sdk
cmake --build /tmp/server-consumer
```

Consumers link `cldt::server`; no SDK implementation sources are compiled.
The installed example shows EventLoop + FileTransferServer integration.
Keep the EventLoop/server alive while callbacks and transfers are active.
Configure policies before start. Operations/callbacks execute on reactor threads;
avoid blocking business callbacks. Use the middleware when process lifecycle,
configuration, metrics and systemd deployment are desired out of the box.

This SDK is Linux x86_64 C++14, static libraries with compiler/standard-library
ABI requirements, not the portable client C ABI. It is not a Windows/iOS server
SDK. The bundled pool uses local-exec TLS and cannot be linked into a shared
object. Its dependency package is included; OpenSSL Crypto/system C++ libraries
remain external. Target Linux/glibc/compiler compatibility must be checked.
Server transport is plaintext: expose it through the stunnel TLS configuration
on a trusted loopback network, with a nonempty token. TLS does not provide
per-user storage isolation or protection against malicious local filesystem users.

File access is descriptor-relative and refuses symlinks in the configured root
itself and all relative components. Only regular files are accepted. Do not
grant untrusted local users write access to the storage directory; hard links,
directory renames and same-path concurrent writers need application-level
ownership/isolation. Uploads take nonblocking exclusive flock locks before
truncation, downloads hold shared locks. Conflicts return Busy; existing readers
can coexist. Locks extend through deferred writes/fsync and cooperate across
processes using this protocol. External writers ignoring flock remain unsafe.
Files are written directly, with no atomic publish protocol or generation token
across separate parallel download connections.

Reactor batching is bounded by default (64 accepts and 4 MiB sendfile per callback).
`CLDT_BOUNDED_REACTOR_BATCHES=OFF` is an A/B diagnostic option. Disk queue byte
limits are enforced before submitting work, including each session's high water.
Temporary disk-queue saturation pauses socket reads and retries after 10ms;
buffered bytes are retained until submission succeeds. Actual network/disk
progress extends idle deadlines, failed retries do not. Queue hard limits remain.

Disk completions release queue reservations before resubmission, allowing the
same session to retry immediately instead of always waiting for the timer.
Large network buffers and disk payloads use the system allocator; small objects
retain the pool. On glibc, an idle disk worker performs process-wide malloc_trim
after one second without queued/outstanding disk work, once per work burst.
This also affects allocations in the embedding process. Other libc builds skip
trim. Rebuild consumers using the headers and archives from the same package;
do not mix older inline allocator headers with these binaries.
Memory, latency, comparison and recovery evidence: benchmarks/performance-hardening.md.
