#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
BASELINE="${1:?baseline middleware executable required}"
SDK="${2:?SDK sample executable required}"
LIBRARY="${3:?SDK shared library required}"
HOST="${4:-127.0.0.1}"
# Keep benchmark workloads isolated from the comparison harness.
while pgrep -f '^python3 scripts/compare_rsync.py ' >/dev/null; do sleep 1; done
for trial in 1 2 3; do
    order="before after"
    if [ "$trial" = 2 ]; then order="after before"; fi
    for version in $order; do
        SERVER="$BASELINE"
        if [ "$version" = after ]; then SERVER="$ROOT/example/cldt_middleware"; fi
        python3 scripts/bench_concurrency.py --host "$HOST" --server "$SERVER" \
            --sdk-sample "$SDK" --library "$LIBRARY" --clients 128 --size-mib 8 \
            --waves 12 --mode download --label "$version-$trial" \
            --output "benchmarks/fairness-$version-$trial.json" > "/tmp/cldt-fairness-$version-$trial.log"
    done
done
for mode in plain tls; do
    EXTRA=()
    if [ "$mode" = tls ]; then EXTRA+=(--tls); fi
    python3 scripts/bench_concurrency.py --host "$HOST" --server example/cldt_middleware \
        --sdk-sample "$SDK" --library "$LIBRARY" --clients 64 --size-mib 4 --waves 1 \
        --mode mixed --work-dir /tmp --duration-seconds 180 --idle-seconds 5 \
        "${EXTRA[@]}" --output "benchmarks/soak-$mode.json" > "/tmp/cldt-soak-$mode.log"
done
CLDT_TEST_HOST="$HOST" python3 transport/sdk/tests/security_regression.py \
    --library "$LIBRARY" --server example/cldt_middleware --server-kind middleware \
    --output benchmarks/middleware-security-regression.json
python3 scripts/test_recovery.py --host "$HOST" --server example/cldt_middleware \
    --sdk-sample "$SDK" --output benchmarks/fault-recovery.json
