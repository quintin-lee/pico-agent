#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

# shellcheck source=tests/common/unit_test_helper.sh
source "$ROOT/tests/common/unit_test_helper.sh"

echo "[1/3] Checking CLI help outputs..."
./build/pico-agent exec --help | grep -q "pico-agent exec"
./build/pico-agent cli --help | grep -q "pico-agent cli"
./build/pico-agent --help | grep -q "exec"

echo "[2/3] Compiling tests/unit/test_coding_core.c..."
TEST_BIN="/tmp/pico-test-coding-core"
pico_build_unit_test "$ROOT/tests/unit/test_coding_core.c" "$TEST_BIN"

echo "[3/3] Running test_coding_core..."
"$TEST_BIN"
rm -f "$TEST_BIN"
"$ROOT/tests/e2e/verify_subagent.sh"
echo "Commit 1 verification PASSED."
