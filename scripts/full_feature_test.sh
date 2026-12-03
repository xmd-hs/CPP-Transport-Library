#!/usr/bin/env bash
# Full functional regression for middleware / SDK / transfer / TLS / cluster.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
source "$ROOT/scripts/private_redis.sh"
BUILD="${ROOT}/build_mw"
SDK_BUILD="${ROOT}/build_sdk_full"
HOST=127.0.0.1
REPORT="${TMPDIR:-/tmp}/cldt_full_feature_report.txt"
: >"$REPORT"
pass() { echo "PASS: $*" | tee -a "$REPORT"; }
skip() { echo "SKIP: $*" | tee -a "$REPORT"; }
fail() { echo "FAIL: $*" | tee -a "$REPORT"; exit 1; }

echo "== 1) build root (middleware + tests + cloud_disk) =="
cmake -S "$ROOT" -B "$BUILD" -DCMAKE_BUILD_TYPE=Release
cmake --build "$BUILD" --parallel --target \
  cldt_middleware test_codec test_buffer test_pool test_disk_io test_idle test_sendfile test_receive \
  cloud_disk_server cloud_disk_client
pass "root targets built"

echo "== 2) build client SDK + samples (TLS on) =="
cmake -S "$ROOT/transport/sdk" -B "$SDK_BUILD" -DCMAKE_BUILD_TYPE=Release \
  -DCLDT_SDK_ENABLE_TLS=ON -DCLDT_SDK_BUILD_EXAMPLE=ON -DCLDT_SDK_BUILD_TASK_ADMIN=ON
cmake --build "$SDK_BUILD" --parallel
SDK_SAMPLE="$SDK_BUILD/cldt_sdk_sample"
MEM_SAMPLE="$SDK_BUILD/cldt_sdk_memory_io_sample"
[[ -x "$SDK_SAMPLE" ]] || SDK_SAMPLE=$(find "$SDK_BUILD" -name cldt_sdk_sample -type f | head -1)
[[ -x "$MEM_SAMPLE" ]] || MEM_SAMPLE=$(find "$SDK_BUILD" -name cldt_sdk_memory_io_sample -type f | head -1)
[[ -n "$SDK_SAMPLE" && -x "$SDK_SAMPLE" ]] || fail "sdk sample missing"
pass "SDK samples built ($SDK_SAMPLE)"

echo "== 3) CTest =="
ctest --test-dir "$BUILD" --output-on-failure
pass "ctest"

echo "== 4) test_codec already in ctest; explicit rerun =="
"$ROOT/example/test_codec" | tee -a "$REPORT"
pass "test_codec"

echo "== 5) cloud_disk upload/download/resume =="
WORK=$(mktemp -d /tmp/cldt_full_XXXX)
cleanup() {
  stop_private_redis
  [[ -n "${PIDS:-}" ]] && for p in $PIDS; do kill "$p" 2>/dev/null || true; done
  rm -rf "$WORK" 2>/dev/null || true
}
trap cleanup EXIT
mkdir -p "$WORK/root" "$WORK/data" "$WORK/certs"
dd if=/dev/urandom of="$WORK/data/small.bin" bs=1M count=2 status=none
dd if=/dev/urandom of="$WORK/data/big.bin" bs=1M count=8 status=none
"$ROOT/example/cloud_disk_server" 19050 "$WORK/root" 2 tok >"$WORK/cloud.log" 2>&1 &
PIDS="$!"
export CLDT_BIND_IP=$HOST
# server already binds; wait
for i in $(seq 1 50); do
  if (echo >/dev/tcp/$HOST/19050) 2>/dev/null; then break; fi
  sleep 0.1
done
# Resume from step 8 if earlier stages already green: allow FULL_FROM=8
STAGE_FROM="${FULL_FROM:-1}"
run_stage() { local n="$1"; shift; [[ "$n" -ge "$STAGE_FROM" ]]; }

