#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
export PATH="${ROOT}/example:${PATH}"

echo "== build =="
cmake -S "${ROOT}" -B "${ROOT}/build_mw" -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build "${ROOT}/build_mw" --parallel --target cldt_middleware test_codec cloud_disk_server

echo "== test_codec =="
"${ROOT}/example/test_codec"

echo "== smoke middleware (plain) =="
bash "${ROOT}/scripts/smoke_middleware.sh"

echo "== SDK-only build =="
cmake -S "${ROOT}/transport/sdk" -B "${ROOT}/build_sdk_only" \
  -DCMAKE_BUILD_TYPE=Release -DCLDT_SDK_ENABLE_TLS=OFF -DCLDT_SDK_BUILD_TASK_ADMIN=ON >/dev/null
cmake --build "${ROOT}/build_sdk_only" --parallel

WORKDIR="${TMPDIR:-/tmp}/cldt_validate_$$"
mkdir -p "${WORKDIR}/root" "${WORKDIR}/certs"
cleanup() {
  [[ -n "${MW_PID:-}" ]] && kill "${MW_PID}" 2>/dev/null || true
  wait "${MW_PID}" 2>/dev/null || true
}
trap cleanup EXIT

echo "== TLS cert + middleware TLS =="
openssl req -x509 -newkey rsa:2048 -keyout "${WORKDIR}/certs/key.pem" -out "${WORKDIR}/certs/cert.pem" \
  -days 1 -nodes -subj "/CN=localhost" >/dev/null 2>&1
cat > "${WORKDIR}/mw.conf" <<EOF
bind_ip=127.0.0.1
port=19010
root_dir=${WORKDIR}/root
io_threads=1
auth_token=
require_auth=0
idle_timeout_sec=60
max_connections=32
max_upload_bytes=0
status_bind_ip=127.0.0.1
status_port=19110
log_transfers=1
status_max_connections=16
status_timeout_sec=5
task_api_token=test-task-token
task_capacity=128
task_retention_sec=600
tls_enable=1
tls_bind_ip=127.0.0.1
tls_port=19443
tls_cert_file=${WORKDIR}/certs/cert.pem
tls_key_file=${WORKDIR}/certs/key.pem
EOF

"${ROOT}/example/cldt_middleware" "${WORKDIR}/mw.conf" >"${WORKDIR}/mw.log" 2>&1 &
MW_PID=$!
for i in $(seq 1 30); do
  if curl -sf "http://127.0.0.1:19110/health" >/dev/null; then break; fi
  sleep 0.2
done
echo "health: $(curl -sf http://127.0.0.1:19110/health | tr -d '\r')"
curl -sf "http://127.0.0.1:19110/owner?path=docs/a.bin" | head -c 400; echo
# TLS port accept: openssl s_client handshake
echo | openssl s_client -connect 127.0.0.1:19443 -servername localhost -CAfile "${WORKDIR}/certs/cert.pem" 2>/dev/null \
  | grep -E "Verify return code|Protocol|Cipher" | head -n 5

echo "== Redis cluster (optional) =="
if command -v redis-cli >/dev/null 2>&1 && redis-cli ping 2>/dev/null | grep -q PONG; then
  cat > "${WORKDIR}/node-a.conf" <<EOF
bind_ip=127.0.0.1
port=19021
root_dir=${WORKDIR}/root-a
io_threads=1
status_bind_ip=127.0.0.1
status_port=19121
task_api_token=test-task-token
task_capacity=128
task_retention_sec=600
redis_host=127.0.0.1
redis_port=6379
node_id=node-a
advertise_data_ip=127.0.0.1
advertise_status_ip=127.0.0.1
cluster_lease_sec=10
tls_enable=0
tls_port=19444
tls_cert_file=${WORKDIR}/certs/cert.pem
tls_key_file=${WORKDIR}/certs/key.pem
EOF
  mkdir -p "${WORKDIR}/root-a"
  kill "${MW_PID}" 2>/dev/null || true
  wait "${MW_PID}" 2>/dev/null || true
  "${ROOT}/example/cldt_middleware" "${WORKDIR}/node-a.conf" >"${WORKDIR}/node-a.log" 2>&1 &
  MW_PID=$!
  for i in $(seq 1 30); do
    if curl -sf "http://127.0.0.1:19121/health" >/dev/null; then break; fi
    sleep 0.2
  done
  curl -sf "http://127.0.0.1:19121/owner?path=docs/a.bin"; echo
  curl -sf "http://127.0.0.1:19121/status" | head -c 500; echo
  redis-cli keys 'cldt:node:*' || true
else
  echo "redis not available; skip cluster live test"
fi

echo "ALL CHECKS PASSED"
