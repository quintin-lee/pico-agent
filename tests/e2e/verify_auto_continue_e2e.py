#!/usr/bin/env python3
import http.server
import json
import os
import pty
import re
import select
import shutil
import subprocess
import sys
import tempfile
import threading
import time

BIN = sys.argv[1]
ANSI_RE = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]|\x1b\][^\x07]*\x07")


class MockState:
    def __init__(self):
        self.lock = threading.Lock()
        self.steps = []
        self.cursor = 0
        self.reqs = []

    def reset(self, steps):
        with self.lock:
            self.steps = list(steps)
            self.cursor = 0
            self.reqs = []

    def next_step(self, req_info):
        with self.lock:
            self.reqs.append(req_info)
            if self.cursor < len(self.steps):
                s = self.steps[self.cursor]
                self.cursor += 1
                return s
            return {"kind": "text", "text": "DEFAULT_FINAL"}


STATE = MockState()


def sse_chat_chunks(text=None, tool_call=False, seq=0):
    chunks = []
    if tool_call:
        chunks.append({
            "id": f"chatcmpl-{seq}",
            "object": "chat.completion.chunk",
            "model": "mock-model",
            "choices": [{
                "index": 0,
                "delta": {
                    "role": "assistant",
                    "tool_calls": [{
                        "index": 0,
                        "id": f"call_{seq}",
                        "type": "function",
                        "function": {"name": "list_dir", "arguments": "{\"path\":\".\"}"},
                    }],
                },
                "finish_reason": None,
            }],
        })
        chunks.append({
            "id": f"chatcmpl-{seq}",
            "object": "chat.completion.chunk",
            "model": "mock-model",
            "choices": [{"index": 0, "delta": {}, "finish_reason": "tool_calls"}],
            "usage": {"prompt_tokens": 12, "completion_tokens": 6, "total_tokens": 18},
        })
    else:
        chunks.append({
            "id": f"chatcmpl-{seq}",
            "object": "chat.completion.chunk",
            "model": "mock-model",
            "choices": [{
                "index": 0,
                "delta": {"role": "assistant", "content": text or ""},
                "finish_reason": None,
            }],
        })
        chunks.append({
            "id": f"chatcmpl-{seq}",
            "object": "chat.completion.chunk",
            "model": "mock-model",
            "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}],
            "usage": {"prompt_tokens": 15, "completion_tokens": 7, "total_tokens": 22},
        })
    return "".join(f"data: {json.dumps(c)}\n\n" for c in chunks) + "data: [DONE]\n\n"


def json_chat_body(text=None, tool_call=False, seq=0):
    if tool_call:
        msg = {
            "role": "assistant",
            "content": "",
            "tool_calls": [{
                "id": f"call_{seq}",
                "type": "function",
                "function": {"name": "list_dir", "arguments": "{\"path\":\".\"}"},
            }],
        }
        fr = "tool_calls"
    else:
        msg = {"role": "assistant", "content": text or ""}
        fr = "stop"
    return json.dumps({
        "id": f"chatcmpl-{seq}",
        "object": "chat.completion",
        "model": "mock-model",
        "choices": [{"index": 0, "message": msg, "finish_reason": fr}],
        "usage": {"prompt_tokens": 15, "completion_tokens": 7, "total_tokens": 22},
    })


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, format, *args):
        pass

    def do_POST(self):
        cl = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(cl).decode("utf-8", errors="replace")
        body = json.loads(raw) if raw else {}
        info = {
            "stream": bool(body.get("stream")),
            "tool_count": len(body.get("tools") or []),
            "raw": raw,
        }
        step = STATE.next_step(info)
        delay = step.get("delay_ms", 0)
        if delay > 0:
            time.sleep(delay / 1000.0)
        seq = len(STATE.reqs)
        if info["stream"]:
            payload = sse_chat_chunks(
                text=step.get("text"),
                tool_call=(step.get("kind") == "tool"),
                seq=seq,
            ).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)
        else:
            payload = json_chat_body(
                text=step.get("text"),
                tool_call=(step.get("kind") == "tool"),
                seq=seq,
            ).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)


