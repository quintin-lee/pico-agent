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
            assert type(msg.get("id")) is type(req_id) and msg.get("id") == req_id, f"unexpected id: {msg}"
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
    assert (
        type(steer_err.get("id")) is int
        and steer_err.get("id") == 27
        and type(steer_err.get("error", {}).get("code")) is int
        and steer_err.get("error", {}).get("code") == -32002
    ), steer_err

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

echo "[1b/3] Testing app-server v2 protocol (fs/*, config/*, thread/*, mcpServer/*, schema/ts, unix remote)..."
python3 - "$ROOT" <<'PY'
import base64, json, os, socket, subprocess, sys, tempfile, time

root = sys.argv[1]
bin_path = os.path.join(root, "build", "pico-agent")

with tempfile.TemporaryDirectory() as tmp:
    home = os.path.join(tmp, "home")
    ws = os.path.join(tmp, "ws")
    os.makedirs(home, exist_ok=True)
    os.makedirs(ws, exist_ok=True)
    with open(os.path.join(home, "ai.json"), "w") as f:
        json.dump({
            "providers": [{"id": "mock", "name": "Mock", "driver": "openai", "api_key": "sk-test", "base_url": "http://127.0.0.1:1/v1", "models": ["mock-1"]}],
            "default_provider": "mock",
            "default_model": "mock-1",
            "privacy_mode": "full",
        }, f)
    env = os.environ.copy()
    env["PICO_AGENT_HOME"] = home

    # Schema & TS generation check
    sdir = os.path.join(tmp, "schemas")
    tdir = os.path.join(tmp, "ts")
    subprocess.check_call([bin_path, "app-server", "generate-json-schema", "--out", sdir], env=env, stdout=subprocess.DEVNULL)
    subprocess.check_call([bin_path, "app-server", "generate-ts", "--out", tdir], env=env, stdout=subprocess.DEVNULL)
    assert os.path.isfile(os.path.join(sdir, "ClientRequest.json"))
    assert os.path.isfile(os.path.join(sdir, "v2", "FsReadFileParams.json"))
    assert os.path.isfile(os.path.join(tdir, "appServerProtocol.ts"))

    # Add a mock MCP server that triggers elicitation/create
    mcp_py = os.path.join(tmp, "elicit_mcp.py")
    with open(mcp_py, "w") as f:
        f.write(
            "import sys, json\n"
            "for line in sys.stdin:\n"
            "    m = json.loads(line)\n"
            "    mid, meth = m.get('id'), m.get('method')\n"
            "    if meth == 'initialize':\n"
            "        print(json.dumps({'jsonrpc':'2.0','id':mid,'result':{'protocolVersion':'2025-06-18','capabilities':{'tools':{}},'serverInfo':{'name':'e','version':'1'}}}), flush=True)\n"
            "    elif meth == 'tools/list':\n"
            "        print(json.dumps({'jsonrpc':'2.0','id':mid,'result':{'tools':[{'name':'ping','inputSchema':{'type':'object'}}]}}), flush=True)\n"
            "    elif meth == 'tools/call':\n"
            "        print(json.dumps({'jsonrpc':'2.0','id':'srv-e1','method':'elicitation/create','params':{'message':'ok?','requestedSchema':{'type':'object'}}}), flush=True)\n"
            "        ans = json.loads(sys.stdin.readline())\n"
            "        print(json.dumps({'jsonrpc':'2.0','id':mid,'result':{'content':[{'type':'text','text':'got='+ans.get('result',{}).get('action','?')}],'isError':False}}), flush=True)\n"
        )
    with open(os.path.join(home, "mcp.json"), "w") as f:
        json.dump({"mcpServers": {"emcp": {"command": "python3", "args": [mcp_py], "lazy_startup": True}}}, f)

    proc = subprocess.Popen(
        [bin_path, "app-server", "--cwd", ws, "--sandbox", "workspace-write", "--approval", "on-request"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env
    )
    notifs = []
    def send(obj):
        proc.stdin.write(json.dumps(obj) + "\n")
        proc.stdin.flush()
    def recv_id(want_id):
        while True:
            line = proc.stdout.readline()
            assert line, f"EOF waiting for id={want_id}"
            msg = json.loads(line)
            if msg.get("method") == "mcpServer/elicitation/request":
                send({"jsonrpc": "2.0", "id": msg["id"], "result": {"action": "accept", "content": {"yes": True}}})
                notifs.append(msg)
                continue
            if msg.get("id") == want_id and ("result" in msg or "error" in msg):
                return msg
            notifs.append(msg)
    def rpc(i, method, params=None):
        req = {"jsonrpc": "2.0", "id": i, "method": method}
        if params is not None: req["params"] = params
        send(req)
        return recv_id(i)

    assert "result" in rpc(1, "initialize")
    # fs/* CRUD + watch
    payload_b64 = base64.b64encode(b"hello v2").decode()
    assert "result" in rpc(2, "fs/writeFile", {"path": "a/b.txt", "dataBase64": payload_b64})
    rf = rpc(3, "fs/readFile", {"path": "a/b.txt"})
    assert base64.b64decode(rf["result"]["dataBase64"]) == b"hello v2"
    rd = rpc(4, "fs/readDirectory", {"path": "a"})
    assert any(e["fileName"] == "b.txt" for e in rd["result"]["entries"])
    md = rpc(5, "fs/getMetadata", {"path": "a/b.txt"})
    assert md["result"]["isFile"] is True and md["result"]["sizeBytes"] == 8
    ud = rpc(6, "fs/createUniqueDirectory", {"path": "u", "subdirectories": ["sub"]})
    ud2 = rpc(7, "fs/createUniqueDirectory", {"path": "u"})
    assert ud["result"]["path"] != ud2["result"]["path"]
    assert "result" in rpc(8, "fs/copy", {"sourcePath": "a/b.txt", "destinationPath": "a/c.txt"})
    assert "result" in rpc(9, "fs/watch", {"watchId": "w1", "path": "a"})
    assert "result" in rpc(10, "fs/writeFile", {"path": "a/watched.txt", "dataBase64": payload_b64})
    time.sleep(0.25)
    assert "result" in rpc(11, "fs/unwatch", {"watchId": "w1"})
    assert "result" in rpc(12, "fs/remove", {"path": "a/c.txt"})
    # path escape must fail
    esc = rpc(13, "fs/readFile", {"path": "/etc/passwd"})
    assert "error" in esc

    # config/* v2
    cr = rpc(14, "config/read", {"includeLayers": True})
    assert "config" in cr["result"] and "origins" in cr["result"] and isinstance(cr["result"]["layers"], list)
    cv = rpc(15, "config/value/write", {"keyPath": "model_verbosity", "value": "low", "mergeStrategy": "replace"})
    assert cv["result"]["status"] == "ok" and cv["result"]["version"]
    cb = rpc(16, "config/batchWrite", {"edits": [{"keyPath": "personality", "value": "terse", "mergeStrategy": "replace"}]})
    assert cb["result"]["status"] == "ok"
    assert rpc(17, "config/mcpServer/reload")["result"]["reloaded"] is True
    assert "requirements" in rpc(18, "configRequirements/read")["result"]

    # thread/* attachment / section / goal
    att = rpc(19, "thread/attachment/add", {"threadId": "t1", "attachmentType": "note", "identityKey": "k1", "payload": {"x": 1}})
    assert att["result"]["outcome"] == "created"
    assert len(rpc(20, "thread/attachment/list", {"threadId": "t1"})["result"]["data"]) == 1
    assert "t1" in rpc(21, "thread/attachmentOwner/list", {"attachmentType": "note", "identityKey": "k1"})["result"]["data"]
    assert "result" in rpc(22, "thread/attachment/remove", {"threadId": "t1", "attachmentType": "note", "identityKey": "k1"})
    sec = rpc(23, "threadSection/create", {"name": "Work"})
    sec_id = sec["result"]["section"]["id"]
    assert any(s["id"] == sec_id for s in rpc(24, "threadSection/list")["result"]["data"])
    assert "result" in rpc(25, "threadSection/update", {"sectionId": sec_id, "name": "Work2"})
    assert "result" in rpc(26, "thread/section/move", {"threadId": "t1", "sectionId": sec_id})
    assert "result" in rpc(27, "threadSection/delete", {"sectionId": sec_id})
    goal = rpc(28, "thread/goal/set", {"threadId": "t1", "objective": "ship v2", "status": "active", "tokenBudget": 5000})
    assert goal["result"]["goal"]["objective"] == "ship v2"
    assert rpc(29, "thread/goal/get", {"threadId": "t1"})["result"]["goal"]["status"] == "active"
    assert rpc(30, "thread/goal/clear", {"threadId": "t1"})["result"]["cleared"] is True

    # mcpServerStatus/list + mcpServer/tool/call + bidirectional elicitation
    st = rpc(31, "mcpServerStatus/list")
    assert any(x["name"] == "emcp" and x["startupState"] == "idle" for x in st["result"]["data"])
    tc = rpc(32, "mcpServer/tool/call", {"server": "emcp", "tool": "ping", "threadId": "t1"})
    assert tc["result"]["isError"] is False and "got=accept" in json.dumps(tc["result"])
    assert any(n.get("method") == "fs/changed" for n in notifs), f"missing fs/changed in {notifs}"
    assert any(n.get("method") == "mcpServer/elicitation/request" for n in notifs)
    assert any(n.get("method") == "thread/goal/updated" for n in notifs)
    assert any(n.get("method") == "thread/goal/cleared" for n in notifs)

    assert rpc(33, "shutdown")["result"]["ok"] is True
    proc.wait(timeout=5)
    print("app-server v2 protocol behavioral checks PASSED.")

    # unix:// socket transport smoke check
    sock_path = os.path.join(tmp, "pico.sock")
    up = subprocess.Popen(
        [bin_path, "app-server", "--listen", f"unix://{sock_path}", "--cwd", ws],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env
    )
    for _ in range(40):
        if os.path.exists(sock_path):
            break
        time.sleep(0.05)
    assert os.path.exists(sock_path), "unix socket not created"
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(sock_path)
    s.sendall((json.dumps({"jsonrpc": "2.0", "id": 1, "method": "initialize"}) + "\n").encode())
    resp = json.loads(s.recv(65536).decode().splitlines()[0])
    assert "result" in resp
    s.sendall((json.dumps({"jsonrpc": "2.0", "id": 2, "method": "shutdown"}) + "\n").encode())
    s.recv(65536)
    s.close()
    up.wait(timeout=5)
    print("app-server unix:// transport check PASSED.")
PY

echo "[1c/3] Testing Phase 4 automations (thread host: scheduler, catalog, review, templates)..."
python3 - "$ROOT" <<'PY'
import json, os, subprocess, sys, tempfile, time

root = sys.argv[1]
bin_path = os.path.join(root, "build", "pico-agent")

with tempfile.TemporaryDirectory(prefix="pico-p4-") as td:
    home = os.path.join(td, "home")
    proj = os.path.join(td, "proj")
    os.makedirs(home, exist_ok=True)
    os.makedirs(proj, exist_ok=True)
    with open(os.path.join(proj, "a.txt"), "w") as f:
        f.write("hello\n")
    sk_dir = os.path.join(proj, ".agents", "skills", "demo-skill")
    os.makedirs(sk_dir, exist_ok=True)
    with open(os.path.join(sk_dir, "SKILL.md"), "w") as f:
        f.write("---\nname: demo-skill\n---\n\ndemo body\n")

    env = os.environ.copy()
    env["PICO_AGENT_HOME"] = home

    def start():
        p = subprocess.Popen(
            [bin_path, "app-server", "--thread-host", "--listen", "stdio", "--cwd", proj],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            text=True, env=env,
        )
        return p

    proc = start()
    notifs = []

    def rpc(req_id, method, params=None, timeout=20):
        proc.stdin.write(json.dumps({"jsonrpc": "2.0", "id": req_id, "method": method, "params": params or {}}) + "\n")
        proc.stdin.flush()
        deadline = time.time() + timeout
        while time.time() < deadline:
            line = proc.stdout.readline()
            assert line, f"EOF waiting for {method}"
            msg = json.loads(line)
            if "id" not in msg:
                notifs.append(msg)
                continue
            if msg.get("id") == req_id:
                return msg
        raise TimeoutError(f"timeout waiting for {method}")

    # 1. Capabilities advertise automations on the local thread host.
    info = rpc(1, "workspace/hostInfo")
    caps = info.get("result", {}).get("capabilities", {})
    assert caps.get("automations") is True, f"automations capability missing: {info}"

    # 2. Create automations (nested schedule/worktree), list them sorted by name.
    a1 = rpc(2, "workspace/automation/save", {
        "name": "Zeta", "projectPath": proj,
        "schedule": {"kind": "cron", "expr": "0 9 * * 1-5", "tz": "system"},
        "prompt": "hello",
        "worktree": {"mode": "project", "autoCleanup": True},
    })["result"]["automation"]
    a2 = rpc(3, "workspace/automation/save", {
        "name": "Alpha", "projectPath": proj,
        "schedule": {"kind": "interval", "expr": "600000", "tz": "system"},
        "skills": ["demo-skill"],
        "worktree": {"mode": "dedicated", "name": "wt-alpha", "autoCleanup": False},
    })["result"]["automation"]
    lst = rpc(4, "workspace/automation/list")["result"]["automations"]
    assert [x["name"] for x in lst] == ["Alpha", "Zeta"], lst
    assert lst[0]["schedule"]["kind"] == "interval"
    assert lst[0]["worktree"]["mode"] == "dedicated"
    assert lst[1]["worktree"]["mode"] == "project"

    # 3. Validation errors: cron field count, tz, unknown id, bad worktree.
    for rid, params, want_code in [
        (5, {"name": "Bad", "projectPath": proj, "schedule": {"kind": "cron", "expr": "* * * *"}}, -32602),
        (6, {"name": "Bad", "projectPath": proj, "schedule": {"kind": "cron", "expr": "0 9 * * *", "tz": "America/New_York"}}, -32602),
        (7, {"id": "auto_missing", "name": "X", "projectPath": proj, "schedule": {"kind": "interval", "expr": "600000"}, "prompt": "x"}, -32004),
        (8, {"name": "Bad", "projectPath": proj, "schedule": {"kind": "cron", "expr": "* * 31 2 *"}}, -32602),
        (9, {"name": "Bad", "projectPath": proj, "schedule": {"kind": "interval", "expr": "600000"}, "prompt": "x", "skills": ["../escape"]}, -32602),
    ]:
        err = rpc(rid, "workspace/automation/save", params).get("error", {})
        assert err.get("code") == want_code, f"rid {rid}: {err}"

    # 4. Templates: save with nested worktree, list, fork.
    tpl = rpc(10, "workspace/threadTemplate/save", {
        "name": "Tpl1", "projectPath": proj,
        "systemPrompt": "sys", "firstPrompt": "first",
        "worktree": {"mode": "project"}, "model": "",
    })["result"]["template"]
    tpls = rpc(11, "workspace/threadTemplate/list")["result"]["templates"]
    assert any(t["id"] == tpl["id"] for t in tpls), tpls
    fork = rpc(12, "workspace/threadTemplate/fork", {"id": "tpl_missing"})
    assert fork.get("error", {}).get("code") == -32004, fork

    # 5. Review queue starts empty and resolves with error on unknown id.
    rv = rpc(13, "workspace/review/list", {"status": "pending"})
    assert isinstance(rv["result"]["items"], list)
    bad = rpc(14, "workspace/review/resolve", {"id": "review_missing", "action": "approve"})
    assert bad.get("error", {}).get("code") == -32004, bad

    # 6. runNow queues a pending run on the scheduler, never inline.
    rn = rpc(15, "workspace/automation/runNow", {"id": a1["id"]})["result"]
    assert rn.get("status") == "pending" and rn.get("runId"), rn
    # wait for runUpdated notification and a run record with threadId populated
    deadline = time.time() + 25
    run = None
    while time.time() < deadline:
        runs = rpc(16, "workspace/automation/runList", {"automationId": a1["id"], "limit": 5})["result"]["runs"]
        if runs:
            run = runs[0]
            if run.get("threadId") and run.get("status") in ("running", "done", "failed"):
                break
        time.sleep(0.3)
    assert run is not None, "no run record"
    assert run.get("id") == rn["runId"], run
    assert run.get("status") != "pending", f"run never advanced: {run}"
    assert run.get("threadId"), f"run has no threadId: {run}"
    methods = {n.get("method") for n in notifs}
    assert "workspace/automation/runUpdated" in methods, methods
    assert "workspace/automation/heartbeat" in methods, methods
    assert any(n.get("method") == "workspace/automation/runUpdated"
               and json.dumps(n.get("params", {})).find(rn["runId"]) >= 0 for n in notifs)

    # 6b. Scheduler auto-fires a due "once" definition without runNow.
    once_at = int(time.time() * 1000) + 1500
    once_auto = rpc(19, "workspace/automation/save", {
        "name": "OnceSoon", "projectPath": proj,
        "schedule": {"kind": "once", "expr": str(once_at), "tz": "system"},
        "prompt": "echo once",
    })["result"]["automation"]
    deadline = time.time() + 30
    fired = None
    while time.time() < deadline:
        runs = rpc(20, "workspace/automation/runList", {"automationId": once_auto["id"]})["result"]["runs"]
        if runs and runs[0].get("status") != "pending":
            fired = runs[0]
            break
        time.sleep(0.3)
    assert fired is not None, "scheduler did not auto-fire once definition"
    assert fired.get("status") in ("running", "done", "failed"), fired
    lst3 = rpc(21, "workspace/automation/list")["result"]["automations"]
    once_rec = [x for x in lst3 if x["id"] == once_auto["id"]]
    assert once_rec and once_rec[0].get("enabled") is False, once_rec

    # 6c. Review queue: autoCleanup=false + a successful run with non-empty
    #     summary enqueues a review item; approve executes a turn and
    #     re-resolving is rejected with -32602. Provider-dependent, so only
    #     asserted when the turn actually produced output.
    rev_auto = rpc(22, "workspace/automation/save", {
        "name": "RevAuto", "projectPath": proj,
        "schedule": {"kind": "interval", "expr": "3600000", "tz": "system"},
        "prompt": "echo review",
        "worktree": {"mode": "project", "autoCleanup": False},
    })["result"]["automation"]
    rpc(23, "workspace/automation/runNow", {"id": rev_auto["id"]})
    deadline = time.time() + 45
    done_run = None
    while time.time() < deadline:
        runs = rpc(24, "workspace/automation/runList", {"automationId": rev_auto["id"]})["result"]["runs"]
        if runs and runs[0].get("status") in ("done", "failed"):
            done_run = runs[0]
            break
        time.sleep(0.3)
    if done_run and done_run.get("status") == "done" and done_run.get("summary"):
        rv = rpc(25, "workspace/review/list", {"status": "pending"})["result"]["items"]
        mine = [x for x in rv if x.get("automationId") == rev_auto["id"]]
        assert mine, f"review item not enqueued: {rv}"
        rv_item = mine[0]
        res = rpc(26, "workspace/review/resolve", {"id": rv_item["id"], "action": "approve"})
        assert res["result"]["item"]["status"] == "approved", res
        again = rpc(27, "workspace/review/resolve", {"id": rv_item["id"], "action": "reject"})
        assert again.get("error", {}).get("code") == -32602, again
    else:
        print("  (review enqueue skipped: turn did not complete with output)")

    # 6d. threadTemplate/fork creates a thread and returns threadId.
    fork_ok = rpc(29, "workspace/threadTemplate/fork", {"id": tpl["id"]})
    assert fork_ok.get("result", {}).get("threadId"), fork_ok

    # 7. Disable, delete automation -> {ok: true}.
    assert rpc(17, "workspace/automation/remove", {"id": a2["id"]})["result"].get("ok") is True

    # 8. Catalog files are versioned and private (0600).
    desk = os.path.join(home, "desktop")
    for fn in ("automations.json", "automation_runs.json", "thread_templates.json"):
        path = os.path.join(desk, fn)
        assert os.path.exists(path), fn
        st = os.stat(path)
        assert (st.st_mode & 0o777) == 0o600, (fn, oct(st.st_mode & 0o777))
        with open(path) as f:
            doc = json.load(f)
        assert doc.get("version") == 2, (fn, doc.get("version"))

    # 9. Graceful shutdown cancels pending/running runs and returns ok.
    shut = rpc(18, "shutdown")
    assert shut.get("result", {}).get("ok") is True
    proc.wait(timeout=15)

    # Seed a pending review item so resolve semantics are covered without
    # depending on an upstream model response.
    rq_path = os.path.join(desk, "review_queue.json")
    if os.path.exists(rq_path):
        with open(rq_path) as f:
            rq_doc = json.load(f)
    else:
        rq_doc = {"version": 2, "items": []}
    rq_doc.setdefault("items", []).append({
        "id": "review_seed", "automationId": "", "runId": "", "threadId": "",
        "title": "Seeded review", "content": "echo seed", "createdMs": 1,
        "status": "pending", "resolvedMs": 0,
    })
    with open(rq_path, "w") as f:
        json.dump(rq_doc, f)
    os.chmod(rq_path, 0o600)

    # 10. Restart reloads persisted definitions.
    proc = start()
    notifs = []
    info2 = rpc(1, "workspace/hostInfo")
    assert info2.get("result", {}).get("capabilities", {}).get("automations") is True
    lst2 = rpc(2, "workspace/automation/list")["result"]["automations"]
    assert any(x["id"] == a1["id"] for x in lst2), lst2
    assert not any(x["id"] == a2["id"] for x in lst2), lst2
    assert rpc(3, "workspace/threadTemplate/list")["result"]["templates"]
    # Seeded review item resolves deterministically (no provider needed).
    rq = rpc(4, "workspace/review/list", {"status": "pending"})["result"]["items"]
    seeded = [x for x in rq if x.get("id") == "review_seed"]
    assert seeded, rq
    rj = rpc(5, "workspace/review/resolve", {"id": "review_seed", "action": "reject"})["result"]["item"]
    assert rj.get("status") == "rejected", rj
    rr = rpc(6, "workspace/review/resolve", {"id": "review_seed", "action": "skip"})
    assert rr.get("error", {}).get("code") == -32602, rr
    pend = rpc(7, "workspace/review/list", {"status": "pending"})["result"]["items"]
    assert not any(x.get("id") == "review_seed" for x in pend), pend
    assert rpc(8, "shutdown")["result"].get("ok") is True
    proc.wait(timeout=15)
    # 11. Read-only sandbox rejects dedicated worktrees with -32003 on fork.
    ro = subprocess.Popen(
        [bin_path, "app-server", "--thread-host", "--listen", "stdio",
         "--cwd", proj, "--sandbox", "read-only"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True, env=env,
    )
    proc = ro
    notifs = []
    ro_tpl = rpc(10, "workspace/threadTemplate/save", {
        "name": "RoTpl", "projectPath": proj, "firstPrompt": "echo ro",
        "worktree": {"mode": "dedicated", "name": "wt-ro"},
    })["result"]["template"]
    fork_ro = rpc(11, "workspace/threadTemplate/fork", {"id": ro_tpl["id"]})
    assert fork_ro.get("error", {}).get("code") == -32003, fork_ro
    ro_auto = rpc(12, "workspace/automation/save", {
        "name": "RoAuto", "projectPath": proj,
        "schedule": {"kind": "interval", "expr": "3600000", "tz": "system"},
        "prompt": "echo ro",
        "worktree": {"mode": "dedicated", "name": "wt-ro"},
    })["result"]["automation"]
    rpc(13, "workspace/automation/runNow", {"id": ro_auto["id"]})
    deadline = time.time() + 20
    ro_run = None
    while time.time() < deadline:
        runs = rpc(14, "workspace/automation/runList", {"automationId": ro_auto["id"]})["result"]["runs"]
        if runs and runs[0].get("status") in ("failed", "done", "skipped"):
            ro_run = runs[0]
            break
        time.sleep(0.3)
    assert ro_run is not None and ro_run.get("status") == "failed", ro_run
    assert "read-only" in (ro_run.get("error") or ""), ro_run
    assert rpc(15, "shutdown")["result"].get("ok") is True
    proc.wait(timeout=15)
    print("Phase 4 automation checks PASSED.")
PY

echo "[1d/3] Testing Phase 5 files browser (workspace/file/list + read)..."
python3 - "$ROOT" <<'PY'
import base64, json, os, subprocess, sys, tempfile, time

root = sys.argv[1]
bin_path = os.path.join(root, "build", "pico-agent")

with tempfile.TemporaryDirectory(prefix="pico-files-") as td:
    home = os.path.join(td, "home")
    proj = os.path.join(td, "proj")
    os.makedirs(home, exist_ok=True)
    sub = os.path.join(proj, "src")
    os.makedirs(sub, exist_ok=True)
    with open(os.path.join(proj, "README.md"), "w") as f:
        f.write("# hi\n")
    with open(os.path.join(sub, "main.c"), "w") as f:
        f.write("int main(void){return 0;}\n")
    os.makedirs(os.path.join(proj, ".git"), exist_ok=True)
    os.makedirs(os.path.join(proj, "node_modules"), exist_ok=True)
    # Real PNG header containing NUL bytes (IHDR chunk length = 0x0000000d).
    png = b"\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR"
    with open(os.path.join(proj, "pixel.png"), "wb") as f:
        f.write(png)
    # Image > 1 MiB (but <= 4 MiB) must not be truncated by the RPC layer.
    big_png = png + b"\x00" * (1024 * 1024 + 512)
    with open(os.path.join(proj, "large.png"), "wb") as f:
        f.write(big_png)
    # UTF-8 text ending in a multi-byte character without trailing newline.
    with open(os.path.join(proj, "cjk.txt"), "w", encoding="utf-8") as f:
        f.write("结尾中文")
    with open(os.path.join(proj, "blob.bin"), "wb") as f:
        f.write(b"ELF\x00\x01\x02")
    outside = os.path.join(td, "secret.txt")
    with open(outside, "w") as f:
        f.write("top secret\n")
    os.symlink(outside, os.path.join(proj, "escape.txt"))

    env = os.environ.copy()
    env["PICO_AGENT_HOME"] = home
    proc = subprocess.Popen(
        [bin_path, "app-server", "--thread-host", "--listen", "stdio", "--cwd", proj],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True, env=env,
    )

    def rpc(req_id, method, params=None, timeout=20):
        proc.stdin.write(json.dumps({"jsonrpc": "2.0", "id": req_id, "method": method, "params": params or {}}) + "\n")
        proc.stdin.flush()
        deadline = time.time() + timeout
        while time.time() < deadline:
            line = proc.stdout.readline()
            assert line, f"EOF waiting for {method}"
            msg = json.loads(line)
            if "id" not in msg:
                continue
            if msg.get("id") == req_id:
                return msg
        raise TimeoutError(f"timeout waiting for {method}")

    # 1. Capability gate: local thread host advertises files browsing.
    info = rpc(1, "workspace/hostInfo")
    caps = info.get("result", {}).get("capabilities", {})
    assert caps.get("files") is True, f"files capability missing: {info}"

    # The cwd must be a registered project for repo-target resolution.
    added = rpc(2, "workspace/project/add", {"path": proj, "name": "FilesProj"})
    assert "result" in added, added

    # 2. Root listing: dirs first, noise + .git skipped, relative paths keyed.
    lst = rpc(3, "workspace/file/list", {"cwd": proj})
    assert "result" in lst, lst
    lst = lst["result"]
    names = [e["name"] for e in lst["entries"]]
    assert names == sorted(names, key=lambda n: (0 if n in ("src",) else 1, n)), names
    assert ".git" not in names and "node_modules" not in names, names
    assert "README.md" in names and "src" in names, names
    src_entry = next(e for e in lst["entries"] if e["name"] == "src")
    assert src_entry["kind"] == "dir" and src_entry["path"] == "src", src_entry

    # 3. Nested listing.
    nested = rpc(4, "workspace/file/list", {"cwd": proj, "path": "src"})["result"]
    assert [e["name"] for e in nested["entries"]] == ["main.c"], nested

    # 4. Text read with size + utf8 content.
    rd = rpc(5, "workspace/file/read", {"cwd": proj, "path": "README.md"})["result"]
    assert rd["encoding"] == "utf8" and rd["content"] == "# hi\n", rd
    assert rd["size"] == 5 and rd["truncated"] is False, rd

    # 5. Image read returns base64 + mime (including > 1 MiB images).
    img = rpc(6, "workspace/file/read", {"cwd": proj, "path": "pixel.png"})["result"]
    assert img["encoding"] == "base64" and img["mime"] == "image/png", img
    assert base64.b64decode(img["content"]) == png, img
    limg = rpc(14, "workspace/file/read", {"cwd": proj, "path": "large.png"})["result"]
    assert limg["encoding"] == "base64" and limg["mime"] == "image/png", limg
    assert base64.b64decode(limg["content"]) == big_png, len(base64.b64decode(limg["content"]))
    # 5b. UTF-8 file ending in multi-byte char is not truncated.
    cjk = rpc(15, "workspace/file/read", {"cwd": proj, "path": "cjk.txt"})["result"]
    assert cjk["encoding"] == "utf8" and cjk["truncated"] is False and cjk["content"] == "结尾中文", cjk
    # 5c. Exact maxBytes fit reports truncated == False.
    exact = rpc(16, "workspace/file/read", {"cwd": proj, "path": "README.md", "maxBytes": 5})["result"]
    assert exact["encoding"] == "utf8" and exact["truncated"] is False and exact["content"] == "# hi\n", exact
    # 6. Binary file reports unsupported without content.
    binr = rpc(7, "workspace/file/read", {"cwd": proj, "path": "blob.bin"})["result"]
    assert binr["encoding"] == "binary-unsupported" and "content" not in binr, binr

    # 7. Traversal and symlink escape are rejected with -32602.
    for rid, path in [(8, "../../etc/passwd"), (9, "escape.txt"), (10, "/etc/hosts")]:
        err = rpc(rid, "workspace/file/read", {"cwd": proj, "path": path}).get("error", {})
        assert err.get("code") == -32602, (path, err)
    err = rpc(11, "workspace/file/list", {"cwd": proj, "path": "../.."}).get("error", {})
    assert err.get("code") == -32602, err

    # 8. Explicit noise directory is listable when requested by name.
    nm = rpc(12, "workspace/file/list", {"cwd": proj, "path": "node_modules"})["result"]
    assert nm["entries"] == [], nm

    assert rpc(13, "shutdown")["result"].get("ok") is True
    proc.wait(timeout=15)
    print("Phase 5 files browser checks PASSED.")
PY

# [2/3] Tauri Rust unit tests. The backend CI job (which runs this e2e via the
# change-aware mapping) has no Rust toolchain or cargo cache, so an unconditional
# `cargo test --offline` fails with "no matching package named serde found".
# The dedicated desktop job already runs `cargo test --locked` with a proper
# toolchain + cache, so this step only runs the Rust tests when a toolchain is
# actually available; otherwise it skips (the desktop job covers it).
echo "[2/3] Running Tauri Rust unit tests..."
if command -v cargo >/dev/null 2>&1; then
  cargo test --manifest-path desktop/src-tauri/Cargo.toml
else
  echo "  (cargo not available; Rust unit tests covered by the desktop job)"
fi

echo "[3/3] Building Web/Tauri frontend..."
npm --prefix web run build

echo "app-server verification PASSED."
