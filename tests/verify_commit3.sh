#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

echo "[1/4] Checking runner CLI help..."
./build/pico-agent runner --help | grep -q "pico-agent runner"

echo "[2/4] Compiling & running tests/test_runner_broker.c..."
TEST_BIN="/tmp/pico-test-runner-broker"
gcc -std=c23 -Wall -Wextra -D_GNU_SOURCE \
  -I"$ROOT/src" \
  -I"$ROOT/../csilk/include" \
  -I"$ROOT/../csilk-ai/packages/ai/include" \
  -I"$ROOT/../cmod/include" \
  "$ROOT/tests/test_runner_broker.c" \
  $(find "$ROOT/build/CMakeFiles/pico-agent.dir/src" -name '*.o' ! -name 'main.c.o') \
  -Wl,-rpath,"$ROOT/../csilk/build" \
  -Wl,-rpath,"$ROOT/../csilk-ai/build-ai" \
  -Wl,-rpath,"$ROOT/../cmod/build/lib" \
  -Wl,--start-group \
  "$ROOT/../csilk/build/libcsilk-base.a" \
  "$ROOT/../csilk/build/libcsilk-db.a" \
  "$ROOT/../csilk/build/libcsilk-http.a" \
  "$ROOT/../csilk/build/libcsilk-app.a" \
  "$ROOT/../csilk/build/libcsilk-middleware.a" \
  "$ROOT/../csilk/build/libcsilk-runtime.a" \
  "$ROOT/../csilk/build/libyyjson.a" \
  "$ROOT/../csilk-ai/build-ai/libcsilk_ai.a" \
  "$ROOT/../cmod/build/lib/libcmodel.a" \
  -lssl -lcrypto -lcurl -luv -lnghttp2 -lllhttp -lyaml -lsqlite3 -lpthread -ldl -lm \
  -Wl,--end-group \
  -Wl,--allow-shlib-undefined -Wl,-E \
  -o "$TEST_BIN"
"$TEST_BIN"
rm -f "$TEST_BIN"

echo "[3/4] Running live server + runner multi-tenant E2E test..."
PORT=18923
TMP_DB="/tmp/pico-c3-$$.db"
TMP_WS="$(mktemp -d /tmp/pico-c3-ws-XXXXXX)"
JWT_SECRET="c3-test-secret-0123456789abcdef0123456789abcdef"
SERVER_PID=""
RUNNER_PID=""

cleanup() {
  if [ -n "$RUNNER_PID" ]; then kill -TERM "$RUNNER_PID" 2>/dev/null || true; wait "$RUNNER_PID" 2>/dev/null || true; fi
  if [ -n "$SERVER_PID" ]; then kill -TERM "$SERVER_PID" 2>/dev/null || true; wait "$SERVER_PID" 2>/dev/null || true; fi
  rm -rf "$TMP_WS" "$TMP_DB" "${TMP_DB}-wal" "${TMP_DB}-shm"
}
trap cleanup EXIT

JWT_SECRET="$JWT_SECRET" PICO_AGENT_DB_DSN="$TMP_DB" \
  ./build/pico-agent serve --port "$PORT" --loopback-only --workers 2 >/tmp/pico-c3-srv.log 2>&1 &
SERVER_PID=$!

for i in $(seq 1 40); do
  if curl -sf "http://127.0.0.1:${PORT}/healthz" >/dev/null 2>&1; then
    break
  fi
  sleep 0.1
done
curl -sf "http://127.0.0.1:${PORT}/healthz" | grep -q '"up"'

python3 - "$PORT" "$TMP_WS" "$ROOT" <<'PY'
import json
import subprocess
import sys
import time
import urllib.error
import urllib.request

port = int(sys.argv[1])
ws = sys.argv[2]
root = sys.argv[3]
base = f"http://127.0.0.1:{port}"

def req(method, path, body=None, token=None):
    headers = {"Content-Type": "application/json"}
    if token:
        headers["Authorization"] = f"Bearer {token}"
    data = json.dumps(body).encode() if body is not None else None
    r = urllib.request.Request(base + path, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(r, timeout=5) as resp:
            return resp.status, json.loads(resp.read().decode())
    except urllib.error.HTTPError as e:
        raw = e.read().decode()
        try:
            return e.code, json.loads(raw)
        except Exception:
            return e.code, {"raw": raw}

for u, p in [("alice", "AlicePass123!"), ("bob", "BobPass123!")]:
    req("POST", "/api/auth/register", {"username": u, "password": p})

_, la = req("POST", "/api/auth/login", {"username": "alice", "password": "AlicePass123!"})
_, lb = req("POST", "/api/auth/login", {"username": "bob", "password": "BobPass123!"})
alice_tok = la["data"]["token"]
bob_tok = lb["data"]["token"]

runner = subprocess.Popen(
    [
        f"{root}/build/pico-agent",
        "runner",
        "--server", base,
        "--token", alice_tok,
        "--cwd", ws,
        "--name", "alice-box",
        "--sandbox", "workspace-write",
        "--approval", "never",
        "--poll-ms", "500",
    ],
    stdout=subprocess.PIPE,
    stderr=subprocess.PIPE,
    text=True,
)
try:
    rid = None
    for _ in range(30):
        st, out = req("GET", "/api/runners", token=alice_tok)
        if st == 200 and out.get("data"):
            rid = out["data"][0]["runner_id"]
            assert out["data"][0]["workspace_root"] == ws
            assert out["data"][0]["online"] is True
            break
        time.sleep(0.1)
    assert rid, "alice runner did not register"

    # Bob must not see or delete Alice's runner
    st_b, out_b = req("GET", "/api/runners", token=bob_tok)
    assert st_b == 200 and out_b["data"] == [], f"tenant leak: {out_b}"
    st_del, out_del = req("DELETE", f"/api/runners/{rid}", token=bob_tok)
    assert st_del == 404 or out_del.get("code") in (1003, 404), f"unexpected bob delete: {st_del} {out_del}"

    runner.terminate()
    runner.wait(timeout=5)
    time.sleep(0.2)
    st_after, out_after = req("GET", "/api/runners", token=alice_tok)
    assert st_after == 200 and out_after["data"] == [], f"runner did not unregister: {out_after}"
    print("Live server + runner E2E check PASSED:", rid)
finally:
    if runner.poll() is None:
        runner.kill()
        runner.wait()
PY

echo "[4/4] Building Web frontend..."
npm --prefix web run build

echo "Commit 3 verification PASSED."