def setup_env(port):
    tmp = tempfile.mkdtemp(prefix="pico-ac-e2e-")
    home = os.path.join(tmp, "home")
    ws = os.path.join(tmp, "ws")
    os.makedirs(home, exist_ok=True)
    os.makedirs(ws, exist_ok=True)
    ai_cfg = {
        "providers": [{
            "id": "mock",
            "name": "Mock",
            "driver": "openai",
            "api_key": "sk-mock",
            "base_url": f"http://127.0.0.1:{port}/v1",
            "models": ["mock-model"],
        }],
        "default_provider": "mock",
        "default_model": "mock-model",
    }
    ai_path = os.path.join(home, "ai.json")
    with open(ai_path, "w", encoding="utf-8") as f:
        json.dump(ai_cfg, f)
    with open(os.path.join(home, "config.json"), "w", encoding="utf-8") as f:
        json.dump({"provider": "mock", "model": "mock-model"}, f)
    env = dict(os.environ)
    env["PICO_AGENT_HOME"] = home
    env["HOME"] = home
    env["PICO_AGENT_AI_ALLOW_LOCAL"] = "1"
    env["NO_COLOR"] = "1"
    env["TERM"] = "xterm-256color"
    return tmp, home, ws, ai_path, env


def run_cli_exec(ws, ai_path, env, extra_args, prompt="do work"):
    cmd = [
        BIN, "exec", "-C", ws, "--config", ai_path,
        "--skip-git-repo-check", "-s", "read-only", "-a", "never",
    ] + extra_args + [prompt]
    return subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=30)


def parse_ndjson(text):
    out = []
    for line in text.splitlines():
        line = line.strip()
        if not line:
            continue
        out.append(json.loads(line))
    return out


def test_cli_cases(ws, ai_path, env):
    # 1. exec --json happy path
    STATE.reset([
        {"kind": "tool"},
        {"kind": "text", "text": "CHECKPOINT_SUMMARY_SECRET_MARKER"},
        {"kind": "text", "text": "CLI_SEG2_FINAL"},
    ])
    p = run_cli_exec(ws, ai_path, env, [
        "--json", "-c", "auto_continue=true", "-c", "max_segments=2", "--max-turns", "1",
    ])
    assert p.returncode == 0, f"exec --json failed: {p.stderr}\n{p.stdout}"
    events = parse_ndjson(p.stdout)
    segs = [e for e in events if e.get("type") == "turn.segment"]
    dones = [e for e in events if e.get("type") == "done"]
    assert len(segs) == 1, f"expected 1 turn.segment, got {segs}"
    s0 = segs[0]
    assert s0["segment"] == 1 and s0["max_segments"] == 2 and s0["next_segment"] == 2
    assert s0["segment_iterations"] == 1 and s0["total_iterations"] == 1
    assert len(dones) == 1
    d0 = dones[0]
    assert d0["segments_used"] == 2 and d0["max_segments"] == 2
    assert d0["budget_reason"] == "" and d0["finish_reason"] == "stop"
    assert "CHECKPOINT_SUMMARY_SECRET_MARKER" not in p.stdout
    assert "CLI_SEG2_FINAL" in p.stdout
    assert STATE.reqs[1]["tool_count"] == 0 and "[System checkpoint]" in STATE.reqs[1]["raw"]
    assert "[System continuation]" in STATE.reqs[2]["raw"]
    print("[PASS] CLI exec --json happy path")

    # 2. human exec
    STATE.reset([
        {"kind": "tool"},
        {"kind": "text", "text": "CHECKPOINT_SUMMARY_SECRET_MARKER"},
        {"kind": "text", "text": "HUMAN_SEG2_FINAL"},
    ])
    p = run_cli_exec(ws, ai_path, env, [
        "-c", "auto_continue=true", "-c", "max_segments=2", "--max-turns", "1",
    ])
    assert p.returncode == 0, f"human exec failed: {p.stderr}"
    assert "[segment 1/2] checkpoint saved — continuing..." in p.stderr
    assert "HUMAN_SEG2_FINAL" in p.stdout
    assert "CHECKPOINT_SUMMARY_SECRET_MARKER" not in p.stdout
    assert "CHECKPOINT_SUMMARY_SECRET_MARKER" not in p.stderr
    print("[PASS] CLI human exec")

    # 3. max_segments=1
    STATE.reset([
        {"kind": "tool"},
        {"kind": "text", "text": "CLI_WRAP_MAX_SEG"},
    ])
    p = run_cli_exec(ws, ai_path, env, [
        "--json", "-c", "auto_continue=true", "-c", "max_segments=1", "--max-turns", "1",
    ])
    assert p.returncode == 0
    events = parse_ndjson(p.stdout)
    assert not [e for e in events if e.get("type") == "turn.segment"]
    d0 = [e for e in events if e.get("type") == "done"][0]
    assert d0["finish_reason"] == "budget" and d0["budget_reason"] == "max_segments"
    assert "CLI_WRAP_MAX_SEG" in p.stdout
    print("[PASS] CLI max_segments=1")

    # 4. disabled/default
    STATE.reset([
        {"kind": "tool"},
        {"kind": "text", "text": "CLI_LEGACY_WRAP"},
    ])
    p = run_cli_exec(ws, ai_path, env, ["--json", "--max-turns", "1"])
    assert p.returncode == 0
    events = parse_ndjson(p.stdout)
    assert not [e for e in events if e.get("type") == "turn.segment"]
    d0 = [e for e in events if e.get("type") == "done"][0]
    assert d0["finish_reason"] == "budget" and d0["budget_reason"] == "max_turns"
    assert d0["max_segments"] == 1
    print("[PASS] CLI disabled/default")

    # 5. Codex --experimental-json
    STATE.reset([
        {"kind": "tool"},
        {"kind": "text", "text": "CHECKPOINT_SUMMARY_SECRET_MARKER"},
        {"kind": "text", "text": "CODEX_FINAL"},
    ])
    p = run_cli_exec(ws, ai_path, env, [
        "--experimental-json", "-c", "auto_continue=true", "-c", "max_segments=2", "--max-turns", "1",
    ])
    assert p.returncode == 0
    events = parse_ndjson(p.stdout)
    assert not [e for e in events if e.get("type") == "turn.segment"]
    assert any(e.get("type") == "turn.completed" for e in events)
    assert "CHECKPOINT_SUMMARY_SECRET_MARKER" not in p.stdout
    print("[PASS] CLI Codex --experimental-json unchanged")


