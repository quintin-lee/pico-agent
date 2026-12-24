#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

# shellcheck source=tests/common/unit_test_helper.sh
source "$ROOT/tests/common/unit_test_helper.sh"

echo "[1/2] Compiling tests/unit/test_compact.c..."
TEST_BIN="/tmp/pico-test-compact"
pico_build_unit_test "$ROOT/tests/unit/test_compact.c" "$TEST_BIN"

echo "[2/2] Running test_compact..."
"$TEST_BIN"
rm -f "$TEST_BIN"
echo "Compact verification PASSED."
