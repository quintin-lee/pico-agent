#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

# shellcheck source=tests/common/unit_test_helper.sh
source "$ROOT/tests/common/unit_test_helper.sh"

echo "[1/1] Compiling & running test_sandbox_runtime_units (dynamic bwrap/Landlock isolation)..."
TEST_BIN="/tmp/pico-test-sandbox-runtime"
pico_build_unit_test "$ROOT/tests/unit/test_sandbox_runtime_units.c" "$TEST_BIN"

# Runs real commands under the default sandbox backend and asserts the isolation
# invariants end-to-end (network --unshare-net, /tmp tmpfs privacy, credential
# masking, READ_ONLY/WORKSPACE_WRITE/DANGER boundaries). The suite skips
# backend-specific checks (not fails) when bwrap/Landlock is unavailable, so it
# is green on hosts without them. Under the sanitize CI leg the same binary runs
# with ASan/UBSan/LSan.
"$TEST_BIN"
rm -f "$TEST_BIN"
echo "Sandbox runtime verification PASSED."