def run_pty_tui(ws, ai_path, env, extra_args, wait_marker):
    master, slave = pty.openpty()
    cmd = [
        BIN, "cli", "-C", ws, "--config", ai_path,
        "--skip-git-repo-check", "-s", "read-only", "-a", "never",
        "--no-alt-screen", "--ephemeral",
    ] + extra_args
    proc = subprocess.Popen(cmd, stdin=slave, stdout=slave, stderr=slave, env=env, close_fds=True)
    os.close(slave)
    chunks = []
    sent_prompt = False
    sent_exit = False
    deadline = time.time() + 20.0
    try:
        while time.time() < deadline:
            r, _, _ = select.select([master], [], [], 0.2)
            if r:
                try:
                    data = os.read(master, 8192)
                    if not data:
                        break
                    chunks.append(data)
                except OSError:
                    break
            clean = ANSI_RE.sub("", b"".join(chunks).decode("utf-8", errors="replace"))
            if not sent_prompt and (">" in clean or "pico-agent" in clean):
                time.sleep(0.25)
                os.write(master, b"run task\r")
                sent_prompt = True
            if sent_prompt and not sent_exit and wait_marker in clean:
                time.sleep(0.15)
                os.write(master, b"/exit\r")
                sent_exit = True
            if proc.poll() is not None:
                break
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
    finally:
        os.close(master)
    return ANSI_RE.sub("", b"".join(chunks).decode("utf-8", errors="replace"))


def test_tui_cases(ws, ai_path, env):
    # 1. TUI happy path
    STATE.reset([
        {"kind": "tool"},
        {"kind": "text", "text": "CHECKPOINT_SUMMARY_SECRET_MARKER"},
        {"kind": "text", "text": "TUI_SEG2_FINAL"},
    ])
    out = run_pty_tui(ws, ai_path, env, [
        "-c", "auto_continue=true", "-c", "max_segments=2", "--max-turns", "1",
    ], "TUI_SEG2_FINAL")
    assert "Segment 1/2 completed" in out, f"missing segment progress in TUI:\n{out[-1200:]}"
    assert "TUI_SEG2_FINAL" in out
    assert "CHECKPOINT_SUMMARY_SECRET_MARKER" not in out
    print("[PASS] TUI happy path")

    # 2. TUI max_segments=1
    STATE.reset([
        {"kind": "tool"},
        {"kind": "text", "text": "TUI_MAX_SEG_WRAP"},
    ])
    out = run_pty_tui(ws, ai_path, env, [
        "-c", "auto_continue=true", "-c", "max_segments=1", "--max-turns", "1",
    ], "Segment limit reached")
    assert "Segment limit reached" in out, f"missing segment limit in TUI:\n{out[-1200:]}"
    assert "Send 'continue'" in out
    assert "raise max_turns" not in out
    print("[PASS] TUI max_segments=1")

    # 3. TUI disabled/default
    STATE.reset([
        {"kind": "tool"},
        {"kind": "text", "text": "TUI_LEGACY_WRAP"},
    ])
    out = run_pty_tui(ws, ai_path, env, ["--max-turns", "1"], "Turn limit reached")
    assert "Turn limit reached" in out, f"missing legacy turn limit in TUI:\n{out[-1200:]}"
    assert "adjust max_turns" in out
    assert "Segment 1/" not in out
    print("[PASS] TUI disabled/default")


