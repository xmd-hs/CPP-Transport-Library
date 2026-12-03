# Optional modern C++ features

Both the root project and standalone client SDK accept:

```sh
cmake -S . -B build -DCLDT_MODERN_CPP=AUTO
# ON: require supported C++17 facilities; OFF: compile as C++14
```

AUTO compiles and links a probe using integer `from_chars` and `string_view`.
It selects at least C++17 when supported, otherwise C++14. ON fails configuration if
the probe fails. Invalid option values fail rather than silently falling back.
The selected standard is printed at configuration time. Use separate build
directories for each mode. A cross build needs a toolchain able to compile
and link the probe; no target executable is run during detection.

The first consumer is strict decimal parsing for task HTTP numeric parameters.
The C++17 implementation uses `from_chars`; the C++14 implementation uses a
checked decimal loop. Both avoid allocations and exceptions, reject signs,
whitespace, trailing data and overflow, and leave output unchanged on failure.
`cpp_compat` tests boundary semantics in either build.

Public C SDK declarations and protocol bytes are unchanged. Selecting a newer
internal standard does not require the C API caller to compile as C++17, but
binary artifacts still depend on their target platform and runtime ABI.

`CLDT_COROUTINE_BACKEND=AUTO|ON|OFF` additionally probes real C++20 coroutine
compilation/linking. AUTO enables coroutine continuations when supported and
modern mode is enabled. ON requires those capabilities; OFF retains callbacks.
Old build directories previously configured with OFF retain that cached value.

```sh
cmake -S . -B build20 -DCLDT_MODERN_CPP=ON -DCLDT_COROUTINE_BACKEND=ON
cmake -S . -B build17 -DCLDT_MODERN_CPP=ON -DCLDT_COROUTINE_BACKEND=OFF
cmake -S . -B build14 -DCLDT_MODERN_CPP=OFF -DCLDT_COROUTINE_BACKEND=OFF
```

Server storage continuations (`resolve`, atomic prepare, `pwrite`, open/stat,
commit/verify) all go through `transport::async::submitWork` /
`submitSteps`. Backends are **separate trees** (never mixed in one file):

| Build | Sources |
|-------|---------|
| `CLDT_USE_COROUTINES` off | `transport/async/thread/AsyncWork.*` — nested reactor callbacks |
| on | `transport/async/coroutine/AsyncWork.*` — C++20 `co_await` |

`transport/include/CoroutineWork.h` is only a facade that includes one backend.
Shared types live in `transport/async/Types.h`. CMake compiles exactly one
`AsyncWork.cc`. Completion still resumes on the original reactor via the disk /
cluster executors.

**Middleware TLS** uses a dedicated TLS `EventLoopThread` with
`AsyncSocket` + `TlsSession` (Channel-driven handshake/relay). There is no
per-session TLS thread. Awaitable wrappers live in
`transport/async/coroutine/CoroutineSocket.h`; the TLS backend-read path actually
uses these awaitables in C++20 builds, while C++14 retains callback reads.
The SSL handshake and SSL write retry logic remain centralized in TlsSession.
Baseline/metrics notes:
[tls-reactor-baseline.md](tls-reactor-baseline.md). Cluster replica network I/O
and the client SDK worker model are unchanged in this phase.

Validation (2026-12-03, WSL GCC 15.2): modern mode passed all 14 tests
(11 on the initial run, three network cases rerun using the current WSL IP).
C++14 OFF mode passed the full 14-test suite. Standalone SDK builds passed
OFF and AUTO; forcing the capability result to false verified AUTO fallback
and ON configuration rejection. These are Linux checks, not Windows/mobile
toolchain certification.

C++20 continuation validation (2026-12-03): the original 14 regression tests
passed, followed by the new coroutine_work lifetime/error test. A separate
C++20 ASan/UBSan build passed all 14 tests excluding the preload-based recovery
case (66.85 seconds). Standalone SDK AUTO also selected and built C++20.
C++14 callbacks passed the complete 15-test suite (82.36 seconds).
