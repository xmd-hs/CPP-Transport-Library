#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${1:-${ROOT}/build_server_sdk}"
OUTPUT="${2:-${ROOT}/build/releases/server-sdk}"
cmake -S "$ROOT" -B "$BUILD" -DCMAKE_BUILD_TYPE=Release
cmake --build "$BUILD" --parallel 8 --target transport
STAGE=$(mktemp -d)
trap 'rm -rf "$STAGE"' EXIT
NAME="cldt-server-sdk-0.2.0-linux-$(uname -m)-static"
cmake --install "$BUILD" --prefix "$STAGE/$NAME"
cmake -S "$STAGE/$NAME/examples/server" -B "$STAGE/consumer" -DCMAKE_PREFIX_PATH="$STAGE/$NAME"
cmake --build "$STAGE/consumer"
mkdir -p "$OUTPUT"
tar -czf "$OUTPUT/$NAME.tar.gz" -C "$STAGE" "$NAME"
(cd "$OUTPUT" && sha256sum "$NAME.tar.gz" > "$NAME.sha256")
printf '%s\n' "$OUTPUT/$NAME.tar.gz"
