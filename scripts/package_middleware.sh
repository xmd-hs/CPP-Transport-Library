#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${1:-${ROOT}/build_mw}"
OUTPUT="${2:-${ROOT}/build/releases/middleware}"
cmake -S "$ROOT" -B "$BUILD" -DCMAKE_BUILD_TYPE=Release
cmake --build "$BUILD" --parallel 8 --target cldt_middleware
mkdir -p "$OUTPUT"
STAGE=$(mktemp -d)
trap 'rm -rf "$STAGE"' EXIT
NAME="cldt-middleware-0.2.0-linux-$(uname -m)"
mkdir -p "$STAGE/$NAME/bin" "$STAGE/$NAME/etc" "$STAGE/$NAME/share"
cp "$ROOT/example/cldt_middleware" "$STAGE/$NAME/bin/"
cp "$ROOT/deploy/middleware.conf" "$STAGE/$NAME/etc/"
cp "$ROOT/deploy/cldt-middleware.service" "$ROOT/deploy/stunnel-server.conf" "$ROOT/transport/middleware/README.md" "$STAGE/$NAME/share/"
cp "$ROOT/transport/middleware/TASKS.md" "$STAGE/$NAME/share/"
cp "$ROOT/transport/middleware/STORAGE.md" "$ROOT/transport/middleware/CLUSTER.md" "$STAGE/$NAME/share/"
ldd "$ROOT/example/cldt_middleware" > "$STAGE/$NAME/share/runtime-dependencies.txt"
tar -czf "$OUTPUT/$NAME.tar.gz" -C "$STAGE" "$NAME"
(cd "$OUTPUT" && sha256sum "$NAME.tar.gz" > "$NAME.sha256")
printf '%s\n' "$OUTPUT/$NAME.tar.gz"
