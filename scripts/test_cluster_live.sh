#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
HOST=127.0.0.1
source "$ROOT/scripts/private_redis.sh"
SDK_SAMPLE=$(find "${ROOT}/build_sdk_full" -name cldt_sdk_sample -type f | head -1)
[[ -x "$SDK_SAMPLE" ]] || { echo "build SDK sample first"; exit 1; }
WORK=$(mktemp -d /tmp/cldt_cluster_XXXX)
cleanup() {
  kill ${PA:-} ${PB:-} 2>/dev/null || true
  wait ${PA:-} ${PB:-} 2>/dev/null || true
  stop_private_redis
  rm -rf "$WORK"
}
trap cleanup EXIT
start_private_redis || { echo 'Redis binaries unavailable or private Redis startup failed'; exit 1; }
REDIS_CLI="$REDIS_CLI_BIN"
mkdir -p "$WORK/root-a" "$WORK/root-b" "$WORK/certs" "$WORK/data"
openssl req -x509 -newkey rsa:2048 -keyout "$WORK/certs/key.pem" -out "$WORK/certs/cert.pem" -days 1 -nodes -subj "/CN=localhost" >/dev/null 2>&1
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
redis_io_timeout_ms=1000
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
redis_io_timeout_ms=1000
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
"${ROOT}/example/cldt_middleware" "$WORK/node-a.conf" >"$WORK/node-a.log" 2>&1 & PA=$!
"${ROOT}/example/cldt_middleware" "$WORK/node-b.conf" >"$WORK/node-b.log" 2>&1 & PB=$!
for i in $(seq 1 50); do
  curl -sf "http://$HOST:19171/health" >/dev/null && curl -sf "http://$HOST:19172/health" >/dev/null && break
  sleep 0.1
done
sleep 1
NODES=$("$REDIS_CLI" -p "$REDIS_PORT" -n "$REDIS_DB" keys 'cldt:node:*' | wc -l)
echo "redis nodes=$NODES"
[[ "$NODES" -ge 2 ]]
OWNER_JSON=$(curl -sf "http://$HOST:19171/owner?path=docs/cluster.bin")
OWNER_DOT=$(curl -sf "http://$HOST:19171/owner?path=docs/./cluster.bin")
echo "owner=$OWNER_JSON"
echo "owner_dot=$OWNER_DOT"
NODE_A=$(python3 -c "import json,sys; print(json.load(sys.stdin)['node_id'])" <<<"$OWNER_JSON")
NODE_B=$(python3 -c "import json,sys; print(json.load(sys.stdin)['node_id'])" <<<"$OWNER_DOT")
[[ "$NODE_A" == "$NODE_B" ]]
DATA_PORT=$(python3 -c "import json,sys; print(json.load(sys.stdin)['data_port'])" <<<"$OWNER_JSON")
dd if=/dev/urandom of="$WORK/data/cluster.bin" bs=1M count=1 status=none
"$SDK_SAMPLE" $HOST "$DATA_PORT" cluster-tok upload "$WORK/data/cluster.bin" docs/cluster.bin
"$SDK_SAMPLE" $HOST "$DATA_PORT" cluster-tok download docs/cluster.bin "$WORK/data/cluster.out"
cmp "$WORK/data/cluster.bin" "$WORK/data/cluster.out"
if [[ "$DATA_PORT" == "19071" ]]; then WRONG=19072; else WRONG=19071; fi
set +e
"$SDK_SAMPLE" $HOST "$WRONG" cluster-tok upload "$WORK/data/cluster.bin" docs/cluster.bin
RC=$?
set -e
[[ "$RC" -ne 0 ]]
TASKS=$(curl -sf -H "Authorization: Bearer admin-cluster" "http://$HOST:19171/tasks")
echo "$TASKS" | head -c 300; echo
echo "PASS cluster live: ownership normalize, transfer, non-owner reject, task list"