if run_stage 5; then
"$ROOT/example/cloud_disk_client" upload $HOST 19050 "$WORK/data/small.bin" docs/small.bin 0 tok
"$ROOT/example/cloud_disk_client" download $HOST 19050 docs/small.bin "$WORK/data/small.out" 0 0 tok
cmp "$WORK/data/small.bin" "$WORK/data/small.out"
"$ROOT/example/cloud_disk_client" upload $HOST 19050 "$WORK/data/big.bin" docs/big.bin 0 tok
HALF=$((4*1024*1024))
truncate -s "$HALF" "$WORK/root/docs/big.bin"
"$ROOT/example/cloud_disk_client" upload $HOST 19050 "$WORK/data/big.bin" docs/big.bin "$HALF" tok
"$ROOT/example/cloud_disk_client" download $HOST 19050 docs/big.bin "$WORK/data/big.out" 0 0 tok
cmp "$WORK/data/big.bin" "$WORK/data/big.out"
pass "cloud_disk upload/download/resume"
kill $PIDS 2>/dev/null || true; wait $PIDS 2>/dev/null || true; PIDS=""
fi

if run_stage 6; then
echo "== 6) SDK interop vs cloud_disk_server =="
python3 "$ROOT/scripts/test_sdk_interop.py" \
  --server "$ROOT/example/cloud_disk_server" \
  --sdk-sample "$SDK_SAMPLE" \
  --sdk-memory-sample "$MEM_SAMPLE" \
  --host "$HOST" --port 19051
pass "SDK interop (+ memory IO if sample present)"
fi

if run_stage 7; then
echo "== 7) middleware policy + SDK transfers =="
python3 "$ROOT/scripts/test_middleware.py" \
  --server "$ROOT/example/cldt_middleware" \
  --sdk-sample "$SDK_SAMPLE" \
  --host "$HOST"
pass "test_middleware.py"
fi

if run_stage 8; then
echo "== 8) task center =="
python3 "$ROOT/scripts/test_tasks.py" \
  --server "$ROOT/example/cldt_middleware" \
  --host "$HOST"
pass "test_tasks.py"
fi

echo "== 9) middleware TLS terminator =="
openssl req -x509 -newkey rsa:2048 -keyout "$WORK/certs/key.pem" -out "$WORK/certs/cert.pem" \
  -days 1 -nodes -subj "/CN=localhost" >/dev/null 2>&1
cat >"$WORK/tls.conf" <<EOF
bind_ip=$HOST
port=19060
root_dir=$WORK/root-tls
io_threads=1
auth_token=tls-token
require_auth=1
status_bind_ip=$HOST
status_port=19160
task_api_token=admin-tls
task_capacity=256
task_retention_sec=600
tls_enable=1
tls_bind_ip=$HOST
tls_port=19460
tls_cert_file=$WORK/certs/cert.pem
tls_key_file=$WORK/certs/key.pem
log_transfers=0
EOF
mkdir -p "$WORK/root-tls"
"$ROOT/example/cldt_middleware" "$WORK/tls.conf" >"$WORK/tls.log" 2>&1 &
PIDS="$!"
for i in $(seq 1 50); do curl -sf "http://$HOST:19160/health" >/dev/null && break; sleep 0.1; done
curl -sf "http://$HOST:19160/health" | grep -q ok
echo | openssl s_client -connect $HOST:19460 -servername localhost -CAfile "$WORK/certs/cert.pem" 2>/dev/null \
  | grep -q "Verify return code: 0"
# SDK TLS upload through terminator
dd if=/dev/urandom of="$WORK/data/tls.bin" bs=1M count=1 status=none
CLDT_TLS_CA="$WORK/certs/cert.pem" CLDT_TLS_SERVER_NAME=localhost \
  "$SDK_SAMPLE" $HOST 19460 tls-token upload "$WORK/data/tls.bin" tls/data.bin
CLDT_TLS_CA="$WORK/certs/cert.pem" CLDT_TLS_SERVER_NAME=localhost \
  "$SDK_SAMPLE" $HOST 19460 tls-token download tls/data.bin "$WORK/data/tls.out"
cmp "$WORK/data/tls.bin" "$WORK/data/tls.out"
pass "TLS terminator + SDK TLS upload/download"
# task API over status
CODE=$(curl -s -o "$WORK/tasks.json" -w "%{http_code}" -H "Authorization: Bearer admin-tls" "http://$HOST:19160/tasks")
[[ "$CODE" == "200" ]] || fail "tasks HTTP $CODE"
pass "task list over TLS middleware status"
kill $PIDS 2>/dev/null || true; wait $PIDS 2>/dev/null || true; PIDS=""

echo "== 10) Private Redis cluster =="
if start_private_redis; then
  mkdir -p "$WORK/root-a" "$WORK/root-b"
  cat >"$WORK/node-a.conf" <<EOF
