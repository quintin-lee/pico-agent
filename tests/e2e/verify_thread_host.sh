#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

echo "[1/2] Running thread_host unit test..."
./scripts/vibe.sh unit --no-build thread_host

echo "[2/2] Running app-server --thread-host E2E protocol suite..."
python3 - "$ROOT" <<'PY'
import base64
import json
import os
import signal
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

root = sys.argv[1]
bin_path = os.path.join(root, "build", "pico-agent")

PNG_1X1 = base64.b64decode(
    "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+X2ZkAAAAASUVORK5CYII="
)

received_reqs = []
req_lock = threading.Lock()
slow_mode = {"delay": 0.0}


class MockOpenAIHandler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        return

    def do_POST(self):
        ln = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(ln).decode("utf-8", errors="replace")
        try:
            payload = json.loads(body)
        except Exception:
            payload = {}
        with req_lock:
            received_reqs.append(payload)

        delay = slow_mode["delay"]
        if delay > 0:
            time.sleep(delay)

        reply = f"mock-ok-effort={payload.get('reasoning_effort', '')}"
        if payload.get("stream"):
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            chunks = [
                {"id": "c1", "object": "chat.completion.chunk", "choices": [{"index": 0, "delta": {"role": "assistant", "content": reply}, "finish_reason": None}]},
                {"id": "c1", "object": "chat.completion.chunk", "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}], "usage": {"prompt_tokens": 5, "completion_tokens": 3, "total_tokens": 8}},
            ]
            for ch in chunks:
                self.wfile.write(f"data: {json.dumps(ch)}\n\n".encode("utf-8"))
                self.wfile.flush()
            self.wfile.write(b"data: [DONE]\n\n")
            self.wfile.flush()
        else:
            out = json.dumps({
                "id": "r1",
                "object": "chat.completion",
                "choices": [{"index": 0, "message": {"role": "assistant", "content": reply}, "finish_reason": "stop"}],
                "usage": {"prompt_tokens": 5, "completion_tokens": 3, "total_tokens": 8},
            }).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(out)))
            self.end_headers()
            self.wfile.write(out)


class HostClient:
    def __init__(self, env, extra_args=None):
        args = [bin_path, "app-server", "--thread-host", "--stdio"] + (extra_args or [])
        self.proc = subprocess.Popen(
            args,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=env,
        )
        self.seq = 0
        self.notifs = []
        self.responses = {}
        self.lock = threading.Lock()
        self.cv = threading.Condition(self.lock)
        self.eof = False
        self.reader = threading.Thread(target=self._read_loop, daemon=True)
        self.reader.start()

    def _read_loop(self):
        for line in self.proc.stdout:
            line = line.strip()
            if not line:
                continue
            try:
                msg = json.loads(line)
            except Exception:
                continue
            with self.cv:
                if "id" in msg and ("result" in msg or "error" in msg):
                    self.responses[msg["id"]] = msg
                elif "method" in msg:
                    self.notifs.append(msg)
                self.cv.notify_all()
        with self.cv:
            self.eof = True
            self.cv.notify_all()

    def rpc(self, method, params=None, timeout=15.0):
        with self.cv:
            self.seq += 1
            rid = self.seq
        payload = {"jsonrpc": "2.0", "id": rid, "method": method, "params": params or {}}
        self.proc.stdin.write(json.dumps(payload) + "\n")
        self.proc.stdin.flush()
        deadline = time.monotonic() + timeout
        with self.cv:
            while rid not in self.responses and not self.eof:
                rem = deadline - time.monotonic()
                if rem <= 0:
                    raise AssertionError(f"timeout waiting for RPC {method}")
                self.cv.wait(rem)
            assert rid in self.responses, f"EOF waiting for RPC {method}"
            return self.responses.pop(rid)

    def rpc_ok(self, method, params=None, timeout=15.0):
        msg = self.rpc(method, params, timeout=timeout)
        assert "result" in msg, f"expected result for {method}, got {msg}"
        return msg["result"]

    def rpc_err(self, method, params=None, expected_code=None, timeout=15.0):
        msg = self.rpc(method, params, timeout=timeout)
        assert "error" in msg, f"expected error for {method}, got {msg}"
        if expected_code is not None:
            assert msg["error"]["code"] == expected_code, f"expected {expected_code}, got {msg}"
        return msg["error"]

    def wait_notif(self, predicate, timeout=15.0):
        deadline = time.monotonic() + timeout
        with self.cv:
            while True:
                for n in self.notifs:
                    if predicate(n):
                        return n
                if self.eof:
                    raise AssertionError(f"EOF waiting for notification; seen={self.notifs[-5:]}")
                rem = deadline - time.monotonic()
                if rem <= 0:
                    raise AssertionError(f"timeout waiting for notification; seen={self.notifs[-5:]}")
                self.cv.wait(rem)

    def close(self):
        try:
            self.rpc("shutdown", {}, timeout=8.0)
        except Exception:
            pass
        try:
            self.proc.wait(timeout=8.0)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()


