#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
BUILD="${1:?root build directory required}"
SDK="${2:?SDK sample executable required}"
LIBRARY="${3:?SDK library required}"
HOST="${4:-127.0.0.1}"
cmake -S "$ROOT" -B "$BUILD" -DCLDT_SENDFILE_CALLBACK_BYTES=4194304
cmake --build "$BUILD" --parallel 8
ctest --test-dir "$BUILD" --output-on-failure
for mode in plain tls; do
    EXTRA=()
    if [ "$mode" = tls ]; then EXTRA+=(--tls); fi
    python3 scripts/bench_concurrency.py --host "$HOST" --server example/cldt_middleware \
        --sdk-sample "$SDK" --library "$LIBRARY" --clients 64 --size-mib 4 --waves 1 \
        --mode mixed --work-dir /tmp --duration-seconds 120 --idle-seconds 5 \
        "${EXTRA[@]}" --label final-4m --output "benchmarks/final-soak-$mode.json" \
        > "/tmp/cldt-final-soak-$mode.log"
done
MUDUO_DISK_IO_WORKERS=1 python3 scripts/bench_concurrency.py --host "$HOST" \
    --server example/cldt_middleware --sdk-sample "$SDK" --library "$LIBRARY" \
    --clients 128 --size-mib 8 --waves 12 --mode upload --idle-seconds 5 \
    --label final-4m --output benchmarks/final-upload-128.json > /tmp/cldt-final-upload.log
python3 scripts/compare_rsync.py --host "$HOST" --server example/cldt_middleware \
    --sdk-sample "$SDK" --clients 8 --size-mib 32 --rounds 5 \
    --output benchmarks/rsync-final-comparison.json
CLDT_TEST_HOST="$HOST" python3 transport/sdk/tests/security_regression.py \
    --library "$LIBRARY" --server example/cldt_middleware --server-kind middleware \
    --output benchmarks/middleware-security-regression.json
python3 scripts/test_recovery.py --host "$HOST" --server example/cldt_middleware \
    --sdk-sample "$SDK" --output benchmarks/fault-recovery.json
bash scripts/package_server_sdk.sh "$BUILD"
bash scripts/package_middleware.sh "$BUILD"
