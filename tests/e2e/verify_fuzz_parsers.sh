#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

# shellcheck source=tests/common/unit_test_helper.sh
source "$ROOT/tests/common/unit_test_helper.sh"

echo "[1/1] Compiling & running test_fuzz_parsers_units (seed-deterministic parser fuzz)..."
TEST_BIN="/tmp/pico-test-fuzz-parsers"
pico_build_unit_test "$ROOT/tests/unit/test_fuzz_parsers_units.c" "$TEST_BIN"

# Full-depth run. FUZZ_ITERS can be lowered locally for a quick smoke; the
# default (20000/target) is what CI gates on. Under the sanitize CI leg this
# same binary is built with ASan/UBSan, so any latent OOB/UB in the cron, JSON,
# unified-diff or UTF-8 prefix parsers becomes a hard failure here.
"$TEST_BIN"
rm -f "$TEST_BIN"
echo "Fuzz parser verification PASSED."