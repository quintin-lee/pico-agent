#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

# shellcheck source=tests/common/unit_test_helper.sh
source "$ROOT/tests/common/unit_test_helper.sh"

echo "[1/4] Compiling tests/unit/test_codex_model_wire.c..."
TEST_BIN="/tmp/pico-test-codex-model-wire"
pico_build_unit_test "$ROOT/tests/unit/test_codex_model_wire.c" "$TEST_BIN"

echo "[2/4] Running test_codex_model_wire..."
"$TEST_BIN"
rm -f "$TEST_BIN"

echo "[3/4] Running test_provider_pure_units (driver resolution / URL build)..."
PROV_BIN="/tmp/pico-test-provider-pure"
pico_build_unit_test "$ROOT/tests/unit/test_provider_pure_units.c" "$PROV_BIN"
"$PROV_BIN"
rm -f "$PROV_BIN"

echo "[4/4] E2E CLI & app-server checks for model wire options..."
TMPDIR_E2E="$(mktemp -d /tmp/pico-wire-e2e-XXXXXX)"
trap 'rm -rf "$TMPDIR_E2E"' EXIT
mkdir -p "$TMPDIR_E2E/home" "$TMPDIR_E2E/ws"
cat > "$TMPDIR_E2E/home/config.toml" <<'EOF'
service_tier = "fast"
model_reasoning_effort = "xhigh"
model_reasoning_summary = "detailed"
EOF

CFG_JSON=$(PICO_AGENT_HOME="$TMPDIR_E2E/home" "$ROOT/build/pico-agent" config show -C "$TMPDIR_E2E/ws" --json)
CFG_JSON="$CFG_JSON" python3 - <<'PY'
import json, os
d = json.loads(os.environ["CFG_JSON"])
assert d["service_tier"] == "fast", d
assert d["reasoning_effort"] == "xhigh", d
assert d["model_reasoning_summary"] == "detailed", d
PY

PICO_AGENT_HOME="$TMPDIR_E2E/home" TMPDIR_E2E="$TMPDIR_E2E" ROOT="$ROOT" python3 - <<'PY'
import json, os, subprocess

root = os.environ["ROOT"]
ws = os.path.join(os.environ["TMPDIR_E2E"], "ws")

proc = subprocess.Popen(
    [os.path.join(root, "build/pico-agent"), "app-server", "--cwd", ws],
    stdin=subprocess.PIPE,
    stdout=subprocess.PIPE,
    stderr=subprocess.PIPE,
    text=True,
)

def rpc(rid, method, params=None):
    payload = {"jsonrpc": "2.0", "id": rid, "method": method, "params": params or {}}
    proc.stdin.write(json.dumps(payload) + "\n")
    proc.stdin.flush()
    while True:
        line = proc.stdout.readline()
        assert line, f"EOF waiting for {method}"
        msg = json.loads(line)
        if msg.get("id") == rid:
            return msg

r_req = rpc(1, "configRequirements/read")
assert r_req["result"]["supportsIndependentSpeedModes"] is True, r_req

r_init = rpc(2, "initialize")
assert r_init["result"]["service_tier"] == "fast", r_init
assert r_init["result"]["reasoning_effort"] == "xhigh", r_init
assert r_init["result"]["model_reasoning_summary"] == "detailed", r_init

r_upd = rpc(3, "config/update", {
    "service_tier": "flex",
    "reasoning_effort": "minimal",
    "model_reasoning_summary": "concise",
})
assert "result" in r_upd, r_upd

r_read = rpc(4, "config/read")
assert r_read["result"]["service_tier"] == "flex", r_read
assert r_read["result"]["reasoning_effort"] == "minimal", r_read
assert r_read["result"]["model_reasoning_summary"] == "concise", r_read
assert r_read["result"]["origins"]["service_tier"]["name"]["type"] == "user", r_read["result"]["origins"]

rpc(5, "shutdown")
proc.wait(timeout=5)
print("app-server model wire E2E PASSED.")
PY

echo "Codex model wire verification PASSED."
