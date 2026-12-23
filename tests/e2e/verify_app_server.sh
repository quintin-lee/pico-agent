#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

echo "[1/3] Checking app-server JSON-RPC over stdio..."
python3 - "$ROOT" <<'PY'
import json
import os
import subprocess
import sys
import tempfile

root = sys.argv[1]
with tempfile.TemporaryDirectory(prefix="pico-app-srv-") as td:
    env = os.environ.copy()
    env["PICO_AGENT_HOME"] = os.path.join(td, "home")
    env["PICO_AGENT_SESSION_DIR"] = os.path.join(td, "sessions")
    proc = subprocess.Popen(
        [f"{root}/build/pico-agent", "app-server", "--cwd", root, "--sandbox", "read-only"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        env=env,
    )

    def rpc(req_id, method, params=None):
        payload = {"jsonrpc": "2.0", "id": req_id, "method": method, "params": params or {}}
        proc.stdin.write(json.dumps(payload) + "\n")
        proc.stdin.flush()
        while True:
            line = proc.stdout.readline()
            assert line, f"EOF waiting for response to {method}"
            msg = json.loads(line)
            if "id" not in msg:
                continue
            assert msg.get("id") == req_id, f"unexpected id: {msg}"
            assert "result" in msg, f"RPC error for {method}: {msg}"
            return msg["result"]

    init_res = rpc(1, "initialize")
    assert init_res["server"] == "pico-agent-app-server"
    assert init_res["workspace_root"] == root
    assert init_res["sandbox_mode"] == "read-only"
    assert "session_id" in init_res and "trust_level" in init_res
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

    pr_res = rpc(13, "prompts/list")
    assert isinstance(pr_res["prompts"], list)

    ep_add = rpc(14, "exec_policy/add", {"prefix": "git status", "action": "allow"})
    assert any(r["prefix"] == "git status" and r["action"] == "allow" for r in ep_add["rules"])
    ep_list = rpc(15, "exec_policy/list")
    assert any(r["prefix"] == "git status" for r in ep_list["rules"])
    ep_rm = rpc(16, "exec_policy/remove", {"prefix": "git status"})
    assert not any(r["prefix"] == "git status" for r in ep_rm["rules"])

    ren_res = rpc(17, "session/rename", {"title": "Workbench Test"})
    assert ren_res["ok"] is True and ren_res["title"] == "Workbench Test"

    upd2 = rpc(18, "config/update", {"personality": "terse"})
    assert upd2["personality"] == "terse"

    chk_res = rpc(19, "session/checkpoints")
    assert "checkpoints" in chk_res and chk_res["total"] == 0

    rw_res = rpc(20, "session/rewind", {"target_count": 0})
    assert rw_res["restored"] == 0

    epc_res = rpc(21, "exec_policy/check", {"command": "git status"})
    assert epc_res["decision"] == "allow" and epc_res["safe_readonly"] is True

    fl_res = rpc(22, "features/list")
    assert "features" in fl_res and "mcp_pool" in fl_res["features"] and "subagents" in fl_res["features"], fl_res

    fu_res = rpc(23, "features/update", {"name": "hooks", "enabled": False})
    assert fu_res["features"]["hooks"] is False

    hk_res = rpc(24, "hooks/list")
    assert hk_res["enabled"] is False and isinstance(hk_res["pre_tool_use"], list)
    assert isinstance(hk_res.get("session_start"), list) and isinstance(hk_res.get("user_prompt_submit"), list), hk_res

    sb_res = rpc(40, "sandbox/status")
    assert "sandbox_backend" in sb_res and isinstance(sb_res.get("landlock_available"), bool) and isinstance(sb_res.get("bwrap_available"), bool), sb_res

    ml_res = rpc(41, "model/list")
    assert isinstance(ml_res.get("models"), list), ml_res
    for m in ml_res["models"]:
        assert "context_window" in m and isinstance(m["context_window"], int), m

    ce_res = rpc(42, "command/exec", {"command": "echo codex-rpc-ok"})
    assert ce_res["exit_code"] == 0 and "codex-rpc-ok" in ce_res["stdout"] and "sandbox_backend" in ce_res, ce_res

    wf_res = rpc(25, "workspace/files", {"query": "README"})
    assert isinstance(wf_res["files"], list) and any("README.md" in f for f in wf_res["files"]), wf_res

    mr_res = rpc(26, "mcp/resources")
    assert mr_res.get("ok") is True and isinstance(mr_res.get("resources"), list), mr_res

    # turn/steer when idle must return JSON-RPC error -32002
    proc.stdin.write(json.dumps({"jsonrpc": "2.0", "id": 27, "method": "turn/steer", "params": {"message": "hi"}}) + "\n")
    proc.stdin.flush()
    steer_err = json.loads(proc.stdout.readline())
    assert steer_err.get("id") == 27 and steer_err.get("error", {}).get("code") == -32002, steer_err

    # Phase 6: config/update verbosity + net, config/trust, doctor/run, session/search, session/export, mcp/add+remove
    upd3 = rpc(29, "config/update", {"model_verbosity": "low", "sandbox_network_access": True})
    assert upd3["model_verbosity"] == "low" and upd3["sandbox_network_access"] is True, upd3
    upd4 = rpc(30, "config/update", {"sandbox_network_access": False})
    assert upd4["sandbox_network_access"] is False, upd4

    tr_res = rpc(31, "config/trust", {"trusted": True})
    assert tr_res["ok"] is True and tr_res["trust_level"] == "trusted" and tr_res["restricted"] is False, tr_res

    doc_res = rpc(32, "doctor/run")
    assert doc_res["workspace_root"] == root and isinstance(doc_res["bwrap_available"], bool), doc_res
    assert isinstance(doc_res.get("landlock_available"), bool) and "sandbox_backend" in doc_res and isinstance(doc_res.get("context_window"), int), doc_res
    assert isinstance(doc_res["instruction_files"], int) and isinstance(doc_res["exec_policy_rules"], int), doc_res
    assert isinstance(doc_res.get("subagent_defs"), int) and doc_res["subagent_defs"] >= 4, doc_res

    sa_defs_res = rpc(37, "subagent/defs")
    sa_def_names = {d["name"] for d in sa_defs_res.get("defs", [])}
    assert {"default", "explorer", "reviewer", "worker"}.issubset(sa_def_names), sa_defs_res
    sa_list_res = rpc(38, "subagent/list")
    assert isinstance(sa_list_res.get("agents"), list) and isinstance(sa_list_res.get("limits"), dict), sa_list_res
    sa_close_res = rpc(39, "subagent/close", {"agent_id": "all"})
    assert sa_close_res.get("ok") is True, sa_close_res

    ss_res = rpc(33, "session/search", {"query": "Workbench"})
    assert isinstance(ss_res["sessions"], list), ss_res

    se_res = rpc(34, "session/export")
    assert se_res["ok"] is True and isinstance(se_res["markdown"], str) and "# " in se_res["markdown"], se_res

    ma_res = rpc(35, "mcp/add", {"name": "wb_demo", "transport": "http", "target": "http://127.0.0.1:9997/mcp"})
    assert ma_res["ok"] is True and any(s["name"] == "wb_demo" for s in ma_res["servers"]), ma_res
    mrm_res = rpc(36, "mcp/remove", {"name": "wb_demo"})
    assert mrm_res["ok"] is True and not any(s["name"] == "wb_demo" for s in mrm_res["servers"]), mrm_res

    # Commit 7: Non-blocking async RPC during slow command/exec
    proc.stdin.write(json.dumps({"jsonrpc": "2.0", "id": 43, "method": "command/exec", "params": {"command": "sleep 0.6 && echo slow-done"}}) + "\n")
    proc.stdin.write(json.dumps({"jsonrpc": "2.0", "id": 44, "method": "sandbox/status", "params": {}}) + "\n")
    proc.stdin.flush()
    r1 = json.loads(proc.stdout.readline())
    r2 = json.loads(proc.stdout.readline())
    assert r1.get("id") == 44 and r2.get("id") == 43, f"expected non-blocking order [44, 43], got [{r1.get('id')}, {r2.get('id')}]"
    assert r2.get("result", {}).get("exit_code") == 0 and "slow-done" in r2.get("result", {}).get("stdout", ""), r2

    # Commit 7: Codex v2 aliases & >20KB prompt without 16KB cap
    ts_res = rpc(45, "thread/start")
    assert ts_res.get("ok") is True and "threadId" in ts_res and "session_id" in ts_res, ts_res
    tl_res = rpc(46, "thread/list")
    assert isinstance(tl_res.get("sessions"), list), tl_res
    trb_res = rpc(47, "thread/rollback", {"numTurns": 1})
    assert "restored" in trb_res, trb_res
    tcs_res = rpc(48, "thread/compact/start", {"use_llm": False})
    assert "message_count" in tcs_res, tcs_res

    big_prompt = "A" * 24576
    proc.stdin.write(json.dumps({"jsonrpc": "2.0", "id": 49, "method": "turn/start", "params": {"prompt": big_prompt}}) + "\n")
    proc.stdin.flush()
    # Read until we receive id 49 response (ignore async notifications)
    acc49 = None
    for _ in range(10):
        m = json.loads(proc.stdout.readline())
        if m.get("id") == 49:
            acc49 = m
            break
    assert acc49 is not None and acc49.get("result", {}).get("accepted") is True, acc49

    proc.stdin.write(json.dumps({"jsonrpc": "2.0", "id": 50, "method": "turn/interrupt", "params": {}}) + "\n")
    proc.stdin.flush()
    int50 = None
    for _ in range(20):
        m = json.loads(proc.stdout.readline())
        if m.get("id") == 50:
            int50 = m
            break
    assert int50 is not None and int50.get("result", {}).get("cancelled") is True, int50

    shut_res = rpc(28, "shutdown")
    assert shut_res["ok"] is True

    rc = proc.wait(timeout=5)
    assert rc == 0, f"app-server exited with {rc}"
    print("app-server JSON-RPC check PASSED:", init_res["git_branch"])

# Immediate cancellation latency test against a 10s-stalled local mock LLM
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

stall_stop = threading.Event()

class StallLLMHandler(BaseHTTPRequestHandler):
    def log_message(self, format, *args):
        pass
    def do_POST(self):
        ln = int(self.headers.get("Content-Length", "0"))
        if ln > 0:
            self.rfile.read(ln)
        stall_stop.wait(10.0)
        try:
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            body = json.dumps({"id":"c1","object":"chat.completion","choices":[{"index":0,"message":{"role":"assistant","content":"too late"},"finish_reason":"stop"}]}).encode()
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        except OSError:
            pass

stall_srv = ThreadingHTTPServer(("127.0.0.1", 0), StallLLMHandler)
stall_port = stall_srv.server_address[1]
stall_thr = threading.Thread(target=stall_srv.serve_forever, daemon=True)
stall_thr.start()

try:
    with tempfile.TemporaryDirectory(prefix="pico-app-cancel-") as td2:
        home2 = os.path.join(td2, "home")
        os.makedirs(home2, exist_ok=True)
        ai_cfg2 = os.path.join(td2, "ai.json")
        with open(ai_cfg2, "w", encoding="utf-8") as cf:
            json.dump({
                "default_provider": "mock",
                "default_model": "mock-m",
                "providers": [{
                    "id": "mock",
                    "driver": "openai",
                    "api_key": "sk-mock",
                    "base_url": f"http://127.0.0.1:{stall_port}/v1",
                    "models": ["mock-m"],
                }],
            }, cf)
        env2 = os.environ.copy()
        env2["PICO_AGENT_HOME"] = home2
        env2["PICO_AGENT_SESSION_DIR"] = os.path.join(td2, "sessions")
        env2["PICO_AGENT_AI_ALLOW_LOCAL"] = "1"
        env2["AI_CONFIG"] = ai_cfg2
        p2 = subprocess.Popen(
            [f"{root}/build/pico-agent", "app-server", "--cwd", root, "--sandbox", "read-only"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=env2,
        )
        def rpc2(req_id, method, params=None):
            p2.stdin.write(json.dumps({"jsonrpc": "2.0", "id": req_id, "method": method, "params": params or {}}) + "\n")
            p2.stdin.flush()
            while True:
                line = p2.stdout.readline()
                assert line, f"EOF waiting for {method}"
                m = json.loads(line)
                if m.get("id") == req_id:
                    return m
        r_init = rpc2(1, "initialize")
        assert "result" in r_init, r_init
        r_start = rpc2(2, "turn/start", {"prompt": "please stall"})
        assert r_start.get("result", {}).get("accepted") is True, r_start
        time.sleep(0.25)
        t_cancel = time.monotonic()
        r_cancel = rpc2(3, "turn/cancel")
        assert r_cancel.get("result", {}).get("cancelled") is True, r_cancel
        err_msg = None
        while time.monotonic() - t_cancel < 3.0:
            line = p2.stdout.readline()
            assert line, "EOF waiting for turn/error"
            m = json.loads(line)
            if m.get("method") == "turn/error":
                err_msg = m
                break
        dt_cancel = time.monotonic() - t_cancel
        assert err_msg is not None, f"turn/error did not arrive promptly after cancel (dt={dt_cancel:.3f}s)"
        code = int(err_msg.get("params", {}).get("code", 0))
        msg_text = str(err_msg.get("params", {}).get("message", "")).lower()
        assert code == 1007, f"expected AI_RUNTIME_ERR_CANCELLED (1007), got {err_msg}"
        assert "cancel" in msg_text, f"expected cancel message, got {err_msg}"
        assert dt_cancel < 2.0, f"cancel took too long: {dt_cancel:.3f}s"
        r_shut = rpc2(4, "shutdown")
        assert r_shut.get("result", {}).get("ok") is True
        p2.wait(timeout=5)
        print(f"app-server immediate cancel check PASSED ({dt_cancel*1000:.0f} ms)")
finally:
    stall_stop.set()
    stall_srv.shutdown()
    stall_srv.server_close()
PY

echo "[2/3] Running Tauri Rust unit tests (offline)..."
cargo test --manifest-path desktop/src-tauri/Cargo.toml --offline

echo "[3/3] Building Web/Tauri frontend..."
npm --prefix web run build

echo "Commit 2 verification PASSED."
