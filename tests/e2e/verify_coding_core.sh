#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

cache_val() {
  local key="$1"
  local cache="$ROOT/build/CMakeCache.txt"
  if [ -f "$cache" ]; then
    grep -E "^${key}:[^=]*=" "$cache" | head -n1 | cut -d= -f2-
  fi
}

CSILK_ROOT="${CSILK_ROOT:-$(cache_val CSILK_ROOT)}"
CSILK_ROOT="${CSILK_ROOT:-$ROOT/../csilk}"
CSILK_BUILD_DIR="${CSILK_BUILD_DIR:-$(cache_val CSILK_BUILD_DIR)}"
CSILK_BUILD_DIR="${CSILK_BUILD_DIR:-$CSILK_ROOT/build}"
CSILK_AI_ROOT="${CSILK_AI_ROOT:-$(cache_val CSILK_AI_ROOT)}"
CSILK_AI_ROOT="${CSILK_AI_ROOT:-$ROOT/../csilk-ai}"
CSILK_AI_BUILD_DIR="${CSILK_AI_BUILD_DIR:-$(cache_val CSILK_AI_BUILD_DIR)}"
CSILK_AI_BUILD_DIR="${CSILK_AI_BUILD_DIR:-$CSILK_AI_ROOT/build-ai}"
CMODEL_ROOT="${CMODEL_ROOT:-$(cache_val CMODEL_ROOT)}"
CMODEL_ROOT="${CMODEL_ROOT:-$ROOT/../cmod}"
CMODEL_BUILD_DIR="${CMODEL_BUILD_DIR:-$(cache_val CMODEL_BUILD_DIR)}"
CMODEL_BUILD_DIR="${CMODEL_BUILD_DIR:-$CMODEL_ROOT/build/lib}"

PICO_SANITIZE_FLAGS="${PICO_SANITIZE_FLAGS:-$(cache_val PICO_SANITIZE_FLAGS)}"
SAN_FLAGS=""
if [[ -n "$PICO_SANITIZE_FLAGS" ]]; then
  SAN_FLAGS="-fsanitize=$PICO_SANITIZE_FLAGS -fno-omit-frame-pointer -g"
fi

C_STD_FLAG="-std=c23"
if ! gcc -std=c23 -x c -fsyntax-only /dev/null >/dev/null 2>&1; then
  C_STD_FLAG="-std=c2x"
fi

EXTRA_DB_LIBS=()
if nm -u "$CSILK_BUILD_DIR/libcsilk-db.a" 2>/dev/null | grep -q 'PQconnectdb'; then
  EXTRA_DB_LIBS+=(-lpq)
fi

echo "[1/3] Checking CLI help outputs..."
./build/pico-agent exec --help | grep -q "pico-agent exec"
./build/pico-agent cli --help | grep -q "pico-agent cli"
./build/pico-agent --help | grep -q "exec"

echo "[2/3] Compiling tests/unit/test_coding_core.c..."
TEST_BIN="/tmp/pico-test-coding-core"
gcc $C_STD_FLAG -Wall -Wextra -D_GNU_SOURCE \
  ${SAN_FLAGS} \
  -I"$ROOT/src" \
  -I"$CSILK_ROOT/include" \
  -I"$CSILK_BUILD_DIR/include" \
  -I"$CSILK_AI_ROOT/packages/ai/include" \
  -I"$CMODEL_ROOT/include" \
  "$ROOT/tests/unit/test_coding_core.c" \
  $(find "$ROOT/build/CMakeFiles/pico-agent.dir/src" -name '*.o' ! -name 'main.c.o') \
  -L"$CSILK_BUILD_DIR" \
  -L"$CSILK_AI_BUILD_DIR" \
  -L"$CMODEL_BUILD_DIR" \
  -Wl,-rpath,"$CSILK_BUILD_DIR" \
  -Wl,-rpath,"$CSILK_AI_BUILD_DIR" \
  -Wl,-rpath,"$CMODEL_BUILD_DIR" \
  -Wl,--start-group \
  "$CSILK_BUILD_DIR/libcsilk-base.a" \
  "$CSILK_BUILD_DIR/libcsilk-db.a" \
  "$CSILK_BUILD_DIR/libcsilk-http.a" \
  "$CSILK_BUILD_DIR/libcsilk-app.a" \
  "$CSILK_BUILD_DIR/libcsilk-middleware.a" \
  "$CSILK_BUILD_DIR/libcsilk-runtime.a" \
  "$CSILK_BUILD_DIR/libyyjson.a" \
  "$CSILK_AI_BUILD_DIR/libcsilk_ai.a" \
  "$CMODEL_BUILD_DIR/libcmodel.a" \
  -lssl -lcrypto -lcurl -luv -lnghttp2 -lllhttp -lyaml -lsqlite3 "${EXTRA_DB_LIBS[@]}" -lpthread -ldl -lm \
  -Wl,--end-group \
  -Wl,--allow-shlib-undefined -Wl,-E \
  -o "$TEST_BIN"

echo "[3/3] Running test_coding_core..."
"$TEST_BIN"
rm -f "$TEST_BIN"
"$ROOT/tests/e2e/verify_subagent.sh"
echo "Commit 1 verification PASSED."
