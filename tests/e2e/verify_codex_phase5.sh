#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

# shellcheck source=tests/common/unit_test_helper.sh
source "$ROOT/tests/common/unit_test_helper.sh"

echo "[1/3] Compiling tests/unit/test_codex_phase5.c..."
TEST_BIN="/tmp/pico-test-codex-phase5"
pico_build_unit_test "$ROOT/tests/unit/test_codex_phase5.c" "$TEST_BIN"

echo "[2/3] Running test_codex_phase5..."
"$TEST_BIN"
rm -f "$TEST_BIN"

echo "[3/3] E2E CLI exec review --help & app-server skills/list openai.yaml metadata..."
TMPDIR_E2E="$(mktemp -d /tmp/pico-phase5-e2e-XXXXXX)"
trap 'rm -rf "$TMPDIR_E2E"' EXIT
mkdir -p "$TMPDIR_E2E/home" "$TMPDIR_E2E/ws/.agents/skills/hidden-skill/agents"

cat >"$TMPDIR_E2E/ws/.agents/skills/hidden-skill/SKILL.md" <<'EOF'
---
name: hidden-skill
description: Full hidden skill description
---
Do the hidden thing.
EOF

cat >"$TMPDIR_E2E/ws/.agents/skills/hidden-skill/agents/openai.yaml" <<'EOF'
interface:
  display_name: "Hidden Helper"
  short_description: "Explicit-only skill"
  default_prompt: "Run $hidden-skill"
policy:
  allow_implicit_invocation: false
EOF

"$ROOT/build/pico-agent" exec review --help >/dev/null

PICO_AGENT_HOME="$TMPDIR_E2E/home" TMPDIR_E2E="$TMPDIR_E2E" ROOT="$ROOT" python3 - <<'PY'
import json, os, subprocess

root = os.environ["ROOT"]
ws = os.path.join(os.environ["TMPDIR_E2E"], "ws")

proc = subprocess.Popen(
    [os.path.join(root, "build/pico-agent"), "app-server", "--cwd", ws],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
)
proc.stdin.write(json.dumps({"jsonrpc": "2.0", "id": 1, "method": "skills/list", "params": {}}) + "\n")
proc.stdin.flush()
line = proc.stdout.readline()
proc.stdin.close()
proc.terminate()
proc.wait(timeout=5)

assert line, "EOF from app-server skills/list"
msg = json.loads(line)
skills = msg["result"]["skills"]
assert len(skills) == 1, skills
sk = skills[0]
assert sk["name"] == "hidden-skill", sk
assert sk["display_name"] == "Hidden Helper", sk
assert sk["short_description"] == "Explicit-only skill", sk
assert sk["default_prompt"] == "Run $hidden-skill", sk
assert sk["allow_implicit_invocation"] is False, sk
print("  [PASS] app-server skills/list openai.yaml metadata")
PY

echo "VERIFY PHASE 5 PASSED"
