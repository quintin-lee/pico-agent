#!/usr/bin/env bash
# Regression smoke for the desktop shell's sidecar resolution and thread-host
# handshake. Guards against the v0.1.0 class of failures:
#   - backend resolved relative to process CWD instead of the executable
#     (fixed by find_backend_from_exe_ancestors in sidecar.rs),
#   - sidecar spawn/handshake regressions in workspace_host.rs.
#
# Run after any change touching desktop/src-tauri/src/sidecar.rs,
# workspace_host.rs, or the build/pico-agent entry point.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

BIN="${PICO_AGENT_BIN:-$ROOT/build/pico-agent}"
if [[ ! -x "$BIN" ]]; then
  echo "ERROR: backend binary not found at $BIN; run ./scripts/build.sh first" >&2
  exit 1
fi

echo "[1/3] Rust unit tests (sidecar resolution + host event reducers)..."
(
  cd desktop/src-tauri
  cargo test --quiet sidecar 2>&1 | tail -3
)

echo "[2/3] Sidecar JSON-RPC handshake over stdio (app-server --thread-host)..."
python3 - "$BIN" <<'PY'
import json, os, subprocess, sys, tempfile

bin_path = sys.argv[1]
with tempfile.TemporaryDirectory(prefix="pico-sidecar-") as td:
    env = os.environ.copy()
    env["PICO_AGENT_HOME"] = os.path.join(td, "home")
    env["PICO_AGENT_SESSION_DIR"] = os.path.join(td, "sessions")
    # Spawn from an unrelated CWD: resolution must not depend on it.
    proc = subprocess.Popen(
        [bin_path, "app-server", "--thread-host", "--stdio"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True, env=env, cwd=td,
    )

    def rpc(req_id, method, params=None):
        proc.stdin.write(json.dumps({"jsonrpc": "2.0", "id": req_id, "method": method, "params": params or {}}) + "\n")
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

    init = rpc(1, "initialize")
    assert init.get("server") == "pico-agent-thread-host", init
    assert init.get("mode") == "thread-host", init

    # A workspace listing proves the host is functional end to end.
    projects = rpc(2, "workspace/project/list")
    assert isinstance(projects.get("projects", projects), (list, dict)), projects

    proc.stdin.write(json.dumps({"jsonrpc": "2.0", "id": 0, "method": "shutdown", "params": {}}) + "\n")
    proc.stdin.flush()
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()
        raise AssertionError("sidecar did not exit after shutdown")
print("  sidecar handshake OK")
PY

echo "[3/3] Executable-ancestor resolution (simulate unrelated launcher CWD)..."
# The Rust unit tests cover find_backend_from_exe_ancestors directly; here we
# verify the built desktop binary (if present) at least parses --version from
# an unrelated directory, catching linker/packaging regressions.
DESKTOP_BIN="$ROOT/desktop/src-tauri/target/release/pico-agent-desktop"
if [[ -x "$DESKTOP_BIN" ]]; then
  (cd /tmp && "$DESKTOP_BIN" --version >/dev/null 2>&1) || {
    echo "ERROR: desktop binary failed to start from /tmp" >&2; exit 1;
  }
  echo "  desktop binary starts from unrelated CWD"
else
  echo "  (release desktop binary not built; skipped)"
fi

echo "PASS verify_desktop_sidecar"