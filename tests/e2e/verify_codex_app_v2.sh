#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

# shellcheck source=tests/common/unit_test_helper.sh
source "$ROOT/tests/common/unit_test_helper.sh"

echo "[1/4] Compiling tests/unit/test_codex_app_v2.c..."
TEST_BIN="/tmp/pico-test-codex-app-v2"
pico_build_unit_test "$ROOT/tests/unit/test_codex_app_v2.c" "$TEST_BIN"

echo "[2/4] Running test_codex_app_v2..."
"$TEST_BIN"
rm -f "$TEST_BIN"

TMPDIR_E2E="$(mktemp -d /tmp/pico-appv2-e2e-XXXXXX)"
trap 'rm -rf "$TMPDIR_E2E"' EXIT
mkdir -p "$TMPDIR_E2E/home" "$TMPDIR_E2E/ws"

echo "[3/4] E2E app-server stdio: interactive PTY command/exec/*, thread/read, thread/name/set, account/read..."
PICO_AGENT_HOME="$TMPDIR_E2E/home" TMPDIR_E2E="$TMPDIR_E2E" ROOT="$ROOT" python3 - <<'PY'
import json, os, subprocess

root = os.environ["ROOT"]
ws = os.path.join(os.environ["TMPDIR_E2E"], "ws")

proc = subprocess.Popen(
    [os.path.join(root, "build/pico-agent"), "app-server", "--cwd", ws],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
)

def rpc(rid, method, params=None):
    proc.stdin.write(json.dumps({"jsonrpc": "2.0", "id": rid, "method": method, "params": params or {}}) + "\n")
    proc.stdin.flush()
    while True:
        line = proc.stdout.readline()
        assert line, f"EOF waiting for {method}"
        msg = json.loads(line)
        if msg.get("id") == rid:
            return msg

r_start = rpc(1, "command/exec", {"command": "/bin/sh", "tty": True, "cols": 80, "rows": 24, "yield_time_ms": 300})
assert "result" in r_start and r_start["result"]["running"] is True, r_start
pid = r_start["result"]["processId"]

r_rsz = rpc(2, "command/exec/resize", {"processId": pid, "size": {"cols": 111, "rows": 33}})
assert r_rsz["result"]["ok"] is True, r_rsz

r_wr = rpc(3, "command/exec/write", {"processId": pid, "chars": "stty size\n", "yield_time_ms": 500})
assert "33 111" in r_wr["result"]["output"], r_wr

r_term = rpc(4, "command/exec/terminate", {"processId": pid})
assert r_term["result"]["stopped"] is True, r_term

r_ren = rpc(5, "thread/name/set", {"name": "Alpha Thread"})
assert r_ren["result"]["name"] == "Alpha Thread", r_ren

r_tr = rpc(6, "thread/read", {"includeTurns": True})
assert r_tr["result"]["thread"]["title"] == "Alpha Thread", r_tr
assert isinstance(r_tr["result"]["thread"]["turns"], list), r_tr

r_acct = rpc(7, "account/read")
assert r_acct["result"]["requiresOpenaiAuth"] is False, r_acct
assert "authMode" in r_acct["result"]["account"], r_acct

rpc(8, "shutdown")
proc.wait(timeout=5)
print("app-server stdio v2 E2E PASSED.")
PY

echo "[4/4] E2E app-server WebSocket (ws://127.0.0.1:<port>)..."
PICO_AGENT_HOME="$TMPDIR_E2E/home" TMPDIR_E2E="$TMPDIR_E2E" ROOT="$ROOT" python3 - <<'PY'
import base64, hashlib, json, os, re, socket, struct, subprocess, time

root = os.environ["ROOT"]
ws = os.path.join(os.environ["TMPDIR_E2E"], "ws")

proc = subprocess.Popen(
    [os.path.join(root, "build/pico-agent"), "app-server", "--cwd", ws, "--listen", "ws://127.0.0.1:0"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
)
try:
    port = None
    deadline = time.time() + 5.0
    while time.time() < deadline:
        line = proc.stderr.readline()
        m = re.search(r"ws://127\.0\.0\.1:(\d+)", line)
        if m:
            port = int(m.group(1))
            break
    assert port, "failed to discover ws port"

    sock = socket.create_connection(("127.0.0.1", port), timeout=5)
    key = base64.b64encode(os.urandom(16)).decode("ascii")
    req = (
        f"GET / HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n"
        f"Upgrade: websocket\r\nConnection: Upgrade\r\n"
        f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n"
    )
    sock.sendall(req.encode("ascii"))
    buf = b""
    while b"\r\n\r\n" not in buf:
        buf += sock.recv(4096)
    head = buf.decode("ascii", errors="replace")
    assert "101 Switching Protocols" in head, head
    exp = base64.b64encode(hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()
    assert exp in head, head

    def ws_send(obj):
        data = json.dumps(obj).encode("utf-8")
        mask = os.urandom(4)
        n = len(data)
        if n < 126:
            hdr = struct.pack("!BB", 0x81, 0x80 | n)
        else:
            hdr = struct.pack("!BBH", 0x81, 0x80 | 126, n)
        masked = bytes(b ^ mask[i % 4] for i, b in enumerate(data))
        sock.sendall(hdr + mask + masked)

    def read_exact(k):
        out = b""
        while len(out) < k:
            chunk = sock.recv(k - len(out))
            assert chunk, "ws EOF"
            out += chunk
        return out

    def ws_recv():
        b0, b1 = struct.unpack("!BB", read_exact(2))
        n = b1 & 0x7F
        if n == 126:
            n = struct.unpack("!H", read_exact(2))[0]
        elif n == 127:
            n = struct.unpack("!Q", read_exact(8))[0]
        return json.loads(read_exact(n).decode("utf-8"))

    ws_send({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})
    r1 = ws_recv()
    assert r1["id"] == 1 and r1["result"]["server"] == "pico-agent-app-server", r1

    ws_send({"jsonrpc": "2.0", "id": 2, "method": "account/read", "params": {}})
    r2 = ws_recv()
    assert r2["id"] == 2 and "account" in r2["result"], r2

    ws_send({"jsonrpc": "2.0", "id": 3, "method": "shutdown", "params": {}})
    r3 = ws_recv()
    assert r3["id"] == 3 and r3["result"]["ok"] is True, r3
    sock.close()
    proc.wait(timeout=5)
finally:
    if proc.poll() is None:
        proc.kill()
print("app-server WebSocket E2E PASSED.")
PY

echo "Codex app-server v2 verification PASSED."