def make_env(home_dir, cfg_path, extra=None):
    env = os.environ.copy()
    env.pop("PICO_AGENT_SESSION_DIR", None)
    env.pop("CODEX_REQUIREMENTS_FILE", None)
    env.pop("PICO_AGENT_REQUIREMENTS_FILE", None)
    env["PICO_AGENT_HOME"] = home_dir
    env["AI_API_KEY"] = "sk-test-mock"
    env["PICO_AGENT_CONFIG"] = cfg_path
    if extra:
        env.update(extra)
    return env


def child_worker_pids(parent_pid):
    try:
        out = subprocess.check_output(["pgrep", "-P", str(parent_pid)], text=True).strip()
        return [int(x) for x in out.splitlines() if x.strip()]
    except subprocess.CalledProcessError:
        return []


httpd = ThreadingHTTPServer(("127.0.0.1", 0), MockOpenAIHandler)
port = httpd.server_address[1]
srv_th = threading.Thread(target=httpd.serve_forever, daemon=True)
srv_th.start()

try:
    with tempfile.TemporaryDirectory(prefix="pico-th-e2e-") as td:
        home = os.path.join(td, "home")
        p1 = os.path.join(td, "repo1")
        p2 = os.path.join(td, "repo2")
        os.makedirs(home, exist_ok=True)
        os.makedirs(p1, exist_ok=True)
        os.makedirs(p2, exist_ok=True)
        for repo in (p1, p2):
            subprocess.run(["git", "init", "-q", repo], check=True)
        ext_img = os.path.join(td, "outside.png")
        with open(ext_img, "wb") as f:
            f.write(PNG_1X1)

        cfg_path = os.path.join(td, "ai.json")
        with open(cfg_path, "w", encoding="utf-8") as f:
            json.dump({
                "default_provider": "mock",
                "default_model": "mock-model",
                "providers": [{
                    "id": "mock",
                    "name": "Mock",
                    "driver": "openai",
                    "base_url": f"http://127.0.0.1:{port}/v1",
                    "api_key": "sk-test-mock",
                    "models": ["mock-model"],
                }]
            }, f)

        base_env = make_env(home, cfg_path)

        # 1. Invalid PICO_AGENT_THREAD_HOST_IDLE_MS fails cleanly
        for bad_val in ("abc", "0", "-5"):
            bad_env = make_env(home, cfg_path, {"PICO_AGENT_THREAD_HOST_IDLE_MS": bad_val})
            r = subprocess.run([bin_path, "app-server", "--thread-host", "--stdio"],
                               input="", text=True, capture_output=True, env=bad_env, timeout=5)
            assert r.returncode != 0, f"expected non-zero exit for IDLE_MS={bad_val}"

        # 2. Initialize, hostInfo, project CRUD, PICO_AGENT_HOME-only colocation
        host = HostClient(base_env, ["--config", cfg_path])
        init_res = host.rpc_ok("initialize")
        assert init_res["server"] == "pico-agent-thread-host"
        info = host.rpc_ok("workspace/hostInfo")
        assert info["home"] == home
        assert isinstance(info["catalogWarnings"], list)

        pr1 = host.rpc_ok("workspace/project/add", {"path": p1, "name": "Alpha"})["project"]
        pr2 = host.rpc_ok("workspace/project/add", {"path": p2, "name": "Beta"})["project"]
        assert pr1["path"] == os.path.realpath(p1)
        pr1_r = host.rpc_ok("workspace/project/rename", {"projectId": pr1["id"], "name": "Alpha2"})["project"]
        assert pr1_r["name"] == "Alpha2"
        host.rpc_ok("workspace/project/touch", {"projectId": pr1["id"]})

        # Non-local connectionId rejected
        host.rpc_err("workspace/threadMeta/get", {"connectionId": "remote-serve", "threadId": "abc"}, -32602)
        host.rpc_err("workspace/threadMeta/set", {"connectionId": "remote-serve", "threadId": "abc", "pinned": True}, -32602)

        # 3. Thread start / list / sections / read
        t1 = host.rpc_ok("thread/start", {"projectId": pr1["id"]})["thread"]
        t2 = host.rpc_ok("thread/start", {"projectId": pr2["id"], "title": "Beta Task"})["thread"]
        tid1 = t1["ref"]["threadId"]
        tid2 = t2["ref"]["threadId"]
        assert t1["title"] == "New thread"

        sec = host.rpc_ok("threadSection/create", {"name": "Important"})["section"]
        host.rpc_ok("thread/section/move", {"threadId": tid1, "sectionId": sec["id"]})
        sess_dir = os.path.join(home, "sessions")
        # SQLite store is authoritative: session metadata lives in home/sessions.db,
        # only the .ext.json sidecar remains on disk.
        db_path = os.path.join(home, "sessions.db")
        assert os.path.isfile(db_path)
        assert os.path.isfile(os.path.join(sess_dir, f"{tid1}.ext.json"))

        lst = host.rpc_ok("thread/list", {"limit": 1})
        assert len(lst["data"]) == 1 and lst["nextCursor"] is not None
        lst2 = host.rpc_ok("thread/list", {"limit": 5, "cursor": lst["nextCursor"]})
        assert len(lst2["data"]) == 1
        assert lst2["data"][0]["ref"]["threadId"] != lst["data"][0]["ref"]["threadId"]

        # 4. Resume + rename with loaded worker + turn param validation
        res1 = host.rpc_ok("thread/resume", {"threadId": tid1})
        assert "contextWindow" in res1 and "contextTokens" in res1
        host.rpc_ok("thread/name/set", {"threadId": tid1, "name": "Renamed Live"})

        host.rpc_err("turn/start", {"threadId": tid1, "input": [{"type": "text", "text": "hi"}], "personality": "bogus"}, -32602)
        host.rpc_err("turn/start", {"threadId": tid1, "input": [{"type": "text", "text": "hi"}], "webSearch": "yes"}, -32602)
        host.rpc_err("turn/start", {"threadId": tid1, "input": []}, -32602)
        host.rpc_err("turn/start", {"threadId": tid1, "input": [{"type": "localImage", "path": "/nonexistent/x.png"}]}, -32602)
        too_many = [{"type": "localImage", "path": ext_img} for _ in range(10)]
        host.rpc_err("turn/start", {"threadId": tid1, "input": too_many}, -32602)

        # Turn with reasoningEffort translation, personality, webSearch, and renamed title preservation
        ts1 = host.rpc_ok("turn/start", {
            "threadId": tid1,
            "input": [{"type": "text", "text": "hello"}],
            "reasoningEffort": "high",
            "personality": "terse",
            "webSearch": False,
        })
        assert ts1["threadId"] == tid1 and ts1["turnId"].startswith("turn_")
        host.wait_notif(lambda n: n["method"] == "turn/done" and n["params"].get("threadId") == tid1, timeout=15.0)
        with req_lock:
            assert any(r.get("reasoning_effort") == "high" for r in received_reqs), received_reqs

        # Image-only turn with external regular file accepted
        host.rpc_ok("turn/start", {"threadId": tid1, "input": [{"type": "localImage", "path": ext_img}]})
        host.wait_notif(lambda n: n["method"] == "turn/done" and n["params"].get("threadId") == tid1 and
                        len([x for x in host.notifs if x["method"] == "turn/done" and x["params"].get("threadId") == tid1]) >= 2,
                        timeout=15.0)

        # Title survived turn saves!
        rd1 = host.rpc_ok("thread/read", {"threadId": tid1, "includeTurns": True})
        assert rd1["thread"]["title"] == "Renamed Live", rd1["thread"]
        assert isinstance(rd1["turns"], list) and len(rd1["turns"]) >= 2

        # 5. Concurrent turns across projects + mid-turn delete -32001 + selective cancel
        slow_mode["delay"] = 1.5
        host.rpc_ok("turn/start", {"threadId": tid1, "input": [{"type": "text", "text": "slow-1"}]})
        host.rpc_ok("turn/start", {"threadId": tid2, "input": [{"type": "text", "text": "slow-2"}]})
        host.rpc_err("thread/delete", {"threadId": tid1}, -32001)
        host.rpc_ok("turn/interrupt", {"threadId": tid1})
        # wait for both to finish
        deadline = time.monotonic() + 15.0
        while time.monotonic() < deadline:
            d1 = len([x for x in host.notifs if x["method"] == "turn/done" and x["params"].get("threadId") == tid1])
            d2 = len([x for x in host.notifs if x["method"] == "turn/done" and x["params"].get("threadId") == tid2])
            if d1 >= 3 and d2 >= 1:
                break
            time.sleep(0.1)
        slow_mode["delay"] = 0.0

        # 6. Fork stops loaded worker first, copies history, sets forkedFrom
        fk = host.rpc_ok("thread/fork", {"threadId": tid1, "name": "Forked Copy"})["thread"]
        assert fk["forkedFrom"] == tid1 and fk["title"] == "Forked Copy"

        # 7. Archive / unarchive + Delete cleans .json, .ext.json, .rollout.jsonl, .json.lock
        host.rpc_ok("thread/archive", {"threadId": fk["ref"]["threadId"]})
        arch_list = host.rpc_ok("thread/list", {"archived": True})["data"]
        assert any(t["ref"]["threadId"] == fk["ref"]["threadId"] for t in arch_list)
        host.rpc_ok("thread/unarchive", {"threadId": fk["ref"]["threadId"]})

        host.rpc_ok("thread/delete", {"threadId": tid1})
        # Delete removes the DB row (messages cascade) and cleans aux files;
        # no primary <id>.json is ever written under the SQLite store.
        for suf in (".json", ".ext.json", ".rollout.jsonl", ".json.lock"):
            assert not os.path.exists(os.path.join(sess_dir, f"{tid1}{suf}")), f"{suf} leaked!"
        import sqlite3
        con = sqlite3.connect(db_path)
        assert con.execute("SELECT 1 FROM cli_sessions WHERE id = ?", (tid1,)).fetchone() is None
        con.close()

        # 8. SIGKILL worker recovery
        host.rpc_ok("thread/resume", {"threadId": tid2})
        wpids = child_worker_pids(host.proc.pid)
        assert len(wpids) >= 1
        for wp in wpids:
            os.kill(wp, signal.SIGKILL)
        time.sleep(0.4)
        # Host stays alive and can spawn a fresh worker
        host.rpc_ok("turn/start", {"threadId": tid2, "input": [{"type": "text", "text": "after-kill"}]})
        host.wait_notif(lambda n: n["method"] == "turn/done" and n["params"].get("threadId") == tid2 and
                        len([x for x in host.notifs if x["method"] == "turn/done" and x["params"].get("threadId") == tid2]) >= 2,
                        timeout=15.0)
        host.close()

        # 9. Policy hardening across restart with requirements.toml
        req_path = os.path.join(td, "requirements.toml")
        with open(req_path, "w", encoding="utf-8") as f:
            f.write('allowed_approval_policies = ["untrusted", "on-request"]\n')
            f.write('allowed_sandbox_modes = ["read-only"]\n')
        # Persist the tightened approval policy through the SQLite catalog
        # (the host is closed at this point, so there is no lock contention;
        # thread_entries.json is no longer written under the store).
        con = sqlite3.connect(db_path)
        con.execute(
            "UPDATE cli_catalog_entries SET has_approval = 1, approval = 'never' "
            "WHERE connection_id = 'local' AND thread_id = ?", (tid2,))
        con.commit()
        con.close()

        req_env = make_env(home, cfg_path, {"PICO_AGENT_REQUIREMENTS_FILE": req_path})
        host2 = HostClient(req_env, ["--config", cfg_path])
        info2 = host2.rpc_ok("workspace/hostInfo")
        assert any("clamped" in w for w in info2["catalogWarnings"]), info2["catalogWarnings"]
        # Relaxation rejected -32602
        host2.rpc_err("workspace/threadMeta/set", {
            "connectionId": "local", "threadId": tid2, "approvalPolicy": "never"
        }, -32602)
        # Resuming thread clamps CLI flags so worker never exits(1)
        host2.rpc_ok("thread/resume", {"threadId": tid2})
        host2.close()

        # 10. Idle eviction
        idle_env = make_env(home, cfg_path, {"PICO_AGENT_THREAD_HOST_IDLE_MS": "400"})
        host3 = HostClient(idle_env, ["--config", cfg_path])
        host3.rpc_ok("thread/resume", {"threadId": tid2})
        assert len(child_worker_pids(host3.proc.pid)) >= 1
        deadline = time.monotonic() + 5.0
        while time.monotonic() < deadline:
            if len(child_worker_pids(host3.proc.pid)) == 0:
                break
            time.sleep(0.1)
        assert len(child_worker_pids(host3.proc.pid)) == 0, "idle worker was not evicted"
        # Session survived across processes via the SQLite store.
        con = sqlite3.connect(db_path)
        assert con.execute("SELECT 1 FROM cli_sessions WHERE id = ?", (tid2,)).fetchone() is not None
        con.close()
        host3.close()

        # 11. Worker-exit teardown race: a worker killed just before an
        # idle-eviction stop must not trip the double-teardown path in the
        # reader thread (regression: pthread_detach vs pthread_join race and
        # ref_count underflow). Alternate kill-before-stop cycles under a
        # short idle timeout; the host must survive every cycle without
        # crashing or leaking workers.
        race_env = make_env(home, cfg_path, {"PICO_AGENT_THREAD_HOST_IDLE_MS": "300"})
        for cycle in range(6):
            host4 = HostClient(race_env, ["--config", cfg_path])
            host4.rpc_ok("thread/resume", {"threadId": tid2})
            wpids = child_worker_pids(host4.proc.pid)
            assert len(wpids) >= 1, f"cycle {cycle}: no worker spawned"
            for wp in wpids:
                # SIGSTOP first so the kill lands while the host may be
                # concurrently stopping the same worker (idle eviction).
                try:
                    os.kill(wp, signal.SIGSTOP)
                    os.kill(wp, signal.SIGKILL)
                except ProcessLookupError:
                    pass
            deadline = time.monotonic() + 5.0
            while time.monotonic() < deadline:
                if len(child_worker_pids(host4.proc.pid)) == 0:
                    break
                time.sleep(0.1)
            assert child_worker_pids(host4.proc.pid) == [], f"cycle {cycle}: worker leaked"
            assert host4.proc.poll() is None, f"cycle {cycle}: host died during teardown race"
            host4.close()

        # Host still functional after all race cycles.
        host5 = HostClient(make_env(home, cfg_path, {"PICO_AGENT_THREAD_HOST_IDLE_MS": "60000"}),
                           ["--config", cfg_path])
        host5.rpc_ok("thread/resume", {"threadId": tid2})
        host5.close()
finally:
    httpd.shutdown()
    httpd.server_close()

print("PASS verify_thread_host E2E")
PY