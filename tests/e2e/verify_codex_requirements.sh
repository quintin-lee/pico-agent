#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

cache_val() {
  local key="$1"
  local cache="$ROOT/build/CMakeCache.txt"
  if [ -f "$cache" ]; then
    grep -E "^${key}:[^=]*=" "$cache" | head -n1 | cut -d= -f2-
  fi
}

CSILK_ROOT="${CSILK_ROOT:-$(cache_val CSILK_ROOT)}"
CSILK_ROOT="${CSILK_ROOT:-$ROOT/../csilk}"
CSILK_BUILD_DIR="${CSILK_BUILD_DIR:-$(cache_val CSILK_BUILD_DIR)}"
CSILK_BUILD_DIR="${CSILK_BUILD_DIR:-$CSILK_ROOT/build}"
CSILK_AI_ROOT="${CSILK_AI_ROOT:-$(cache_val CSILK_AI_ROOT)}"
CSILK_AI_ROOT="${CSILK_AI_ROOT:-$ROOT/../csilk-ai}"
CSILK_AI_BUILD_DIR="${CSILK_AI_BUILD_DIR:-$(cache_val CSILK_AI_BUILD_DIR)}"
CSILK_AI_BUILD_DIR="${CSILK_AI_BUILD_DIR:-$CSILK_AI_ROOT/build-ai}"
CMODEL_ROOT="${CMODEL_ROOT:-$(cache_val CMODEL_ROOT)}"
CMODEL_ROOT="${CMODEL_ROOT:-$ROOT/../cmod}"
CMODEL_BUILD_DIR="${CMODEL_BUILD_DIR:-$(cache_val CMODEL_BUILD_DIR)}"
CMODEL_BUILD_DIR="${CMODEL_BUILD_DIR:-$CMODEL_ROOT/build/lib}"

PICO_SANITIZE_FLAGS="${PICO_SANITIZE_FLAGS:-$(cache_val PICO_SANITIZE_FLAGS)}"
SAN_FLAGS=""
if [[ -n "$PICO_SANITIZE_FLAGS" ]]; then
  SAN_FLAGS="-fsanitize=$PICO_SANITIZE_FLAGS -fno-omit-frame-pointer -g"
fi

C_STD_FLAG="-std=c23"
if ! gcc -std=c23 -x c -fsyntax-only /dev/null >/dev/null 2>&1; then
  C_STD_FLAG="-std=c2x"
fi

EXTRA_DB_LIBS=()
if nm -u "$CSILK_BUILD_DIR/libcsilk-db.a" 2>/dev/null | grep -q 'PQconnectdb'; then
  EXTRA_DB_LIBS+=(-lpq)
fi

echo "[1/4] Compiling tests/unit/test_codex_requirements.c..."
TEST_BIN="/tmp/pico-test-codex-requirements"
gcc $C_STD_FLAG -Wall -Wextra -D_GNU_SOURCE \
  ${SAN_FLAGS} \
  -I"$ROOT/src" \
  -I"$CSILK_ROOT/include" \
  -I"$CSILK_BUILD_DIR/include" \
  -I"$CSILK_AI_ROOT/packages/ai/include" \
  -I"$CMODEL_ROOT/include" \
  "$ROOT/tests/unit/test_codex_requirements.c" \
  $(find "$ROOT/build/CMakeFiles/pico-agent.dir/src" -name '*.o' ! -name 'main.c.o') \
  -L"$CSILK_BUILD_DIR" \
  -L"$CSILK_AI_BUILD_DIR" \
  -L"$CMODEL_BUILD_DIR" \
  -Wl,-rpath,"$CSILK_BUILD_DIR" \
  -Wl,-rpath,"$CSILK_AI_BUILD_DIR" \
  -Wl,-rpath,"$CMODEL_BUILD_DIR" \
  -Wl,--start-group \
  "$CSILK_BUILD_DIR/libcsilk-base.a" \
  "$CSILK_BUILD_DIR/libcsilk-db.a" \
  "$CSILK_BUILD_DIR/libcsilk-http.a" \
  "$CSILK_BUILD_DIR/libcsilk-app.a" \
  "$CSILK_BUILD_DIR/libcsilk-middleware.a" \
  "$CSILK_BUILD_DIR/libcsilk-runtime.a" \
  "$CSILK_BUILD_DIR/libyyjson.a" \
  "$CSILK_AI_BUILD_DIR/libcsilk_ai.a" \
  "$CMODEL_BUILD_DIR/libcmodel.a" \
  -lssl -lcrypto -lcurl -luv -lnghttp2 -lllhttp -lyaml -lsqlite3 "${EXTRA_DB_LIBS[@]}" -lpthread -ldl -lm \
  -Wl,--end-group \
  -Wl,--allow-shlib-undefined -Wl,-E \
  -o "$TEST_BIN"

echo "[2/4] Running test_codex_requirements..."
"$TEST_BIN"
rm -f "$TEST_BIN"

echo "[3/4] E2E CLI checks for requirements.toml..."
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

echo "[4/4] E2E app-server checks for requirements, origins, and layers..."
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
