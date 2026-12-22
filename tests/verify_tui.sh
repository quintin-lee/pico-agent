#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

echo "[1/3] Testing full-screen TUI inside a real PTY..."
python3 - "$ROOT" <<'PY'
import fcntl
import os
import pty
import select
import signal
import struct
import subprocess
import sys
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

# Test 1: Full interactive command sequence + resize + /exit
master, slave = pty.openpty()
set_winsize(slave, 24, 80)
proc = subprocess.Popen(
    [f"{root}/build/pico-agent", "cli", "--cwd", root],
    stdin=slave,
    stdout=slave,
    stderr=slave,
    close_fds=True,
    preexec_fn=os.setsid,
)
os.close(slave)

buf = read_for(master, 0.5)
assert "\x1b[?1049h" in buf, "TUI did not enter alternate screen"
assert "pico-agent TUI" in buf, f"Missing TUI header: {buf[:300]!r}"
assert "workspace-write" in buf, "Missing default sandbox mode in header"
assert "on-request" in buf, "Missing default approval policy in header"

os.write(master, b"/help\r")
buf += read_for(master, 0.25)
assert "/sandbox" in buf and "PgUp/PgDn" in buf, "/help output missing in TUI"

os.write(master, b"/sandbox read-only\r")
buf += read_for(master, 0.25)
assert "read-only" in buf, "/sandbox update missing in TUI"

os.write(master, b"/approval never\r")
buf += read_for(master, 0.25)
assert "never" in buf, "/approval update missing in TUI"

os.write(master, b"/diff\r")
buf += read_for(master, 0.4)

# Resize PTY to 100x30 and send SIGWINCH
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
print("PTY command/resize/exit test PASSED.")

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
PY

echo "[2/3] Testing non-TTY plain REPL fallback..."
OUT_PLAIN="$(printf '/help\n/exit\n' | ./build/pico-agent cli --cwd "$ROOT")"
echo "$OUT_PLAIN" | grep -q "pico-agent cli"
echo "$OUT_PLAIN" | grep -q -- "--plain"

echo "[3/3] Testing explicit --plain flag..."
OUT_FLAG="$(printf '/help\n/exit\n' | ./build/pico-agent cli --cwd "$ROOT" --plain)"
echo "$OUT_FLAG" | grep -q "pico-agent cli"

echo "TUI verification PASSED."
