#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
STAGE=$(mktemp -d /tmp/cldt-asan-XXXXXX)
trap 'rm -rf "$STAGE"' EXIT
# Separate outputs: sanitizer builds must not replace benchmark executables.
cp "$ROOT/CMakeLists.txt" "$STAGE/"
cp -r "$ROOT/cmake" "$ROOT/src" "$ROOT/include" "$ROOT/transport" "$ROOT/third_party" "$ROOT/scripts" "$STAGE/"
mkdir "$STAGE/example"
cp "$ROOT/example/"*.cc "$ROOT/example/CMakeLists.txt" "$STAGE/example/"
cmake -S "$STAGE" -B "$STAGE/build" -DCMAKE_BUILD_TYPE=Debug \
    -DMUDUO_USE_MEMORY_POOL=OFF -DCLDT_SDK_BUILD_EXAMPLE=ON \
    -DCLDT_MODERN_CPP="${CLDT_TEST_MODERN_CPP:-AUTO}" \
    -DCLDT_COROUTINE_BACKEND="${CLDT_TEST_COROUTINES:-AUTO}" \
    -DCMAKE_CXX_FLAGS='-fsanitize=address,undefined -fno-omit-frame-pointer' \
    -DCMAKE_EXE_LINKER_FLAGS='-fsanitize=address,undefined'
cmake --build "$STAGE/build" --parallel 4
# Recovery deliberately preloads a fault shim; use the normal build for that test.
ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
    ctest --test-dir "$STAGE/build" --output-on-failure -E recovery
