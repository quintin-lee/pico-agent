#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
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

EXTRA_DB_LIBS=()
if nm -u "$CSILK_BUILD_DIR/libcsilk-db.a" 2>/dev/null | grep -q 'PQconnectdb'; then
  EXTRA_DB_LIBS+=(-lpq)
fi

echo "[1/6] Compiling & running tests/test_cli_vibe.c..."
TEST_BIN="/tmp/pico-test-cli-vibe"
gcc -std=c23 -Wall -Wextra -D_GNU_SOURCE \
  -I"$ROOT/src" \
  -I"$CSILK_ROOT/include" \
  -I"$CSILK_BUILD_DIR/include" \
  -I"$CSILK_AI_ROOT/packages/ai/include" \
  -I"$CMODEL_ROOT/include" \
  "$ROOT/tests/test_cli_vibe.c" \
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
"$TEST_BIN"
rm -f "$TEST_BIN"

echo "[2/6] Testing full-screen TUI inside a real PTY..."
python3 - "$ROOT" <<'PY'
import fcntl
import os
import pty
import select
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time

root = sys.argv[1]

def set_winsize(fd, rows, cols):
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))

def read_for(fd, seconds):
    out = bytearray()
    deadline = time.time() + seconds
    while time.time() < deadline:
        r, _, _ = select.select([fd], [], [], 0.05)
        if fd in r:
            try:
                chunk = os.read(fd, 8192)
                if not chunk:
                    break
                out.extend(chunk)
            except OSError:
                break
    return out.decode("utf-8", errors="replace")

