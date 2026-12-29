#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

# shellcheck source=tests/common/unit_test_helper.sh
source "$ROOT/tests/common/unit_test_helper.sh"

echo "[1/3] Compiling tests/unit/test_lsp.c..."
TEST_BIN="/tmp/pico-test-lsp"
pico_build_unit_test "$ROOT/tests/unit/test_lsp.c" "$TEST_BIN"

echo "[2/3] Running test_lsp..."
"$TEST_BIN"
rm -f "$TEST_BIN"

echo "[3/3] Running test_lsp_transport_units (frame parsing / URI codec)..."
TRANS_BIN="/tmp/pico-test-lsp-transport"
pico_build_unit_test "$ROOT/tests/unit/test_lsp_transport_units.c" "$TRANS_BIN"
"$TRANS_BIN"
rm -f "$TRANS_BIN"
echo "verify_lsp PASSED."
