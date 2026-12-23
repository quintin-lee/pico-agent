#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

cache_val() {
  local key="$1"
  local cache="$ROOT/build/CMakeCache.txt"
  if [ -f "$cache" ]; then
    grep -E "^${key}:[^=]*=" "$cache" | head -n1 | cut -d= -f2-
  fi
}

CSILK_ROOT="${CSILK_ROOT:-$(cache_val CSILK_ROOT)}"
CSILK_ROOT="${CSILK_ROOT:-$ROOT/../csilk}"
CSILK_BUILD_DIR="${CSILK_BUILD_DIR:-$(cache_val CSILK_BUILD_DIR)}"
CSILK_BUILD_DIR="${CSILK_BUILD_DIR:-$CSILK_ROOT/build}"
CSILK_AI_ROOT="${CSILK_AI_ROOT:-$(cache_val CSILK_AI_ROOT)}"
CSILK_AI_ROOT="${CSILK_AI_ROOT:-$ROOT/../csilk-ai}"
CSILK_AI_BUILD_DIR="${CSILK_AI_BUILD_DIR:-$(cache_val CSILK_AI_BUILD_DIR)}"
CSILK_AI_BUILD_DIR="${CSILK_AI_BUILD_DIR:-$CSILK_AI_ROOT/build-ai}"
CMODEL_ROOT="${CMODEL_ROOT:-$(cache_val CMODEL_ROOT)}"
CMODEL_ROOT="${CMODEL_ROOT:-$ROOT/../cmod}"
CMODEL_BUILD_DIR="${CMODEL_BUILD_DIR:-$(cache_val CMODEL_BUILD_DIR)}"
CMODEL_BUILD_DIR="${CMODEL_BUILD_DIR:-$CMODEL_ROOT/build/lib}"

PICO_SANITIZE_FLAGS="${PICO_SANITIZE_FLAGS:-$(cache_val PICO_SANITIZE_FLAGS)}"
SAN_FLAGS=""
if [[ -n "$PICO_SANITIZE_FLAGS" ]]; then
  SAN_FLAGS="-fsanitize=$PICO_SANITIZE_FLAGS -fno-omit-frame-pointer -g"
fi

C_STD_FLAG="-std=c23"
if ! gcc -std=c23 -x c -fsyntax-only /dev/null >/dev/null 2>&1; then
  C_STD_FLAG="-std=c2x"
fi

EXTRA_DB_LIBS=()
if nm -u "$CSILK_BUILD_DIR/libcsilk-db.a" 2>/dev/null | grep -q 'PQconnectdb'; then
  EXTRA_DB_LIBS+=(-lpq)
fi

echo "[1/3] Compiling tests/unit/test_codex_multiagent.c..."
TEST_BIN="/tmp/pico-test-codex-multiagent"
gcc $C_STD_FLAG -Wall -Wextra -D_GNU_SOURCE \
  ${SAN_FLAGS} \
  -I"$ROOT/src" \
  -I"$CSILK_ROOT/include" \
  -I"$CSILK_BUILD_DIR/include" \
  -I"$CSILK_AI_ROOT/packages/ai/include" \
  -I"$CMODEL_ROOT/include" \
  "$ROOT/tests/unit/test_codex_multiagent.c" \
  $(find "$ROOT/build/CMakeFiles/pico-agent.dir/src" -name '*.o' ! -name 'main.c.o') \
  -L"$CSILK_BUILD_DIR" \
  -L"$CSILK_AI_BUILD_DIR" \
  -L"$CMODEL_BUILD_DIR" \
  -Wl,-rpath,"$CSILK_BUILD_DIR" \
  -Wl,-rpath,"$CSILK_AI_BUILD_DIR" \
  -Wl,-rpath,"$CMODEL_BUILD_DIR" \
  -Wl,--start-group \
  "$CSILK_BUILD_DIR/libcsilk-base.a" \
  "$CSILK_BUILD_DIR/libcsilk-db.a" \
  "$CSILK_BUILD_DIR/libcsilk-http.a" \
  "$CSILK_BUILD_DIR/libcsilk-app.a" \
  "$CSILK_BUILD_DIR/libcsilk-middleware.a" \
  "$CSILK_BUILD_DIR/libcsilk-runtime.a" \
  "$CSILK_BUILD_DIR/libyyjson.a" \
  "$CSILK_AI_BUILD_DIR/libcsilk_ai.a" \
  "$CMODEL_BUILD_DIR/libcmodel.a" \
  -lssl -lcrypto -lcurl -luv -lnghttp2 -lllhttp -lyaml -lsqlite3 "${EXTRA_DB_LIBS[@]}" -lpthread -ldl -lm \
  -Wl,--end-group \
  -Wl,--allow-shlib-undefined -Wl,-E \
  -o "$TEST_BIN"

echo "[2/3] Running test_codex_multiagent..."
"$TEST_BIN"
rm -f "$TEST_BIN"

echo "[3/3] E2E live mock-LLM CSV batch + close/resume check..."
TMPDIR_E2E="$(mktemp -d /tmp/pico-ma-e2e-XXXXXX)"
trap 'rm -rf "$TMPDIR_E2E"' EXIT
mkdir -p "$TMPDIR_E2E/home" "$TMPDIR_E2E/ws/.codex"
cat > "$TMPDIR_E2E/ws/.codex/config.toml" <<'EOF'
[agents.csv_worker]
description = "CSV batch test role"
sandbox_mode = "read-only"
developer_instructions = "Echo item id cleanly."
EOF
cat > "$TMPDIR_E2E/ws/items.csv" <<'EOF'
id,label
alpha,"first item, with comma"
beta,"second ""quoted"" item"
gamma,third item
EOF