with tempfile.TemporaryDirectory(prefix="pico-tui-test-") as tmpdir:
    env = os.environ.copy()
    env["PICO_AGENT_SESSION_DIR"] = os.path.join(tmpdir, "sessions")
    export_path = os.path.join(tmpdir, "export.md")

    # Test 1: Full interactive command sequence + Shift+Tab + !shell + paste + @file + resize + /exit
    master, slave = pty.openpty()
    set_winsize(slave, 24, 80)
    proc = subprocess.Popen(
        [f"{root}/build/pico-agent", "cli", "--cwd", root],
        stdin=slave,
        stdout=slave,
        stderr=slave,
        close_fds=True,
        preexec_fn=os.setsid,
        env=env,
    )
    os.close(slave)

    buf = read_for(master, 0.5)
    assert "\x1b[?1049h" in buf, "TUI did not enter alternate screen"
    assert "pico-agent TUI" in buf, f"Missing TUI header: {buf[:300]!r}"
    assert "workspace-write" in buf, "Missing default sandbox mode in header"
    assert "on-request" in buf, "Missing default approval policy in header"

    # Shift+Tab cycles mode: EDIT -> AUTO -> PLAN -> EDIT
    os.write(master, b"\x1b[Z")
    buf += read_for(master, 0.25)
    assert "AUTO" in buf, "Shift+Tab did not switch to AUTO mode"

    os.write(master, b"/help\r")
    buf += read_for(master, 0.25)
    assert "/sandbox" in buf and "PgUp/PgDn" in buf, "/help output missing in TUI"

    os.write(master, b"/sandbox read-only\r")
    buf += read_for(master, 0.25)
    assert "read-only" in buf, "/sandbox update missing in TUI"

    os.write(master, b"/approval never\r")
    buf += read_for(master, 0.25)
    assert "never" in buf, "/approval update missing in TUI"

    os.write(master, b"/mode auto\r")
    buf += read_for(master, 0.25)
    assert "AUTO" in buf, "/mode auto missing"

    os.write(master, b"/model\r")
    buf += read_for(master, 0.25)
    assert "providers" in buf.lower() or "openai" in buf.lower(), "/model listing missing"
    os.write(master, b"\x1b")
    read_for(master, 0.15)

    os.write(master, b"/status\r")
    buf += read_for(master, 0.25)
    assert "Session:" in buf, "/status output missing"

    os.write(master, b"!echo vibe_shell_ok\r")
    buf += read_for(master, 0.5)
    assert "vibe_shell_ok" in buf, "!shell passthrough output missing"

    # Bracketed multi-line paste (then Ctrl+C to clear draft)
    os.write(master, b"\x1b[200~lineA\nlineB\x1b[201~")
    buf += read_for(master, 0.2)
    assert "lineA" in buf and "lineB" in buf, "multi-line bracketed paste missing"
    os.write(master, b"\x03")
    buf += read_for(master, 0.15)

    # @README Tab completion (then Ctrl+C to clear)
    os.write(master, b"@README\t")
    buf += read_for(master, 0.3)
    assert "@README.md" in buf, "@README Tab completion missing"
    os.write(master, b"\x03")
    buf += read_for(master, 0.15)

    # Ctrl+O toggle expand/collapse
    os.write(master, b"\x0f")
    buf += read_for(master, 0.2)
    assert "collapse" in buf, "Ctrl+O toggle did not update footer"

    os.write(master, b"/sessions\r")
    buf += read_for(master, 0.2)
    assert "sessions" in buf.lower(), "/sessions output missing"

    os.write(master, f"/export {export_path}\r".encode())
    buf += read_for(master, 0.3)
    assert os.path.exists(export_path), "/export did not create markdown file"

    os.write(master, b"/copy\r")
    buf += read_for(master, 0.2)

    os.write(master, b"/diff\r")
    buf += read_for(master, 0.4)

    # Narrow resize (60x20) + larger resize (100x30)
    set_winsize(master, 20, 60)
    os.killpg(os.getpgid(proc.pid), signal.SIGWINCH)
    buf += read_for(master, 0.25)

    set_winsize(master, 30, 100)
    os.killpg(os.getpgid(proc.pid), signal.SIGWINCH)
    buf += read_for(master, 0.25)

    os.write(master, b"/clear\r")
    buf += read_for(master, 0.25)
    assert "cleared" in buf, "/clear confirmation missing in TUI"

    os.write(master, b"/exit\r")
    tail = read_for(master, 0.6)
    buf += tail
    os.close(master)

    rc = proc.wait(timeout=5)
    assert rc == 0, f"TUI exited with code {rc}"
    assert "\x1b[?1049l" in buf, "TUI did not restore alternate screen on exit"
    print("PTY command/vibe/resize/exit test PASSED.")

    # Test 2: Ctrl+D exit
    master2, slave2 = pty.openpty()
    set_winsize(slave2, 24, 80)
    proc2 = subprocess.Popen(
        [f"{root}/build/pico-agent", "cli", "--cwd", root],
        stdin=slave2,
        stdout=slave2,
        stderr=slave2,
        close_fds=True,
        preexec_fn=os.setsid,
        env=env,
    )
    os.close(slave2)
    out2 = read_for(master2, 0.4)
    os.write(master2, b"\x04")
    out2 += read_for(master2, 0.6)
    os.close(master2)
    rc2 = proc2.wait(timeout=5)
    assert rc2 == 0, f"TUI Ctrl+D exited with {rc2}"
    assert "\x1b[?1049l" in out2, "TUI did not restore terminal on Ctrl+D"
    print("PTY Ctrl+D exit test PASSED.")

    # Test 3: `exec` inside a PTY must NOT enter TUI alternate screen!
    master3, slave3 = pty.openpty()
    set_winsize(slave3, 24, 80)
    proc3 = subprocess.Popen(
        [f"{root}/build/pico-agent", "exec", "--config", "/nonexistent/ai.json", "hello"],
        stdin=slave3,
        stdout=slave3,
        stderr=slave3,
        close_fds=True,
        preexec_fn=os.setsid,
        env=env,
    )
    os.close(slave3)
    out3 = read_for(master3, 0.5)
    os.close(master3)
    rc3 = proc3.wait(timeout=5)
    assert rc3 != 0, "exec with nonexistent config should fail"
    assert "\x1b[?1049h" not in out3, "REGRESSION: exec entered TUI alternate screen on PTY!"
    assert "not readable" in out3 or "FATAL" in out3, f"unexpected exec error: {out3!r}"
    print("PTY exec non-TUI regression test PASSED.")
PY

echo "[3/6] Testing non-TTY plain REPL fallback & vibe commands..."
OUT_PLAIN="$(printf '/help\n/mode auto\n/status\n!echo plain_vibe_ok\n/sessions\n/exit\n' | ./build/pico-agent cli --cwd "$ROOT")"
echo "$OUT_PLAIN" | grep -q "pico-agent cli"
echo "$OUT_PLAIN" | grep -q -- "--plain"
echo "$OUT_PLAIN" | grep -q "Mode: auto"
echo "$OUT_PLAIN" | grep -q "Session:"
echo "$OUT_PLAIN" | grep -q "plain_vibe_ok"

echo "[4/6] Testing explicit --plain flag..."
OUT_FLAG="$(printf '/help\n/exit\n' | ./build/pico-agent cli --cwd "$ROOT" --plain)"
echo "$OUT_FLAG" | grep -q "pico-agent cli"

echo "[5/6] Testing exec/cli --help flags..."
./build/pico-agent cli --help | grep -q -- "--continue"
./build/pico-agent exec --help | grep -q -- "--auto"

echo "[6/6] Running E2E real-PTY + mock-LLM TUI suite..."
python3 "$ROOT/tests/verify_tui_e2e.py" "$ROOT"

echo "TUI & vibe-coding CLI verification PASSED."
