#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"

# 1) Client SDK alone (no muduo / middleware / memory pool).
cmake -S "${ROOT}/transport/sdk" -B "${ROOT}/build_sdk_only" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCLDT_SDK_ENABLE_TLS=OFF \
  -DCLDT_SDK_BUILD_TASK_ADMIN=ON
cmake --build "${ROOT}/build_sdk_only" --parallel

# 2) Full tree with middleware + codec regression.
cmake -S "${ROOT}" -B "${ROOT}/build_mw" -DCMAKE_BUILD_TYPE=Release
cmake --build "${ROOT}/build_mw" --parallel --target cldt_middleware test_codec cloud_disk_server
"${ROOT}/example/test_codec"

echo "independence check ok"
