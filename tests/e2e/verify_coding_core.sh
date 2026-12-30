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

echo "[3/4] Running test_coding_core..."
"$TEST_BIN"
rm -f "$TEST_BIN"

echo "[3b/7] Running test_exec_policy_bypass (env -S / shell -o / arithmetic subst)..."
EP_BIN="/tmp/pico-test-exec-policy-bypass"
pico_build_unit_test "$ROOT/tests/unit/test_exec_policy_bypass.c" "$EP_BIN"
"$EP_BIN"
rm -f "$EP_BIN"

echo "[4/5] Running test_tool_args_repair_units (LLM args JSON recovery)..."
AR_BIN="/tmp/pico-test-args-repair"
pico_build_unit_test "$ROOT/tests/unit/test_tool_args_repair_units.c" "$AR_BIN"
"$AR_BIN"
rm -f "$AR_BIN"

echo "[5/6] Running test_ai_rules_units (domain rules + SSRF URL guard)..."
RULES_BIN="/tmp/pico-test-ai-rules"
pico_build_unit_test "$ROOT/tests/unit/test_ai_rules_units.c" "$RULES_BIN"
"$RULES_BIN"
rm -f "$RULES_BIN"

echo "[6/7] Running test_memories_units (text normalization + ws-key canonicalization)..."
MEM_BIN="/tmp/pico-test-memories"
pico_build_unit_test "$ROOT/tests/unit/test_memories_units.c" "$MEM_BIN"
"$MEM_BIN"
rm -f "$MEM_BIN"

echo "[7/7] Running test_local_mcp_store_units (name validation + CRUD)..."
LMCP_BIN="/tmp/pico-test-local-mcp-store"
pico_build_unit_test "$ROOT/tests/unit/test_local_mcp_store_units.c" "$LMCP_BIN"
"$LMCP_BIN"
rm -f "$LMCP_BIN"
"$ROOT/tests/e2e/verify_subagent.sh"
echo "Commit 1 verification PASSED."