bind_ip=$HOST
port=19071
root_dir=$WORK/root-a
io_threads=1
auth_token=cluster-tok
require_auth=1
status_bind_ip=$HOST
status_port=19171
task_api_token=admin-cluster
task_capacity=256
task_retention_sec=600
redis_host=127.0.0.1
redis_port=$REDIS_PORT
redis_db=$REDIS_DB
node_id=node-a
advertise_data_ip=$HOST
advertise_status_ip=$HOST
cluster_lease_sec=10
tls_enable=0
tls_port=19471
tls_cert_file=$WORK/certs/cert.pem
tls_key_file=$WORK/certs/key.pem
log_transfers=0
EOF
  cat >"$WORK/node-b.conf" <<EOF
bind_ip=$HOST
port=19072
root_dir=$WORK/root-b
io_threads=1
auth_token=cluster-tok
require_auth=1
status_bind_ip=$HOST
status_port=19172
task_api_token=admin-cluster
task_capacity=256
task_retention_sec=600
redis_host=127.0.0.1
redis_port=$REDIS_PORT
redis_db=$REDIS_DB
node_id=node-b
advertise_data_ip=$HOST
advertise_status_ip=$HOST
cluster_lease_sec=10
tls_enable=0
tls_port=19472
tls_cert_file=$WORK/certs/cert.pem
tls_key_file=$WORK/certs/key.pem
log_transfers=0
EOF
  "$ROOT/example/cldt_middleware" "$WORK/node-a.conf" >"$WORK/node-a.log" 2>&1 &
  PA=$!
  "$ROOT/example/cldt_middleware" "$WORK/node-b.conf" >"$WORK/node-b.log" 2>&1 &
  PB=$!
  PIDS="$PA $PB"
  for i in $(seq 1 50); do
    curl -sf "http://$HOST:19171/health" >/dev/null && curl -sf "http://$HOST:19172/health" >/dev/null && break
    sleep 0.1
  done
  sleep 1
  OWNER_JSON=$(curl -sf "http://$HOST:19171/owner?path=docs/cluster.bin")
  echo "$OWNER_JSON" | tee -a "$REPORT"
  echo "$OWNER_JSON" | grep -q '"node_id"'
  NODES=$("$REDIS_CLI_BIN" -p "$REDIS_PORT" -n "$REDIS_DB" keys 'cldt:node:*' | wc -l)
  [[ "$NODES" -ge 2 ]] || fail "expected 2 redis nodes, got $NODES"
  DATA_PORT=$(python3 -c "import json,sys; print(json.load(sys.stdin)['data_port'])" <<<"$OWNER_JSON")
  dd if=/dev/urandom of="$WORK/data/cluster.bin" bs=1M count=1 status=none
  "$SDK_SAMPLE" $HOST "$DATA_PORT" cluster-tok upload "$WORK/data/cluster.bin" docs/cluster.bin
  "$SDK_SAMPLE" $HOST "$DATA_PORT" cluster-tok download docs/cluster.bin "$WORK/data/cluster.out"
  cmp "$WORK/data/cluster.bin" "$WORK/data/cluster.out"
  # wrong node should reject
  if [[ "$DATA_PORT" == "19071" ]]; then WRONG=19072; else WRONG=19071; fi
  if "$SDK_SAMPLE" $HOST "$WRONG" cluster-tok upload "$WORK/data/cluster.bin" docs/cluster.bin; then
    fail "non-owner upload should fail"
  else
    pass "non-owner upload rejected"
  fi
  TASKS=$(curl -sf -H "Authorization: Bearer admin-cluster" "http://$HOST:19171/tasks")
  echo "$TASKS" | grep -q task_id || echo "$TASKS" | grep -q '"tasks"'
  pass "Redis dual-node ownership + transfer + reject"
  kill $PIDS 2>/dev/null || true; wait $PIDS 2>/dev/null || true; PIDS=""
else
  skip "Redis binaries unavailable or private instance startup failed"
fi

echo "== 11) SDK-only rebuild (independence) =="
cmake -S "$ROOT/transport/sdk" -B "$ROOT/build_sdk_only" -DCMAKE_BUILD_TYPE=Release \
  -DCLDT_SDK_ENABLE_TLS=OFF -DCLDT_SDK_BUILD_TASK_ADMIN=ON >/dev/null
cmake --build "$ROOT/build_sdk_only" --parallel
pass "SDK-only independence build"

echo
echo "======== FULL FEATURE REPORT ========"
cat "$REPORT"
echo "ALL FEATURE CHECKS COMPLETED"
