#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

echo "[1/3] Checking CLI help outputs..."
./build/pico-agent exec --help | grep -q "pico-agent exec"
./build/pico-agent cli --help | grep -q "pico-agent cli"
./build/pico-agent --help | grep -q "exec"

echo "[2/3] Compiling tests/test_coding_core.c..."
TEST_BIN="/tmp/pico-test-coding-core"
gcc -std=c23 -Wall -Wextra -D_GNU_SOURCE \
  -I"$ROOT/src" \
  -I"$ROOT/../csilk/include" \
  -I"$ROOT/../csilk-ai/packages/ai/include" \
  -I"$ROOT/../cmod/include" \
  "$ROOT/tests/test_coding_core.c" \
  $(find "$ROOT/build/CMakeFiles/pico-agent.dir/src" -name '*.o' ! -name 'main.c.o') \
  -L"$ROOT/../csilk/build" \
  -L"$ROOT/../csilk-ai/build-ai" \
  -L"$ROOT/../cmod/build/lib" \
  -Wl,-rpath,"$ROOT/../csilk/build" \
  -Wl,-rpath,"$ROOT/../csilk-ai/build-ai" \
  -Wl,-rpath,"$ROOT/../cmod/build/lib" \
  -Wl,--start-group \
  "$ROOT/../csilk/build/libcsilk-base.a" \
  "$ROOT/../csilk/build/libcsilk-db.a" \
  "$ROOT/../csilk/build/libcsilk-http.a" \
  "$ROOT/../csilk/build/libcsilk-app.a" \
  "$ROOT/../csilk/build/libcsilk-middleware.a" \
  "$ROOT/../csilk/build/libcsilk-runtime.a" \
  "$ROOT/../csilk/build/libyyjson.a" \
  "$ROOT/../csilk-ai/build-ai/libcsilk_ai.a" \
  "$ROOT/../cmod/build/lib/libcmodel.a" \
  -lssl -lcrypto -lcurl -luv -lnghttp2 -lllhttp -lyaml -lsqlite3 -lpthread -ldl -lm \
  -Wl,--end-group \
  -Wl,--allow-shlib-undefined -Wl,-E \
  -o "$TEST_BIN"

echo "[3/3] Running test_coding_core..."
"$TEST_BIN"
rm -f "$TEST_BIN"
echo "Commit 1 verification PASSED."