class RpcReader:
    def __init__(self, proc):
        self.proc = proc
        self.fd = proc.stdout.fileno()
        self.buf = b""

    def read_until(self, pred, timeout=15.0):
        msgs = []
        deadline = time.time() + timeout
        while time.time() < deadline:
            while b"\n" in self.buf:
                line, self.buf = self.buf.split(b"\n", 1)
                text = line.decode("utf-8", errors="replace").strip()
                if not text:
                    continue
                msg = json.loads(text)
                msgs.append(msg)
                if pred(msg):
                    return msgs
            rem = max(0.05, min(0.2, deadline - time.time()))
            r, _, _ = select.select([self.fd], [], [], rem)
            if not r:
                if self.proc.poll() is not None and b"\n" not in self.buf:
                    break
                continue
            chunk = os.read(self.fd, 65536)
            if not chunk:
                break
            self.buf += chunk
        raise AssertionError(f"timeout waiting for RPC message; got {msgs[-10:]}")


def rpc_send(proc, obj):
    proc.stdin.write((json.dumps(obj) + "\n").encode("utf-8"))
    proc.stdin.flush()


def test_app_server_cases(ws, ai_path, env):
    # Reset user config with max_turns=1
    with open(os.path.join(env["PICO_AGENT_HOME"], "config.json"), "w", encoding="utf-8") as f:
        json.dump({"provider": "mock", "model": "mock-model", "max_turns": 1}, f)
    cmd = [BIN, "app-server", "-C", ws, "--config", ai_path]
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, env=env, bufsize=0)
    reader = RpcReader(proc)
    rpc_read_until = lambda _p, pred, timeout=15.0: reader.read_until(pred, timeout=timeout)
    try:
        rpc_send(proc, {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})
        rpc_read_until(proc, lambda m: m.get("id") == 1)

        # config/read exposes 5 keys in both top-level and res.config
        rpc_send(proc, {"jsonrpc": "2.0", "id": 2, "method": "config/read", "params": {}})
        msgs = rpc_read_until(proc, lambda m: m.get("id") == 2)
        res = msgs[-1]["result"]
        for obj in (res, res["config"]):
            assert obj["auto_continue"] is False
            assert obj["max_segments"] == 10
            assert obj["task_timeout_sec"] == 0
            assert obj["task_token_budget"] == 0
            assert obj["task_cost_budget_usd"] == 0

        # config/update rejects invalid atomically (-32602)
        rpc_send(proc, {"jsonrpc": "2.0", "id": 3, "method": "config/update",
                        "params": {"auto_continue": True, "max_segments": 101}})
        err = rpc_read_until(proc, lambda m: m.get("id") == 3)[-1]
        assert err["error"]["code"] == -32602
        rpc_send(proc, {"jsonrpc": "2.0", "id": 4, "method": "config/read", "params": {}})
        assert rpc_read_until(proc, lambda m: m.get("id") == 4)[-1]["result"]["auto_continue"] is False

        # config/update valid
        rpc_send(proc, {"jsonrpc": "2.0", "id": 5, "method": "config/update",
                        "params": {"auto_continue": True, "max_segments": 2}})
        assert "result" in rpc_read_until(proc, lambda m: m.get("id") == 5)[-1]

        # config/value/write invalid (-32602) & valid (7)
        rpc_send(proc, {"jsonrpc": "2.0", "id": 6, "method": "config/value/write",
                        "params": {"keyPath": "max_segments", "mergeStrategy": "replace", "value": 101}})
        assert rpc_read_until(proc, lambda m: m.get("id") == 6)[-1]["error"]["code"] == -32602
        rpc_send(proc, {"jsonrpc": "2.0", "id": 7, "method": "config/value/write",
                        "params": {"keyPath": "max_segments", "mergeStrategy": "replace", "value": 7}})
        assert "result" in rpc_read_until(proc, lambda m: m.get("id") == 7)[-1]
        rpc_send(proc, {"jsonrpc": "2.0", "id": 8, "method": "config/read", "params": {}})
        assert rpc_read_until(proc, lambda m: m.get("id") == 8)[-1]["result"]["max_segments"] == 7

        # Reset to max_segments=2 and verify turn/segment + in-flight snapshot
        rpc_send(proc, {"jsonrpc": "2.0", "id": 9, "method": "config/update",
                        "params": {"auto_continue": True, "max_segments": 2}})
        rpc_read_until(proc, lambda m: m.get("id") == 9)

        STATE.reset([
            {"kind": "tool", "delay_ms": 200},
            {"kind": "text", "text": "CHECKPOINT_SUMMARY_SECRET_MARKER"},
            {"kind": "text", "text": "ASRV_SEG2_FINAL"},
        ])
        rpc_send(proc, {"jsonrpc": "2.0", "id": 10, "method": "turn/start",
                        "params": {"prompt": "do app work", "sandbox_mode": "read-only"}})
        rpc_read_until(proc, lambda m: m.get("id") == 10)
        # Mutate max_segments mid-turn; running turn must keep snapshot value (2)
        rpc_send(proc, {"jsonrpc": "2.0", "id": 11, "method": "config/update",
                        "params": {"max_segments": 99}})
        rpc_read_until(proc, lambda m: m.get("id") == 11)
        tmsgs = rpc_read_until(proc, lambda m: m.get("method") == "turn/done", timeout=20.0)
        segs = [m["params"] for m in tmsgs if m.get("method") == "turn/segment"]
        deltas = "".join(m["params"].get("content", "") for m in tmsgs if m.get("method") == "turn/delta")
        done = [m["params"] for m in tmsgs if m.get("method") == "turn/done"][-1]
        assert len(segs) == 1, f"expected 1 turn/segment, got {segs}"
        s0 = segs[0]
        for k in ("session_id", "segment", "max_segments", "next_segment",
                  "segment_iterations", "iterations", "total_tokens", "elapsed_ms"):
            assert k in s0, f"missing {k} in {s0}"
        assert s0["segment"] == 1 and s0["max_segments"] == 2 and s0["next_segment"] == 2
        assert done["segments_used"] == 2 and done["max_segments"] == 2 and done["budget_reason"] == ""
        assert "CHECKPOINT_SUMMARY_SECRET_MARKER" not in deltas
        assert "ASRV_SEG2_FINAL" in deltas
        print("[PASS] app-server happy path + config validation + in-flight snapshot")

        # auto_continue=false emits no turn/segment
        rpc_send(proc, {"jsonrpc": "2.0", "id": 12, "method": "config/update",
                        "params": {"auto_continue": False, "max_segments": 5}})
        rpc_read_until(proc, lambda m: m.get("id") == 12)
        STATE.reset([
            {"kind": "tool"},
            {"kind": "text", "text": "ASRV_LEGACY_WRAP"},
        ])
        rpc_send(proc, {"jsonrpc": "2.0", "id": 13, "method": "turn/start",
                        "params": {"prompt": "legacy work", "sandbox_mode": "read-only"}})
        rpc_read_until(proc, lambda m: m.get("id") == 13)
        tmsgs = rpc_read_until(proc, lambda m: m.get("method") == "turn/done", timeout=20.0)
        assert not [m for m in tmsgs if m.get("method") == "turn/segment"]
        done = [m["params"] for m in tmsgs if m.get("method") == "turn/done"][-1]
        assert done["max_segments"] == 1 and done["budget_reason"] == "max_turns"
        print("[PASS] app-server auto_continue=false parity")
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()


def main():
    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()
    tmp, home, ws, ai_path, env = setup_env(port)
    try:
        test_cli_cases(ws, ai_path, env)
        test_tui_cases(ws, ai_path, env)
        test_app_server_cases(ws, ai_path, env)
        print("PASS verify_auto_continue_e2e.py (CLI + TUI + app-server)")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
        srv.shutdown()
        srv.server_close()


if __name__ == "__main__":
    main()
