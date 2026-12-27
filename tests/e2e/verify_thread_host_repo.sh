#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

echo "Running app-server --thread-host Phase 2 repository workflow E2E suite..."
python3 - "$ROOT" <<'PY'
import json
import os
import stat
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

root = sys.argv[1]
bin_path = os.path.join(root, "build", "pico-agent")

turn_state = {"calls": 0, "edit_file": "", "edit_old": "", "edit_new": ""}


class MockOpenAIHandler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        return

    def do_POST(self):
        ln = int(self.headers.get("Content-Length", "0"))
        body = json.loads(self.rfile.read(ln).decode("utf-8", errors="replace"))
        turn_state["calls"] += 1
        msgs = body.get("messages", [])
        last_role = msgs[-1].get("role") if msgs else ""

        if turn_state["edit_file"] and last_role == "user":
            args = json.dumps({
                "path": turn_state["edit_file"],
                "old_text": turn_state["edit_old"],
                "new_text": turn_state["edit_new"],
            })
            payload = {
                "id": "r_tc",
                "object": "chat.completion",
                "choices": [{
                    "index": 0,
                    "message": {
                        "role": "assistant",
                        "content": None,
                        "tool_calls": [{
                            "id": "call_edit_1",
                            "type": "function",
                            "function": {"name": "apply_patch", "arguments": args},
                        }],
                    },
                    "finish_reason": "tool_calls",
                }],
                "usage": {"prompt_tokens": 5, "completion_tokens": 5, "total_tokens": 10},
            }
        else:
            payload = {
                "id": "r_done",
                "object": "chat.completion",
                "choices": [{
                    "index": 0,
                    "message": {"role": "assistant", "content": "edit-done"},
                    "finish_reason": "stop",
                }],
                "usage": {"prompt_tokens": 5, "completion_tokens": 3, "total_tokens": 8},
            }

        if body.get("stream"):
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            msg = payload["choices"][0]["message"]
            delta = {}
            if msg.get("tool_calls"):
                tc = msg["tool_calls"][0]
                delta = {
                    "role": "assistant",
                    "tool_calls": [{
                        "index": 0,
                        "id": tc["id"],
                        "type": "function",
                        "function": tc["function"],
                    }],
                }
            else:
                delta = {"role": "assistant", "content": msg.get("content", "")}
            fr = payload["choices"][0]["finish_reason"]
            for ch in (
                {"id": "c1", "object": "chat.completion.chunk", "choices": [{"index": 0, "delta": delta, "finish_reason": None}]},
                {"id": "c1", "object": "chat.completion.chunk", "choices": [{"index": 0, "delta": {}, "finish_reason": fr}], "usage": payload["usage"]},
            ):
                self.wfile.write(f"data: {json.dumps(ch)}\n\n".encode("utf-8"))
                self.wfile.flush()
            self.wfile.write(b"data: [DONE]\n\n")
            self.wfile.flush()
        else:
            raw = json.dumps(payload).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)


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
        self.cv = threading.Condition()
        self.eof = False
        threading.Thread(target=self._read_loop, daemon=True).start()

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
        req = {"jsonrpc": "2.0", "id": rid, "method": method, "params": params or {}}
        self.proc.stdin.write(json.dumps(req) + "\n")
        self.proc.stdin.flush()
        deadline = time.time() + timeout
        with self.cv:
            while rid not in self.responses and not self.eof:
                rem = deadline - time.time()
                if rem <= 0:
                    raise TimeoutError(f"RPC timeout: {method}")
                self.cv.wait(rem)
            if rid not in self.responses:
                raise RuntimeError(f"EOF waiting for {method}")
            return self.responses.pop(rid)

    def wait_notif(self, method, pred=None, timeout=15.0):
        deadline = time.time() + timeout
        with self.cv:
            while True:
                for i, n in enumerate(self.notifs):
                    if n.get("method") == method and (pred is None or pred(n)):
                        return self.notifs.pop(i)
                rem = deadline - time.time()
                if rem <= 0 or self.eof:
                    raise TimeoutError(f"notif timeout: {method}; seen={[n.get('method') for n in self.notifs]}")
                self.cv.wait(rem)

    def close(self):
        try:
            self.rpc("shutdown", timeout=5.0)
        except Exception:
            pass
        self.proc.wait(timeout=10.0)


def git(cwd, *args):
    subprocess.run(["git", *args], cwd=cwd, check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)


