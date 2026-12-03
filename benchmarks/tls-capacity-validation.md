# TLS capacity and duplex validation

Date: 2026-12-03. Environment: WSL Ubuntu, GCC 15.2, OpenSSL 3.5.5,
20 visible logical CPUs, local interface 192.168.80.211, Release C++20
coroutine backend, refreshed xmdMemoryPool v2.0.0 static binary.

## Capacity Samples

Each client uploads then downloads one file through the SDK with certificate
verification; all output files passed SHA-256 verification. Each row is one
sample, not a repeated capacity estimate. The server uses two data I/O threads
and one TLS reactor. Session/buffer limits scale with requested concurrency.

| Clients | MiB/file | MiB/s combined | P50 ms | P95 ms | P99 ms | Peak process RSS KiB | Sampled CPU seconds |
|---|---|---|---|---|---|---|---|
| 32 | 8 | 398.5 | 601 | 658 | 665 | 40620 | 2.05 |
| 64 | 8 | 416.5 | 1162 | 1210 | 1228 | 46728 | 4.18 |
| 128 | 8 | 246.5 | 3104 | 4889 | 5025 | 66472 | 11.72 |
| 256 | 4 | 246.7 | 3996 | 4666 | 4708 | 85236 | 13.08 |

Server thread count remained six, including after holding 48 idle TLS clients.
RSS here is process resident memory including user-space OpenSSL allocations;
it excludes kernel socket buffers and SDK client processes. CPU seconds cover
the sampled server interval including idle-session setup, not only file I/O.
Latency includes process startup and TLS handshake. CPU sampling can miss the
first/last interval. These samples were taken before the subsequent duplex
readiness corrections; do not treat them as a final post-fix performance comparison.

The observed throughput decreases beyond 64 clients while latency rises. This
is evidence of a local saturation region, not a production capacity guarantee.
The 256-client row uses smaller files and is not a direct scaling comparison.
No speedup over the callback backend is claimed.

## Duplex Regression

`tls_full_duplex_slow_peer` exercises a single TLS connection carrying an
8 MiB upload and echo response simultaneously. Both socket buffers are limited
to 32 KiB. The client serializes OpenSSL calls in one nonblocking select loop
and consumes decrypted pending bytes without waiting for another socket edge.
Successful runs compare exact length and SHA-256 in both directions.

The new regression found two coroutine progress gaps: pending backend output
after a successful short write was not always included in writable interests;
TLS retry readiness used only the first completed operation and could ignore
other ready operations. Both were corrected. Unrelated client-read interest
is suppressed while an SSL write retry needs writable readiness. The corrected
test passed five consecutive runs, approximately 2.6-3.1 seconds each.

The fixture uses a bounded-buffer echo backend, which naturally stops reading
when sending the reverse stream blocks. This covers simultaneous traffic and
backpressure; it does not model every independent backend failure or long soak.

Run with:

```sh
CLDT_CONTROL_TEST_HOST=<local-ip> ctest --test-dir <build> --output-on-failure
python3 scripts/test_tls_reactor.py --server <middleware> --sdk-sample <sdk-sample> --host <local-ip> --clients 128 --size-mib 8
```
