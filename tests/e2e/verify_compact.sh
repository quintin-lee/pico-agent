#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

# shellcheck source=tests/common/unit_test_helper.sh
source "$ROOT/tests/common/unit_test_helper.sh"

echo "[1/3] Compiling tests/unit/test_compact.c..."
TEST_BIN="/tmp/pico-test-compact"
pico_build_unit_test "$ROOT/tests/unit/test_compact.c" "$TEST_BIN"

echo "[2/3] Running test_compact..."
"$TEST_BIN"
rm -f "$TEST_BIN"

echo "[3/3] Running test_compact_pure_units (token/window/slicing pure functions)..."
PURE_BIN="/tmp/pico-test-compact-pure"
pico_build_unit_test "$ROOT/tests/unit/test_compact_pure_units.c" "$PURE_BIN"
"$PURE_BIN"
rm -f "$PURE_BIN"
echo "Compact verification PASSED."
