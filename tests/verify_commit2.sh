#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

echo "[1/3] Checking app-server JSON-RPC over stdio..."
python3 - "$ROOT" <<'PY'
import json
import subprocess
import sys

root = sys.argv[1]
proc = subprocess.Popen(
    [f"{root}/build/pico-agent", "app-server", "--cwd", root, "--sandbox", "read-only"],
    stdin=subprocess.PIPE,
    stdout=subprocess.PIPE,
    stderr=subprocess.PIPE,
    text=True,
)

def rpc(req_id, method, params=None):
    payload = {"jsonrpc": "2.0", "id": req_id, "method": method, "params": params or {}}
    proc.stdin.write(json.dumps(payload) + "\n")
    proc.stdin.flush()
    line = proc.stdout.readline()
    assert line, f"EOF waiting for response to {method}"
    msg = json.loads(line)
    assert msg.get("id") == req_id, f"unexpected id: {msg}"
    assert "result" in msg, f"RPC error for {method}: {msg}"
    return msg["result"]

init_res = rpc(1, "initialize")
assert init_res["server"] == "pico-agent-app-server"
assert init_res["workspace_root"] == root
assert init_res["sandbox_mode"] == "read-only"
assert isinstance(init_res["providers"], list)

ws_res = rpc(2, "workspace/set", {"path": root, "sandbox_mode": "workspace-write", "approval_policy": "on-request"})
assert ws_res["sandbox_mode"] == "workspace-write"
assert ws_res["approval_policy"] == "on-request"

diff_res = rpc(3, "workspace/git_diff")
assert "branch" in diff_res and "status" in diff_res and "diff" in diff_res

reset_res = rpc(4, "session/reset")
assert reset_res["ok"] is True

slist_res = rpc(5, "session/list")
assert isinstance(slist_res["sessions"], list)

sk_res = rpc(6, "skills/list")
assert isinstance(sk_res["skills"], list)

mcp_res = rpc(7, "mcp/list")
assert isinstance(mcp_res["servers"], list)

cfg_res = rpc(8, "config/read")
assert cfg_res["sandbox_mode"] == "workspace-write"
assert isinstance(cfg_res["instruction_files"], list)
assert "web_search" in cfg_res and "env_policy" in cfg_res

upd_res = rpc(9, "config/update", {"web_search": True, "model": "rpc-model", "reasoning_effort": "high"})
assert upd_res["web_search"] is True
assert upd_res["model"] == "rpc-model"
assert upd_res["reasoning_effort"] == "high"

plist_res = rpc(10, "process/list")
assert isinstance(plist_res["processes"], list)

cmp_res = rpc(11, "session/compact", {"use_llm": False})
assert "message_count" in cmp_res

undo_res = rpc(12, "session/undo")
assert undo_res["restored"] == 0

shut_res = rpc(13, "shutdown")
assert shut_res["ok"] is True

rc = proc.wait(timeout=5)
assert rc == 0, f"app-server exited with {rc}"
print("app-server JSON-RPC check PASSED:", init_res["git_branch"])
PY

echo "[2/3] Running Tauri Rust unit tests (offline)..."
cargo test --manifest-path desktop/src-tauri/Cargo.toml --offline

echo "[3/3] Building Web/Tauri frontend..."
npm --prefix web run build

echo "Commit 2 verification PASSED."
