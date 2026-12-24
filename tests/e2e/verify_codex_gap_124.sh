#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

# shellcheck source=tests/common/unit_test_helper.sh
source "$ROOT/tests/common/unit_test_helper.sh"

echo "[1/2] Compiling tests/unit/test_codex_gap_124.c..."
TEST_BIN="/tmp/pico-test-codex-gap-124"
pico_build_unit_test "$ROOT/tests/unit/test_codex_gap_124.c" "$TEST_BIN"

echo "[2/2] Running test_codex_gap_124..."
"$TEST_BIN"
rm -f "$TEST_BIN"
echo "Codex gap 1+2+4 verification PASSED."
