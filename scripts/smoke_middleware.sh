#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORKDIR=$(mktemp -d "${TMPDIR:-/tmp}/cldt_mw_smoke.XXXXXX")
mkdir -p "${WORKDIR}/root"
cat > "${WORKDIR}/mw.conf" <<EOF
bind_ip=127.0.0.1
port=19000
root_dir=${WORKDIR}/root
io_threads=1
auth_token=
require_auth=0
idle_timeout_sec=60
max_connections=32
max_upload_bytes=0
status_bind_ip=127.0.0.1
status_port=19100
log_transfers=1
EOF

"${ROOT}/example/cldt_middleware" "${WORKDIR}/mw.conf" >"${WORKDIR}/mw.log" 2>&1 &
PID=$!
cleanup() { kill "${PID}" 2>/dev/null || true; wait "${PID}" 2>/dev/null || true; rm -rf "$WORKDIR"; }
trap cleanup EXIT
for i in 1 2 3 4 5 6 7 8 9 10; do
  if curl -sf "http://127.0.0.1:19100/health" >/dev/null; then
    break
  fi
  sleep 0.2
done
echo "health: $(curl -sf http://127.0.0.1:19100/health | tr -d '\r')"
echo "status: $(curl -sf http://127.0.0.1:19100/status | tr -d '\r')"
curl -sf http://127.0.0.1:19100/metrics | head -n 5
echo "smoke ok"
