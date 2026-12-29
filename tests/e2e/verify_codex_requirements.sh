#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

# shellcheck source=tests/common/unit_test_helper.sh
source "$ROOT/tests/common/unit_test_helper.sh"

echo "[1/6] Compiling tests/unit/test_codex_requirements.c..."
TEST_BIN="/tmp/pico-test-codex-requirements"
pico_build_unit_test "$ROOT/tests/unit/test_codex_requirements.c" "$TEST_BIN"

echo "[2/6] Running test_codex_requirements..."
"$TEST_BIN"
rm -f "$TEST_BIN"

echo "[3/6] Unit tests for the .rules parser..."
RULES_BIN="/tmp/pico-test-exec-rules-parse"
pico_build_unit_test "$ROOT/tests/unit/test_exec_rules_parse_units.c" "$RULES_BIN"
"$RULES_BIN"
rm -f "$RULES_BIN"

echo "[4/6] Unit tests for the requirements policy layer..."
REQ_BIN="/tmp/pico-test-config-requirements"
pico_build_unit_test "$ROOT/tests/unit/test_config_requirements_units.c" "$REQ_BIN"
"$REQ_BIN"
rm -f "$REQ_BIN"

echo "[5/6] E2E CLI checks for requirements.toml..."
TMPDIR_E2E="$(mktemp -d /tmp/pico-req-e2e-XXXXXX)"
trap 'rm -rf "$TMPDIR_E2E"' EXIT
mkdir -p "$TMPDIR_E2E/home" "$TMPDIR_E2E/ws/.pico-agent"
cat > "$TMPDIR_E2E/ws/.pico-agent/config.json" <<'EOF'
{
  "max_turns": 30,
  "model": "gpt-4o-mini"
}
EOF
cat > "$TMPDIR_E2E/requirements.toml" <<'EOF'
allowed_approval_policies = ["untrusted", "on-request"]
allowed_sandbox_modes = ["read-only", "workspace-write"]
allowed_web_search_modes = ["disabled", "cached"]
allow_sandbox_network = false
enforce_residency = "eu"

[rules]
prefix_rules = """
prefix_rule(pattern=["rm", "-rf"], decision="forbid", justification="Admin policy")
"""
EOF

set +e
ERR_OUT=$(PICO_AGENT_HOME="$TMPDIR_E2E/home" PICO_AGENT_REQUIREMENTS_FILE="$TMPDIR_E2E/requirements.toml" \
  "$ROOT/build/pico-agent" exec --dangerously-bypass-approvals-and-sandbox -C "$TMPDIR_E2E/ws" "hello" 2>&1)
EC=$?
set -e
test "$EC" -ne 0
echo "$ERR_OUT" | grep -q "disallowed by requirements"

CFG_JSON=$(PICO_AGENT_HOME="$TMPDIR_E2E/home" PICO_AGENT_REQUIREMENTS_FILE="$TMPDIR_E2E/requirements.toml" \
  "$ROOT/build/pico-agent" config show -C "$TMPDIR_E2E/ws" --json)
TMPDIR_E2E="$TMPDIR_E2E" CFG_JSON="$CFG_JSON" python3 - <<'PY'
import json, os
d = json.loads(os.environ["CFG_JSON"])
assert d["requirements_enforced"] is True, d
assert d["requirements_path"] == os.path.join(os.environ["TMPDIR_E2E"], "requirements.toml"), d
assert len(d["layers"]) >= 2, d
PY

DOC_JSON=$(PICO_AGENT_HOME="$TMPDIR_E2E/home" PICO_AGENT_REQUIREMENTS_FILE="$TMPDIR_E2E/requirements.toml" \
  "$ROOT/build/pico-agent" doctor -C "$TMPDIR_E2E/ws" --json)
TMPDIR_E2E="$TMPDIR_E2E" DOC_JSON="$DOC_JSON" python3 - <<'PY'
import json, os
d = json.loads(os.environ["DOC_JSON"])
assert d["requirements_loaded"] is True, d
assert d["requirements_path"] == os.path.join(os.environ["TMPDIR_E2E"], "requirements.toml"), d
PY

echo "[6/6] E2E app-server checks for requirements, origins, and layers..."
PICO_AGENT_HOME="$TMPDIR_E2E/home" PICO_AGENT_REQUIREMENTS_FILE="$TMPDIR_E2E/requirements.toml" \
TMPDIR_E2E="$TMPDIR_E2E" ROOT="$ROOT" python3 - <<'PY'
import json, os, subprocess

root = os.environ["ROOT"]
tmp = os.environ["TMPDIR_E2E"]
ws = os.path.join(tmp, "ws")
req_file = os.path.join(tmp, "requirements.toml")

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
reqs = r_req["result"]["requirements"]
assert reqs is not None, r_req
assert reqs["sourcePath"] == req_file, reqs
assert reqs["enforceResidency"] == "eu", reqs
assert reqs["allowSandboxNetwork"] is False, reqs
assert "danger-full-access" not in reqs["allowedSandboxModes"], reqs

r_read = rpc(2, "config/read", {"includeLayers": True})
res = r_read["result"]
assert res["origins"]["max_turns"]["name"]["type"] == "workspace", res["origins"]
assert res["origins"]["model"]["name"]["type"] == "workspace", res["origins"]
layer_types = [l["name"]["type"] for l in res["layers"]]
assert "workspace" in layer_types and "requirements" in layer_types, res["layers"]

r_upd = rpc(3, "config/update", {"sandbox_mode": "danger-full-access"})
assert "error" in r_upd and r_upd["error"]["code"] == -32003, r_upd

r_ok = rpc(4, "config/update", {"sandbox_mode": "read-only"})
assert "result" in r_ok, r_ok

rpc(5, "shutdown")
proc.wait(timeout=5)
print("app-server requirements E2E PASSED.")
PY

echo "Codex requirements verification PASSED."
