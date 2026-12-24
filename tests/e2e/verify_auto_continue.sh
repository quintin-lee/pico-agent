#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

# shellcheck source=tests/common/unit_test_helper.sh
source "$ROOT/tests/common/unit_test_helper.sh"

echo "[1/3] Compiling & running tests/unit/test_auto_continue_config.c..."
CFG_BIN="/tmp/pico-test-auto-continue-config"
pico_build_unit_test "$ROOT/tests/unit/test_auto_continue_config.c" "$CFG_BIN"
"$CFG_BIN"
rm -f "$CFG_BIN"

echo "[2/3] Compiling & running tests/unit/test_auto_continue_runtime.c..."
RT_BIN="/tmp/pico-test-auto-continue-runtime"
pico_build_unit_test "$ROOT/tests/unit/test_auto_continue_runtime.c" "$RT_BIN"
"$RT_BIN"
rm -f "$RT_BIN"

echo "[3/3] CLI config set/get/show --json round-trip..."
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT
export PICO_AGENT_HOME="$TMP_DIR/home"
mkdir -p "$PICO_AGENT_HOME" "$TMP_DIR/ws"

test "$("$ROOT/build/pico-agent" config get max_segments -C "$TMP_DIR/ws")" = "10"
test "$("$ROOT/build/pico-agent" config get auto_continue -C "$TMP_DIR/ws")" = "false"

"$ROOT/build/pico-agent" config set auto_continue true -C "$TMP_DIR/ws" >/dev/null
"$ROOT/build/pico-agent" config set max_segments 7 -C "$TMP_DIR/ws" >/dev/null
"$ROOT/build/pico-agent" config set task_timeout_sec 300 -C "$TMP_DIR/ws" >/dev/null
"$ROOT/build/pico-agent" config set task_token_budget 32768 -C "$TMP_DIR/ws" >/dev/null
"$ROOT/build/pico-agent" config set task_cost_budget_usd 1.25 -C "$TMP_DIR/ws" >/dev/null

test "$("$ROOT/build/pico-agent" config get auto_continue -C "$TMP_DIR/ws")" = "true"
test "$("$ROOT/build/pico-agent" config get max_segments -C "$TMP_DIR/ws")" = "7"
test "$("$ROOT/build/pico-agent" config get task_timeout_sec -C "$TMP_DIR/ws")" = "300"
test "$("$ROOT/build/pico-agent" config get task_token_budget -C "$TMP_DIR/ws")" = "32768"
test "$("$ROOT/build/pico-agent" config get task_cost_budget_usd -C "$TMP_DIR/ws")" = "1.25"

SHOW_JSON="$("$ROOT/build/pico-agent" config show --json -C "$TMP_DIR/ws")"
python3 - "$SHOW_JSON" "$PICO_AGENT_HOME/config.json" <<'PY'
import json, sys
show = json.loads(sys.argv[1])
assert show["auto_continue"] is True
assert type(show["max_segments"]) is int and show["max_segments"] == 7
assert type(show["task_timeout_sec"]) is int and show["task_timeout_sec"] == 300
assert type(show["task_token_budget"]) is int and show["task_token_budget"] == 32768
assert isinstance(show["task_cost_budget_usd"], (int, float)) and abs(show["task_cost_budget_usd"] - 1.25) < 1e-9

raw = json.load(open(sys.argv[2], "r", encoding="utf-8"))
assert raw["auto_continue"] is True
assert type(raw["max_segments"]) is int and raw["max_segments"] == 7
assert type(raw["task_timeout_sec"]) is int and raw["task_timeout_sec"] == 300
assert type(raw["task_token_budget"]) is int and raw["task_token_budget"] == 32768
assert isinstance(raw["task_cost_budget_usd"], (int, float)) and abs(raw["task_cost_budget_usd"] - 1.25) < 1e-9
PY

BEFORE="$(cat "$PICO_AGENT_HOME/config.json")"
if "$ROOT/build/pico-agent" config set max_segments 101 -C "$TMP_DIR/ws" >/dev/null 2>&1; then
  echo "ERROR: expected invalid max_segments=101 to fail" >&2
  exit 1
fi
if "$ROOT/build/pico-agent" config set auto_continue yes -C "$TMP_DIR/ws" >/dev/null 2>&1; then
  echo "ERROR: expected invalid auto_continue=yes to fail" >&2
  exit 1
fi
AFTER="$(cat "$PICO_AGENT_HOME/config.json")"
test "$BEFORE" = "$AFTER"

echo "[4/4] Running CLI + TUI PTY E2E tests..."
python3 "$ROOT/tests/e2e/verify_auto_continue_e2e.py" "$ROOT/build/pico-agent"

echo "PASS verify_auto_continue"
