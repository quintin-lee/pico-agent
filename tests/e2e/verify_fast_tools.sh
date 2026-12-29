#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

# shellcheck source=tests/common/unit_test_helper.sh
source "$ROOT/tests/common/unit_test_helper.sh"

echo "[1/3] Compiling tests/unit/test_fast_tools.c..."
TEST_BIN="/tmp/pico-test-fast-tools"
pico_build_unit_test "$ROOT/tests/unit/test_fast_tools.c" "$TEST_BIN"

echo "[2/3] Running test_fast_tools..."
"$TEST_BIN"
rm -f "$TEST_BIN"

echo "[3/5] Running test_worktree_pure_units (name validation / managed dir)..."
WT_BIN="/tmp/pico-test-worktree-pure"
pico_build_unit_test "$ROOT/tests/unit/test_worktree_pure_units.c" "$WT_BIN"
"$WT_BIN"
rm -f "$WT_BIN"

echo "[4/5] Running test_worktree_helpers_units (FNV hash / newline trim)..."
WTH_BIN="/tmp/pico-test-worktree-helpers"
pico_build_unit_test "$ROOT/tests/unit/test_worktree_helpers_units.c" "$WTH_BIN"
"$WTH_BIN"
rm -f "$WTH_BIN"

echo "[5/6] Running test_search_fallback_units (rg output parsers)..."
SF_BIN="/tmp/pico-test-search-fallback"
pico_build_unit_test "$ROOT/tests/unit/test_search_fallback_units.c" "$SF_BIN"
"$SF_BIN"
rm -f "$SF_BIN"

echo "[6/6] Running test_output_sanitizer_units (tool output budget/folding)..."
OS_BIN="/tmp/pico-test-output-sanitizer"
pico_build_unit_test "$ROOT/tests/unit/test_output_sanitizer_units.c" "$OS_BIN"
"$OS_BIN"
rm -f "$OS_BIN"
echo "verify_fast_tools PASSED."