with tempfile.TemporaryDirectory(prefix="pico-th-repo-") as tmp:
    srv = ThreadingHTTPServer(("127.0.0.1", 0), MockOpenAIHandler)
    port = srv.server_address[1]
    threading.Thread(target=srv.serve_forever, daemon=True).start()

    try:
        home = os.path.join(tmp, "home")
        repo = os.path.join(tmp, "repo")
        unreg = os.path.join(tmp, "unregistered")
        mock_bin = os.path.join(tmp, "bin")
        gh_log = os.path.join(tmp, "gh.log")
        os.makedirs(home, exist_ok=True)
        os.makedirs(repo, exist_ok=True)
        os.makedirs(unreg, exist_ok=True)
        os.makedirs(mock_bin, exist_ok=True)

        # Create mock gh CLI on PATH
        gh_path = os.path.join(mock_bin, "gh")
        with open(gh_path, "w", encoding="utf-8") as f:
            f.write(f"""#!/usr/bin/env python3
import json, sys
args = sys.argv[1:]
stdin_data = sys.stdin.read() if "--body-file" in args and "-" in args else ""
with open({gh_log!r}, "a", encoding="utf-8") as lf:
    lf.write(json.dumps({{"args": args, "stdin": stdin_data}}) + "\\n")
if args[:1] == ["--version"]:
    print("gh version 2.50.0 (mock)")
elif args[:2] == ["auth", "status"]:
    print("Logged in to github.com as mockuser")
elif args[:2] == ["pr", "list"]:
    print(json.dumps([{{"number": 7, "title": "Mock PR", "state": "OPEN", "url": "https://example/7", "headRefName": "feat/mock", "baseRefName": "main", "additions": 2, "deletions": 1, "changedFiles": 1}}]))
elif args[:2] == ["pr", "view"]:
    print(json.dumps({{"number": 7, "title": "Mock PR", "body": "PR body", "state": "OPEN", "url": "https://example/7", "headRefName": "feat/mock", "baseRefName": "main", "additions": 2, "deletions": 1, "changedFiles": 1, "reviews": [], "comments": []}}))
elif args[:2] == ["pr", "diff"]:
    print("diff --git a/hello.txt b/hello.txt\\n--- a/hello.txt\\n+++ b/hello.txt\\n@@ -1 +1 @@\\n-hello\\n+hello pr\\n")
elif args[:2] in (["pr", "comment"], ["pr", "review"], ["pr", "checkout"]):
    print("ok")
else:
    sys.exit(1)
""")
        os.chmod(gh_path, os.stat(gh_path).st_mode | stat.S_IXUSR)

        # Write AI config pointing to mock OpenAI server
        cfg_path = os.path.join(tmp, "ai.json")
        with open(cfg_path, "w", encoding="utf-8") as f:
            json.dump({
                "default_provider": "mock",
                "default_model": "mock-model",
                "providers": [{
                    "id": "mock",
                    "driver": "openai",
                    "base_url": f"http://127.0.0.1:{port}/v1",
                    "api_key": "test-key",
                    "models": ["mock-model"],
                }],
            }, f)

        # Init git repo + fake origin bare repo for PR fetch test
        origin = os.path.join(tmp, "origin.git")
        git(tmp, "init", "--bare", origin)
        git(repo, "init", "-b", "main")
        git(repo, "config", "user.email", "test@example.com")
        git(repo, "config", "user.name", "Test")
        hello = os.path.join(repo, "hello.txt")
        with open(hello, "w", encoding="utf-8") as f:
            f.write("hello\n")
        git(repo, "add", "hello.txt")
        git(repo, "commit", "-m", "init")
        git(repo, "remote", "add", "origin", origin)
        git(repo, "push", "-u", "origin", "main")
        # Create pull/7/head ref in bare origin
        git(repo, "checkout", "-b", "pr7-src")
        with open(hello, "w", encoding="utf-8") as f:
            f.write("hello from pr7\n")
        git(repo, "commit", "-am", "pr7")
        git(repo, "push", "origin", "HEAD:refs/pull/7/head")
        git(repo, "checkout", "main")

        env = os.environ.copy()
        env["PICO_AGENT_HOME"] = home
        env["PATH"] = mock_bin + os.pathsep + env.get("PATH", "")

        cli = HostClient(env, ["--config", cfg_path, "--sandbox", "workspace-write", "--approval", "never"])
        try:
            init = cli.rpc("initialize")["result"]
            assert init["capabilities"]["worktrees"] is True
            assert init["capabilities"]["terminal"] is True
            assert init["capabilities"]["githubPr"] is True

            proj = cli.rpc("workspace/project/add", {"path": repo})["result"]["project"]
            pid = proj["id"]

            # 1. Git diff / stage / unstage / discard + traversal rejection
            with open(hello, "w", encoding="utf-8") as f:
                f.write("hello modified\n")
            d = cli.rpc("workspace/git/diff", {"projectId": pid, "mode": "unstaged"})["result"]
            assert "+hello modified" in d["diff"], d
            assert cli.rpc("workspace/git/stage", {"projectId": pid, "path": "../evil"}).get("error", {}).get("code") == -32602
            assert cli.rpc("workspace/git/stage", {"projectId": pid, "path": "hello.txt"})["result"]["ok"] is True
            ds = cli.rpc("workspace/git/diff", {"projectId": pid, "mode": "staged"})["result"]
            assert "+hello modified" in ds["diff"], ds
            assert cli.rpc("workspace/git/stage", {"projectId": pid, "path": "hello.txt", "unstage": True})["result"]["ok"] is True

            # 2. Thread handoff to worktree carrying uncommitted changes
            t_main = cli.rpc("thread/start", {"projectId": pid, "title": "Main Thread"})["result"]["thread"]
            tid_main = t_main["ref"]["threadId"]
            ho = cli.rpc("thread/handoff", {"threadId": tid_main, "mode": "to-worktree", "name": "feat-ho", "carryChanges": True})["result"]
            assert ho["carriedChanges"] is True
            wt_path = ho["worktree"]["path"]
            tid_wt = ho["thread"]["ref"]["threadId"]
            assert ho["thread"]["worktreePath"] == wt_path
            with open(os.path.join(wt_path, "hello.txt"), encoding="utf-8") as f:
                assert f.read() == "hello modified\n"

            # Verify discard restores main repo hello.txt
            assert cli.rpc("workspace/git/discard", {"projectId": pid, "path": "hello.txt"})["result"]["ok"] is True
            with open(hello, encoding="utf-8") as f:
                assert f.read() == "hello\n"

            # Check worktree thread is listed under main project
            tlist = cli.rpc("thread/list", {"projectId": pid})["result"]["data"]
            assert any(x["ref"]["threadId"] == tid_wt and x.get("worktreePath") == wt_path for x in tlist)

            # Worktree apply (dryRun + apply)
            wtd = cli.rpc("workspace/git/diff", {"threadId": tid_wt, "mode": "worktree"})["result"]
            assert "+hello modified" in wtd["diff"]
            assert cli.rpc("thread/handoff", {"threadId": tid_wt, "mode": "apply-to-main", "dryRun": True})["result"]["dryRun"] is True
            assert cli.rpc("thread/handoff", {"threadId": tid_wt, "mode": "merge-to-main", "deleteAfter": True})["result"]["ok"] is True
            with open(hello, encoding="utf-8") as f:
                assert f.read() == "hello modified\n"
            git(repo, "reset", "--hard", "origin/main")

            # 3. Direct thread/start with createWorktree + clean
            t_wt2 = cli.rpc("thread/start", {"projectId": pid, "createWorktree": True, "worktreeName": "wt-auto"})["result"]["thread"]
            assert t_wt2["worktreePath"].endswith("wt-auto")
            assert cli.rpc("workspace/worktree/clean", {"projectId": pid})["result"]["removed"] >= 1

            # 4. Checkpoints + rewind persistence across worker restart
            turn_state["edit_file"] = "hello.txt"
            turn_state["edit_old"] = "hello"
            turn_state["edit_new"] = "hello checkpoint"
            cli.rpc("turn/start", {"threadId": tid_main, "input": [{"type": "text", "text": "update hello"}]})
            deadline_cp = time.time() + 15.0
            got_done = False
            while time.time() < deadline_cp and not got_done:
                with cli.cv:
                    req_app = None
                    for i, n in enumerate(cli.notifs):
                        if n.get("method") == "approval/request" and n.get("params", {}).get("threadId") == tid_main:
                            req_app = cli.notifs.pop(i)
                            break
                        if n.get("method") == "turn/done" and n.get("params", {}).get("threadId") == tid_main:
                            cli.notifs.pop(i)
                            got_done = True
                            break
                    if not req_app and not got_done:
                        cli.cv.wait(0.2)
                if req_app:
                    rid_app = req_app["params"]["request_id"]
                    cli.rpc("approval/respond", {"threadId": tid_main, "request_id": rid_app, "decision": "allow_once"})
            assert got_done, "timed out waiting for turn/done after approval"
            with open(hello, encoding="utf-8") as f:
                assert f.read().strip() == "hello checkpoint"
            cps = cli.rpc("thread/checkpoints", {"threadId": tid_main})["result"]
            assert cps["workerActive"] is True and cps["total"] >= 1, cps
            rw = cli.rpc("thread/rewind", {"threadId": tid_main, "targetCount": 0})["result"]
            assert rw["restored"] >= 1, rw
            with open(hello, encoding="utf-8") as f:
                assert f.read().strip() == "hello"
            after_msgs = cli.rpc("thread/read", {"threadId": tid_main, "includeTurns": True})["result"]["turns"]
            assert len(after_msgs) == rw["messageCount"]
            # SQLite store is authoritative: verify persisted message rows there.
            import sqlite3
            con = sqlite3.connect(os.path.join(home, "sessions.db"))
            db_msgs = con.execute(
                "SELECT COUNT(*) FROM cli_session_messages WHERE session_id = ?",
                (tid_main,)).fetchone()[0]
            con.close()
            assert db_msgs == rw["messageCount"], (db_msgs, rw["messageCount"])

            # 5. Terminal lifecycle + unregistered cwd rejection
            bad_term = cli.rpc("workspace/terminal/start", {"cwd": unreg})
            assert bad_term.get("error", {}).get("code") == -32003
            tstart = cli.rpc("workspace/terminal/start", {"projectId": pid, "command": "cat", "title": "test-cat"})["result"]
            term_id = tstart["terminal"]["terminalId"]
            wres = cli.rpc("workspace/terminal/write", {"terminalId": term_id, "data": "PING_TERM\n"})["result"]
            saw_ping = "PING_TERM" in wres.get("output", "")
            deadline = time.time() + 5.0
            while time.time() < deadline and not saw_ping:
                pr = cli.rpc("workspace/terminal/poll", {"terminalId": term_id, "waitMs": 200})["result"]
                if "PING_TERM" in pr.get("output", ""):
                    saw_ping = True
            assert saw_ping or any("PING_TERM" in n.get("params", {}).get("data", "") for n in cli.notifs if n.get("method") == "terminal/output")
            assert cli.rpc("workspace/terminal/resize", {"terminalId": term_id, "cols": 120, "rows": 30})["result"]["ok"] is True
            assert len(cli.rpc("workspace/terminal/list", {"projectId": pid})["result"]["terminals"]) == 1
            assert cli.rpc("workspace/terminal/terminate", {"terminalId": term_id, "signal": "TERM"})["result"]["ok"] is True

            # 6. GitHub PR status/view/comment/review/checkout
            pst = cli.rpc("workspace/pr/status", {"projectId": pid})["result"]
            assert pst["available"] is True and pst["authenticated"] is True and len(pst["pullRequests"]) == 1
            pv = cli.rpc("workspace/pr/view", {"projectId": pid, "number": 7})["result"]
            assert pv["pr"]["number"] == 7 and "+hello pr" in pv["diff"]
            assert cli.rpc("workspace/pr/comment", {"projectId": pid, "number": 7, "body": "LGTM from test"})["result"]["ok"] is True
            assert cli.rpc("workspace/pr/review", {"projectId": pid, "number": 7, "event": "bad"}).get("error", {}).get("code") == -32602
            assert cli.rpc("workspace/pr/review", {"projectId": pid, "number": 7, "event": "approve", "body": "Ship it"})["result"]["ok"] is True
            pco = cli.rpc("workspace/pr/checkout", {"projectId": pid, "number": 7, "inWorktree": True, "createThread": True})["result"]
            assert pco["ok"] is True and pco["thread"]["worktreePath"].endswith("pr-7")
            with open(os.path.join(pco["worktree"]["path"], "hello.txt"), encoding="utf-8") as f:
                assert f.read().strip() == "hello from pr7"

            # Verify gh received bodies via stdin (--body-file -)
            with open(gh_log, encoding="utf-8") as lf:
                calls = [json.loads(line) for line in lf if line.strip()]
            assert any(c["args"][:2] == ["pr", "comment"] and c["stdin"] == "LGTM from test" for c in calls), calls
            assert any(c["args"][:2] == ["pr", "review"] and "--approve" in c["args"] and c["stdin"] == "Ship it" for c in calls), calls
        finally:
            cli.close()

        # 7. Read-only policy enforcement check
        ro = HostClient(env, ["--config", cfg_path, "--sandbox", "read-only", "--approval", "on-request"])
        try:
            proj_ro = ro.rpc("workspace/project/list")["result"]["projects"][0]
            rpid = proj_ro["id"]
            assert ro.rpc("workspace/git/stage", {"projectId": rpid, "path": "hello.txt"}).get("error", {}).get("code") == -32003
            assert ro.rpc("workspace/worktree/create", {"projectId": rpid, "name": "ro-wt"}).get("error", {}).get("code") == -32003
            assert ro.rpc("workspace/pr/comment", {"projectId": rpid, "number": 7, "body": "no"}).get("error", {}).get("code") == -32003
        finally:
            ro.close()
    finally:
        srv.shutdown()

print("PASS verify_thread_host_repo")
PY
