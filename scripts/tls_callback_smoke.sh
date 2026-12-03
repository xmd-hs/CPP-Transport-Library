#!/usr/bin/env bash
# Smoke: TLS terminator on callback (CLDT_COROUTINE_BACKEND=OFF) middleware binary.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
HOST=127.0.0.1
MW="$ROOT/example/cldt_middleware"
SDK_BUILD="$ROOT/build_sdk_full"
SDK_SAMPLE=$(find "$SDK_BUILD" -name cldt_sdk_sample -type f 2>/dev/null | head -1)

[[ -x "$MW" ]] || { echo "middleware missing: $MW"; exit 1; }
[[ -n "$SDK_SAMPLE" && -x "$SDK_SAMPLE" ]] || { echo "sdk sample missing under $SDK_BUILD"; exit 1; }
grep -E "^CLDT_COROUTINE_BACKEND:STRING=OFF" "$ROOT/build_mw/CMakeCache.txt" >/dev/null \
  || { echo "expected build_mw with CLDT_COROUTINE_BACKEND=OFF"; exit 1; }

WORK=$(mktemp -d /tmp/cldt_cb_tls_XXXX)
mkdir -p "$WORK/root" "$WORK/data" "$WORK/certs"
openssl req -x509 -newkey rsa:2048 -keyout "$WORK/certs/key.pem" -out "$WORK/certs/cert.pem" \
  -days 1 -nodes -subj "/CN=localhost" >/dev/null 2>&1
cat >"$WORK/tls.conf" <<EOF
bind_ip=$HOST
port=19060
root_dir=$WORK/root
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

"$MW" "$WORK/tls.conf" >"$WORK/tls.log" 2>&1 &
PID=$!
cleanup() { kill "$PID" 2>/dev/null || true; wait "$PID" 2>/dev/null || true; rm -rf "$WORK"; }
trap cleanup EXIT

for i in $(seq 1 80); do curl -sf "http://$HOST:19160/health" >/dev/null && break; sleep 0.1; done
curl -sf "http://$HOST:19160/health" | grep -q ok
echo | openssl s_client -connect "$HOST:19460" -servername localhost -CAfile "$WORK/certs/cert.pem" 2>/dev/null \
  | grep -q "Verify return code: 0"

dd if=/dev/urandom of="$WORK/data/tls.bin" bs=1M count=1 status=none
CLDT_TLS_CA="$WORK/certs/cert.pem" CLDT_TLS_SERVER_NAME=localhost \
  "$SDK_SAMPLE" "$HOST" 19460 tls-token upload "$WORK/data/tls.bin" tls/data.bin
CLDT_TLS_CA="$WORK/certs/cert.pem" CLDT_TLS_SERVER_NAME=localhost \
  "$SDK_SAMPLE" "$HOST" 19460 tls-token download tls/data.bin "$WORK/data/tls.out"
cmp "$WORK/data/tls.bin" "$WORK/data/tls.out"

dd if=/dev/urandom of="$WORK/data/tls2.bin" bs=1M count=2 status=none
CLDT_TLS_CA="$WORK/certs/cert.pem" CLDT_TLS_SERVER_NAME=localhost \
  "$SDK_SAMPLE" "$HOST" 19460 tls-token upload "$WORK/data/tls2.bin" tls/data2.bin
CLDT_TLS_CA="$WORK/certs/cert.pem" CLDT_TLS_SERVER_NAME=localhost \
  "$SDK_SAMPLE" "$HOST" 19460 tls-token download tls/data2.bin "$WORK/data/tls2.out"
cmp "$WORK/data/tls2.bin" "$WORK/data/tls2.out"

echo "PASS: callback-backend TLS upload/download (1MiB+2MiB)"