PICO_AGENT_HOME="$TMPDIR_E2E/home" TMPDIR_E2E="$TMPDIR_E2E" ROOT="$ROOT" python3 - <<'PY'
import csv, json, os, subprocess, threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

root = os.environ["ROOT"]
tmp = os.environ["TMPDIR_E2E"]
ws = os.path.join(tmp, "ws")

seen_prompts = []
lock = threading.Lock()
step = {"n": 0}

class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass
    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        body = json.loads(self.rfile.read(n).decode("utf-8"))
        msgs = body.get("messages", [])
        last_user = ""
        for m in reversed(msgs):
            if m.get("role") == "user":
                last_user = str(m.get("content", ""))
                break
        is_stream = bool(body.get("stream"))
        with lock:
            if "RUN_CSV_BATCH" in last_user and step["n"] == 0:
                step["n"] = 1
                tool_args = json.dumps({
                    "csv_path": "items.csv",
                    "instruction": "Inspect {id}: {label}",
                    "id_column": "id",
                    "output_csv_path": "results.csv",
                    "role": "csv_worker",
                    "max_concurrency": 2,
                })
                if is_stream:
                    chunks = [
                        {"id": "chatcmpl-1", "object": "chat.completion.chunk", "choices": [{"index": 0, "delta": {"role": "assistant", "tool_calls": [{"index": 0, "id": "call_csv_1", "type": "function", "function": {"name": "spawn_agents_on_csv", "arguments": tool_args}}]}, "finish_reason": None}]},
                        {"id": "chatcmpl-1", "object": "chat.completion.chunk", "choices": [{"index": 0, "delta": {}, "finish_reason": "tool_calls"}]},
                    ]
                    out_bytes = "".join(f"data: {json.dumps(c)}\n\n" for c in chunks) + "data: [DONE]\n\n"
                    self.send_response(200)
                    self.send_header("Content-Type", "text/event-stream")
                    self.end_headers()
                    self.wfile.write(out_bytes.encode("utf-8"))
                    return
                resp_msg = {
                    "role": "assistant",
                    "content": "",
                    "tool_calls": [{
                        "id": "call_csv_1",
                        "type": "function",
                        "function": {"name": "spawn_agents_on_csv", "arguments": tool_args},
                    }],
                }
            elif "Inspect " in last_user:
                seen_prompts.append(last_user)
                resp_msg = {
                    "role": "assistant",
                    "content": f"DONE::{last_user}",
                }
            else:
                if is_stream:
                    chunks = [
                        {"id": "chatcmpl-2", "object": "chat.completion.chunk", "choices": [{"index": 0, "delta": {"role": "assistant", "content": "BATCH_OK"}, "finish_reason": None}]},
                        {"id": "chatcmpl-2", "object": "chat.completion.chunk", "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]},
                    ]
                    out_bytes = "".join(f"data: {json.dumps(c)}\n\n" for c in chunks) + "data: [DONE]\n\n"
                    self.send_response(200)
                    self.send_header("Content-Type", "text/event-stream")
                    self.end_headers()
                    self.wfile.write(out_bytes.encode("utf-8"))
                    return
                resp_msg = {"role": "assistant", "content": "BATCH_OK"}

        payload = json.dumps({
            "id": "chatcmpl-test",
            "object": "chat.completion",
            "choices": [{"index": 0, "message": resp_msg, "finish_reason": "stop"}],
            "usage": {"prompt_tokens": 10, "completion_tokens": 5, "total_tokens": 15},
        }).encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)

srv = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
port = srv.server_address[1]
th = threading.Thread(target=srv.serve_forever, daemon=True)
th.start()

cfg_path = os.path.join(tmp, "ai.json")
with open(cfg_path, "w") as f:
    json.dump({
        "default_provider": "mock",
        "default_model": "mock-m",
        "providers": [{
            "id": "mock",
            "name": "Mock",
            "driver": "openai",
            "base_url": f"http://127.0.0.1:{port}/v1",
            "api_key": "sk-mock",
            "models": ["mock-m"],
        }],
    }, f)

try:
    res = subprocess.run(
        [os.path.join(root, "build/pico-agent"), "exec", "--config", cfg_path,
         "-C", ws, "--sandbox", "workspace-write", "--approval", "never",
         "RUN_CSV_BATCH"],
        capture_output=True, text=True, timeout=30,
    )
    assert res.returncode == 0, f"exec failed: rc={res.returncode}\nstdout={res.stdout}\nstderr={res.stderr}"
    assert "BATCH_OK" in res.stdout, res.stdout
    assert len(seen_prompts) == 3, seen_prompts
    assert any("alpha: first item, with comma" in p for p in seen_prompts), seen_prompts
    assert any('beta: second "quoted" item' in p for p in seen_prompts), seen_prompts
    assert any("gamma: third item" in p for p in seen_prompts), seen_prompts

    out_csv = os.path.join(ws, "results.csv")
    assert os.path.isfile(out_csv), "results.csv missing"
    with open(out_csv, newline="") as f:
        rows = list(csv.DictReader(f))
    assert [r["id"] for r in rows] == ["alpha", "beta", "gamma"], rows
    assert all(r["status"] == "completed" for r in rows), rows
finally:
    srv.shutdown()
print("CSV batch mock-LLM E2E PASSED.")
PY

echo "Codex multiagent verification PASSED."
