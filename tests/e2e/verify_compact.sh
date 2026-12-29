#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

# shellcheck source=tests/common/unit_test_helper.sh
source "$ROOT/tests/common/unit_test_helper.sh"

echo "[1/4] Compiling tests/unit/test_compact.c..."
TEST_BIN="/tmp/pico-test-compact"
pico_build_unit_test "$ROOT/tests/unit/test_compact.c" "$TEST_BIN"

echo "[2/4] Running test_compact..."
"$TEST_BIN"
rm -f "$TEST_BIN"

echo "[3/4] Running test_compact_pure_units (token/window/slicing pure functions)..."
PURE_BIN="/tmp/pico-test-compact-pure"
pico_build_unit_test "$ROOT/tests/unit/test_compact_pure_units.c" "$PURE_BIN"
"$PURE_BIN"
rm -f "$PURE_BIN"

echo "[4/5] Running test_compact_split_units (split-point decision)..."
SPLIT_BIN="/tmp/pico-test-compact-split"
pico_build_unit_test "$ROOT/tests/unit/test_compact_split_units.c" "$SPLIT_BIN"
"$SPLIT_BIN"
rm -f "$SPLIT_BIN"

echo "[5/5] Running test_compact_transcript_units (transcript builders)..."
TR_BIN="/tmp/pico-test-compact-transcript"
pico_build_unit_test "$ROOT/tests/unit/test_compact_transcript_units.c" "$TR_BIN"
"$TR_BIN"
rm -f "$TR_BIN"
echo "Compact verification PASSED."
