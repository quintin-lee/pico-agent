#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

echo "Running app-server --thread-host Phase 3 context & extensibility E2E suite..."
python3 - "$ROOT" <<'PY'
import json
import os
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

root = sys.argv[1]
bin_path = os.path.join(root, "build", "pico-agent")


class MockOpenAIHandler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        return

    def do_POST(self):
        ln = int(self.headers.get("Content-Length", "0"))
        body = json.loads(self.rfile.read(ln).decode("utf-8", errors="replace"))
        payload = {
            "id": "r_ext",
            "object": "chat.completion",
            "choices": [{
                "index": 0,
                "message": {"role": "assistant", "content": "ext-ok"},
                "finish_reason": "stop",
            }],
            "usage": {"prompt_tokens": 4, "completion_tokens": 2, "total_tokens": 6},
        }
        if body.get("stream"):
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            for ch in (
                {"id": "c1", "object": "chat.completion.chunk", "choices": [{"index": 0, "delta": {"role": "assistant", "content": "ext-ok"}, "finish_reason": None}]},
                {"id": "c1", "object": "chat.completion.chunk", "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}], "usage": payload["usage"]},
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
        cmd = [bin_path, "app-server", "--thread-host", "--sandbox", "workspace-write", "--approval", "on-request"]
        if extra_args:
            cmd.extend(extra_args)
        self.proc = subprocess.Popen(
            cmd,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=env,
            bufsize=1,
        )
        self.next_id = 1
        self.pending = {}
        self.notifs = []
        self.lock = threading.Lock()
        self.cond = threading.Condition(self.lock)
        self.reader = threading.Thread(target=self._read_loop, daemon=True)
        self.reader.start()

    def _read_loop(self):
        for line in self.proc.stdout:
            line = line.strip()
            if not line:
                continue
            msg = json.loads(line)
            with self.cond:
                if "id" in msg and ("result" in msg or "error" in msg):
                    self.pending[msg["id"]] = msg
                elif "method" in msg:
                    self.notifs.append(msg)
                self.cond.notify_all()

    def rpc(self, method, params=None, timeout=15.0):
        with self.cond:
            rid = self.next_id
            self.next_id += 1
        req = {"jsonrpc": "2.0", "id": rid, "method": method}
        if params is not None:
            req["params"] = params
        self.proc.stdin.write(json.dumps(req) + "\n")
        self.proc.stdin.flush()
        deadline = time.time() + timeout
        with self.cond:
            while rid not in self.pending:
                rem = deadline - time.time()
                if rem <= 0:
                    raise TimeoutError(f"timeout waiting for {method}")
                self.cond.wait(rem)
            return self.pending.pop(rid)

    def rpc_ok(self, method, params=None, timeout=15.0):
        resp = self.rpc(method, params, timeout)
        assert "error" not in resp, f"{method} failed: {resp}"
        return resp["result"]

    def rpc_err(self, method, params=None, code=None, timeout=15.0):
        resp = self.rpc(method, params, timeout)
        assert "error" in resp, f"{method} unexpectedly succeeded: {resp}"
        if code is not None:
            assert resp["error"]["code"] == code, f"{method} expected {code}, got {resp['error']}"
        return resp["error"]

    def wait_notif(self, pred, timeout=15.0):
        deadline = time.time() + timeout
        with self.cond:
            while True:
                for n in self.notifs:
                    if pred(n):
                        return n
                rem = deadline - time.time()
                if rem <= 0:
                    raise TimeoutError(f"timeout waiting for notif; got={[n['method'] for n in self.notifs]}")
                self.cond.wait(rem)

    def close(self):
        try:
            self.rpc("shutdown", {}, timeout=5.0)
        except Exception:
            pass
        try:
            self.proc.wait(timeout=5.0)
        except Exception:
            self.proc.kill()
            self.proc.wait(timeout=3.0)


httpd = ThreadingHTTPServer(("127.0.0.1", 0), MockOpenAIHandler)
port = httpd.server_address[1]
threading.Thread(target=httpd.serve_forever, daemon=True).start()

try:
    with tempfile.TemporaryDirectory(prefix="pico-th-ext-") as td:
        home = os.path.join(td, "home")
        repo = os.path.join(td, "repo")
        local_plugin = os.path.join(td, "sample-plugin")
        req_file = os.path.join(td, "requirements.toml")
        os.makedirs(home, exist_ok=True)
        os.makedirs(repo, exist_ok=True)
        os.makedirs(os.path.join(local_plugin, "skills", "local-hello"), exist_ok=True)

        # Write AI config pointing to mock OpenAI server
        ai_cfg = {
            "default_provider": "mock",
            "default_model": "mock-model",
            "providers": [{
                "id": "mock",
                "name": "Mock",
                "type": "openai",
                "base_url": f"http://127.0.0.1:{port}/v1",
                "api_key": "test-key",
                "models": ["mock-model"],
            }],
        }
        with open(os.path.join(home, "ai.json"), "w", encoding="utf-8") as f:
            json.dump(ai_cfg, f)

        # Init git repo with a dirty file for suggestions check
        subprocess.run(["git", "init", "-q", repo], check=True)
        subprocess.run(["git", "-C", repo, "config", "user.email", "t@example.com"], check=True)
        subprocess.run(["git", "-C", repo, "config", "user.name", "Tester"], check=True)
        with open(os.path.join(repo, "README.md"), "w", encoding="utf-8") as f:
            f.write("# Demo\n")
        subprocess.run(["git", "-C", repo, "add", "README.md"], check=True)
        subprocess.run(["git", "-C", repo, "commit", "-q", "-m", "init"], check=True)
        with open(os.path.join(repo, "README.md"), "w", encoding="utf-8") as f:
            f.write("# Demo dirty\n")

        # Create local plugin folder
        with open(os.path.join(local_plugin, "plugin.json"), "w", encoding="utf-8") as f:
            json.dump({
                "id": "sample-local",
                "name": "Sample Local",
                "version": "0.1.0",
                "category": "workflow",
                "description": "Local test plugin",
                "hooks": {
                    "PreToolUse": [{
                        "matcher": "shell_exec",
                        "hooks": [{"type": "command", "command": "echo sample-hook $CLAUDE_PLUGIN_ROOT"}],
                    }],
                },
            }, f)
        with open(os.path.join(local_plugin, "skills", "local-hello", "SKILL.md"), "w", encoding="utf-8") as f:
            f.write("---\nname: local-hello\ndescription: Local hello skill\n---\n\nSay hello.\n")

        env = os.environ.copy()
        env.pop("PICO_AGENT_SESSION_DIR", None)
        env["PICO_AGENT_HOME"] = home
        env["AI_API_KEY"] = "test-key"
        # Pin the AI config to the mock server: a developer AI_CONFIG env var
        # (or a repo-local config/ai.json) would otherwise take precedence and
        # run turns against a real provider instead of the mock.
        env["AI_CONFIG"] = os.path.join(home, "ai.json")

        host = HostClient(env)
        try:
            # 1. Capabilities advertised
            init = host.rpc_ok("initialize")
            for cap in ("skills", "plugins", "mcp", "execPolicy", "memories", "settings", "suggestions", "personality", "webSearch"):
                assert init["capabilities"].get(cap) is True, f"missing cap {cap}"
            hi = host.rpc_ok("workspace/hostInfo")
            for cap in ("skills", "plugins", "mcp", "execPolicy", "memories", "settings", "suggestions"):
                assert hi["capabilities"].get(cap) is True, f"missing hostInfo cap {cap}"

            proj = host.rpc_ok("workspace/project/add", {"path": repo})["project"]
            pid = proj["id"]

            # 2. Skills CRUD + traversal rejection
            host.rpc_err("workspace/skills/save", {"name": "../evil", "content": "x"}, -32602)
            sv = host.rpc_ok("workspace/skills/save", {
                "name": "ws-helper",
                "scope": "workspace",
                "projectId": pid,
                "description": "Workspace helper",
                "displayName": "WS Helper",
                "defaultPrompt": "Run ws helper",
                "content": "# WS Helper\nFollow repo conventions.\n",
            })
            assert sv["ok"] and sv["skill"]["editable"] is True
            rd = host.rpc_ok("workspace/skills/read", {"name": "ws-helper", "projectId": pid})
            assert "WS Helper" in rd["content"] and rd["skill"]["displayName"] == "WS Helper"
            lst = host.rpc_ok("workspace/skills/list", {"projectId": pid})["skills"]
            assert any(s["name"] == "ws-helper" and s["source"] == "workspace" for s in lst)
            assert os.path.isfile(os.path.join(repo, ".agents", "skills", "ws-helper", "agents", "openai.yaml"))
            host.rpc_ok("workspace/skills/delete", {"name": "ws-helper", "scope": "workspace", "projectId": pid})
            host.rpc_err("workspace/skills/read", {"name": "ws-helper", "projectId": pid}, -32004)

            # 3. Plugins builtin + local folder lifecycle synced with skills discovery
            pl = host.rpc_ok("workspace/plugins/list")["plugins"]
            assert any(p["id"] == "code-reviewer" and not p["installed"] for p in pl)
            ins = host.rpc_ok("workspace/plugins/install", {"id": "code-reviewer"})["plugin"]
            assert ins["installed"] and ins["enabled"]
            sk_after_ins = host.rpc_ok("workspace/skills/list")["skills"]
            assert any(s["name"] == "code-reviewer" for s in sk_after_ins)

            host.rpc_ok("workspace/plugins/toggle", {"id": "code-reviewer", "enabled": False})
            sk_after_dis = host.rpc_ok("workspace/skills/list")["skills"]
            assert not any(s["name"] == "code-reviewer" for s in sk_after_dis)

            host.rpc_ok("workspace/plugins/toggle", {"id": "code-reviewer", "enabled": True})
            sk_after_en = host.rpc_ok("workspace/skills/list")["skills"]
            assert any(s["name"] == "code-reviewer" for s in sk_after_en)

            # Local plugin folder install + uninstall
            li = host.rpc_ok("workspace/plugins/install", {"sourcePath": local_plugin})["plugin"]
            assert li["id"] == "sample-local" and "local-hello" in li["skills"]
            assert any(s["name"] == "local-hello" for s in host.rpc_ok("workspace/skills/list")["skills"])
            pls = host.rpc_ok("workspace/plugins/list")["plugins"]
            sp = next(p for p in pls if p["id"] == "sample-local")
            assert sp["hookCount"] == 1 and sp["hookTrusted"] is False and "pre_tool_use" in sp["hookEvents"]
            hk_untrusted = host.rpc_ok("workspace/hooks/list", {"projectId": pid})
            assert any(p["pluginId"] == "sample-local@local" for p in hk_untrusted.get("untrustedPlugins", []))
            tr = host.rpc_ok("workspace/plugins/trust", {"id": "sample-local", "trusted": True})
            assert tr["hookTrusted"] is True and tr["pluginId"] == "sample-local@local"
            pls = host.rpc_ok("workspace/plugins/list")["plugins"]
            sp = next(p for p in pls if p["id"] == "sample-local")
            assert sp["hookTrusted"] is True
            tr = host.rpc_ok("workspace/plugins/trust", {"id": "sample-local", "trusted": False})
            assert tr["hookTrusted"] is False
            host.rpc_ok("workspace/plugins/uninstall", {"id": "sample-local"})
            assert not any(s["name"] == "local-hello" for s in host.rpc_ok("workspace/skills/list")["skills"])

            # 4. Config / Trust / Features / Hooks / Models / Doctor
            cfg = host.rpc_ok("workspace/config/read", {"projectId": pid})
            assert cfg["trustLevel"] == "unset"
            upd = host.rpc_ok("workspace/config/update", {
                "projectId": pid,
                "scope": "user",
                "updates": {"personality": "friendly", "auto_compact_pct": 75, "auto_continue": True},
            })
            assert upd["personality"] == "friendly" and upd["autoCompactPct"] == 75 and upd["autoContinue"] is True
            tr = host.rpc_ok("workspace/config/trust", {"projectId": pid, "trusted": True})
            assert tr["trustLevel"] == "trusted"
            fu = host.rpc_ok("workspace/features/update", {"name": "bell", "enabled": True})
            assert fu["features"]["bell"] is True
            hk = host.rpc_ok("workspace/hooks/list", {"projectId": pid})
            assert "events" in hk and "totalCount" in hk
            md = host.rpc_ok("workspace/models/list")
            assert "providers" in md and "models" in md
            dr = host.rpc_ok("workspace/doctor/run", {"projectId": pid})
            assert "bwrapAvailable" in dr and "skills" in dr

            # 5. ExecPolicy CRUD + check
            ep_add = host.rpc_ok("workspace/execPolicy/add", {"prefix": "echo hello", "action": "allow"})
            assert any(r["prefix"] == "echo hello" for r in ep_add["rules"])
            ep_chk = host.rpc_ok("workspace/execPolicy/check", {"projectId": pid, "command": "echo hello world"})
            assert ep_chk["decision"] == "allow"
            host.rpc_ok("workspace/execPolicy/remove", {"prefix": "echo hello"})

            # 6. MCP CRUD + reload
            m_add = host.rpc_ok("workspace/mcp/add", {"name": "dummy-mcp", "transport": "stdio", "command": "cat"})
            assert any(s["name"] == "dummy-mcp" for s in m_add["servers"])
            m_tog = host.rpc_ok("workspace/mcp/toggle", {"name": "dummy-mcp", "enabled": False})
            assert any(s["name"] == "dummy-mcp" and not s["enabled"] for s in m_tog["servers"])
            host.rpc_ok("workspace/mcp/reload")
            m_rem = host.rpc_ok("workspace/mcp/remove", {"name": "dummy-mcp"})
            assert not any(s["name"] == "dummy-mcp" for s in m_rem["servers"])

            # 7. Memories CRUD + clear
            ms = host.rpc_ok("workspace/memories/save", {
                "projectId": pid,
                "scope": "workspace",
                "category": "build",
                "content": "Use vibe.sh build --strict",
                "pinned": True,
            })
            assert ms["ok"] and ms["id"]
            ml = host.rpc_ok("workspace/memories/list", {"projectId": pid})["memories"]
            assert any("vibe.sh" in m["content"] for m in ml)
            host.rpc_ok("workspace/memories/delete", {"id": ms["id"]})
            assert len(host.rpc_ok("workspace/memories/list", {"projectId": pid, "includeGlobal": False})["memories"]) == 0
            host.rpc_ok("workspace/memories/save", {"projectId": pid, "scope": "workspace", "content": "temp mem"})
            clr = host.rpc_ok("workspace/memories/clear", {"projectId": pid, "includeGlobal": False})
            assert clr["removed"] == 1

            # 8. Proactive suggestions (dirty repo + installed plugin skill)
            sugs = host.rpc_ok("workspace/suggestions", {"projectId": pid})["suggestions"]
            assert any(s["id"] == "git-review" for s in sugs), sugs
            assert any(s["kind"] == "skill" and s["skillName"] == "code-reviewer" for s in sugs), sugs

            # 9. Turn with valid personality & webSearch
            t = host.rpc_ok("thread/start", {"projectId": pid})["thread"]
            tid = t["ref"]["threadId"]
            host.rpc_err("turn/start", {"threadId": tid, "input": [{"type": "text", "text": "x"}], "personality": "invalid"}, -32602)
            host.rpc_err("turn/start", {"threadId": tid, "input": [{"type": "text", "text": "x"}], "webSearch": "nope"}, -32602)
            host.rpc_ok("turn/start", {
                "threadId": tid,
                "input": [{"type": "text", "text": "hello ext"}],
                "personality": "terse",
                "webSearch": False,
            })
            host.wait_notif(lambda n: n["method"] == "turn/done" and n["params"].get("threadId") == tid, timeout=15.0)
            host.rpc_ok("workspace/plugins/uninstall", {"id": "code-reviewer"})
        finally:
            host.close()

        # 10. Read-only host rejects workspace skill write (-32003)
        ro_host = HostClient(env, extra_args=["--sandbox", "read-only"])
        try:
            ro_host.rpc_ok("initialize")
            ro_proj = ro_host.rpc_ok("workspace/project/list")["projects"][0]
            ro_host.rpc_err("workspace/skills/save", {
                "name": "ro-blocked",
                "scope": "workspace",
                "projectId": ro_proj["id"],
                "content": "should fail",
            }, -32003)
        finally:
            ro_host.close()

        # 11. Requirements enforcement rejects web_search & sandbox_network_access (-32003)
        with open(req_file, "w", encoding="utf-8") as f:
            f.write('allowed_web_search_modes = ["disabled"]\nallow_sandbox_network = false\n')
        req_env = env.copy()
        req_env["PICO_AGENT_REQUIREMENTS_FILE"] = req_file
        req_host = HostClient(req_env)
        try:
            req_host.rpc_ok("initialize")
            req_host.rpc_err("workspace/features/update", {"name": "web_search", "enabled": True}, -32003)
            req_host.rpc_err("workspace/config/update", {"updates": {"sandbox_network_access": True}}, -32003)
        finally:
            req_host.close()

    print("PASS verify_thread_host_ext")
finally:
    httpd.shutdown()
PY
