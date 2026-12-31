#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

# shellcheck source=tests/common/unit_test_helper.sh
source "$ROOT/tests/common/unit_test_helper.sh"

echo "[1/6] Compiling & running tests/unit/test_cli_vibe.c..."
TEST_BIN="/tmp/pico-test-cli-vibe"
pico_build_unit_test "$ROOT/tests/unit/test_cli_vibe.c" "$TEST_BIN"
"$TEST_BIN"
rm -f "$TEST_BIN"

echo "[1b/6] Compiling & running tests/unit/test_tui_mermaid.c..."
TEST_BIN="/tmp/pico-test-tui-mermaid"
pico_build_unit_test "$ROOT/tests/unit/test_tui_mermaid.c" "$TEST_BIN"
"$TEST_BIN"
rm -f "$TEST_BIN"

echo "[1c/6] Compiling & running tests/unit/test_tui_markdown_headings.c..."
TEST_BIN="/tmp/pico-test-tui-markdown-headings"
pico_build_unit_test "$ROOT/tests/unit/test_tui_markdown_headings.c" "$TEST_BIN"
"$TEST_BIN"
rm -f "$TEST_BIN"

echo "[1d/6] Compiling & running tests/unit/test_tui_markdown_enhance.c..."
TEST_BIN="/tmp/pico-test-tui-markdown-enhance"
pico_build_unit_test "$ROOT/tests/unit/test_tui_markdown_enhance.c" "$TEST_BIN"
"$TEST_BIN"
rm -f "$TEST_BIN"

echo "[1e/6] Compiling & running tests/unit/test_tui_banner.c..."
TEST_BIN="/tmp/pico-test-tui-banner"
pico_build_unit_test "$ROOT/tests/unit/test_tui_banner.c" "$TEST_BIN"
"$TEST_BIN"
rm -f "$TEST_BIN"

echo "[1f/6] Compiling & running tests/unit/test_tui_input_units.c..."
TEST_BIN="/tmp/pico-test-tui-input"
pico_build_unit_test "$ROOT/tests/unit/test_tui_input_units.c" "$TEST_BIN"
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
    env["PICO_AGENT_HOME"] = os.path.join(tmpdir, "home")
    env["PICO_AGENT_SESSION_DIR"] = os.path.join(tmpdir, "sessions")
    env.pop("DISPLAY", None)
    env.pop("WAYLAND_DISPLAY", None)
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
    assert "\x1b[?1000h" in buf, "Default TUI must enable SGR mouse capture"
    assert "\x1b[?1002h" in buf, "Default TUI must enable SGR button-event drag tracking"
    assert "\x1b[?1006h" in buf, "Default TUI must enable SGR mouse reporting"
    assert "\x1b[?2004h" in buf, "Bracketed paste should still be enabled"
    assert "\x1b[?1007l" in buf, "Default TUI must disable alternate-screen scroll (?1007l) when SGR mouse capture is on"
    assert "\x1b[?1007h" not in buf, "Default TUI must not enable alternate-screen scroll (?1007h) when SGR mouse capture is on"

    # Toggle SGR mouse capture live via /mouse off and /mouse on
    os.write(master, b"/mouse off\r")
    off_chunk = read_for(master, 0.25)
    buf += off_chunk
    assert "SGR mouse capture: OFF" in off_chunk, "/mouse off message missing"
    assert "\x1b[?1000l" in off_chunk, "/mouse off did not disable SGR mouse capture"
    assert "\x1b[?1002l" in off_chunk, "/mouse off did not disable SGR drag tracking"
    assert "\x1b[?1006l" in off_chunk, "/mouse off did not disable SGR mouse reporting"
    assert "\x1b[?1007h" in off_chunk, "/mouse off did not re-enable alternate-scroll (?1007h)"
    os.write(master, b"/mouse on\r")
    on_chunk = read_for(master, 0.25)
    buf += on_chunk
    assert "SGR mouse capture: ON" in on_chunk, "/mouse on message missing"
    assert "\x1b[?1000h" in on_chunk, "/mouse on did not enable SGR mouse capture"
    assert "\x1b[?1002h" in on_chunk, "/mouse on did not enable SGR drag tracking"
    assert "\x1b[?1006h" in on_chunk, "/mouse on did not enable SGR mouse reporting"
    assert "\x1b[?1007l" in on_chunk, "/mouse on did not disable alternate-scroll (?1007l)"

    # Real-PTY mouse drag selection + auto-copy via OSC52 (and plain click must not emit OSC52)
    import base64
    import re
    os.write(master, b"\x1b[<0;3;4M")
    read_for(master, 0.1)
    os.write(master, b"\x1b[<0;3;4m")
    click_chunk = read_for(master, 0.2)
    assert "\x1b]52;c;" not in click_chunk, f"Plain click must not copy to clipboard: {click_chunk!r}"

    # Find exact terminal row of a known visible transcript line from latest frame
    target_row = 4
    expected_snip = None
    rows_seen = re.findall(r"\x1b\[(\d+);1H\x1b\[2K([^\x1b]*(?:\x1b\[[0-9;]*m[^\x1b]*)*)", on_chunk)
    for rnum_s, rcontent in rows_seen:
        plain_r = re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", rcontent)
        rnum = int(rnum_s)
        if 3 <= rnum <= 18 and "SGR mouse capture: ON" in plain_r:
            target_row = rnum
            expected_snip = plain_r[2:24].rstrip()
            break
    os.write(master, f"\x1b[<0;3;{target_row}M".encode())
    read_for(master, 0.1)
    os.write(master, f"\x1b[<32;24;{target_row}M".encode())
    drag_chunk = read_for(master, 0.2)
    assert "\x1b[7m" in drag_chunk, f"Mouse drag did not render reverse-video highlight: {drag_chunk[:300]!r}"
    os.write(master, f"\x1b[<0;24;{target_row}m".encode())
    up_chunk = read_for(master, 0.25)
    m_osc = re.search(r"\x1b\]52;c;([A-Za-z0-9+/=]+)\x07", up_chunk)
    assert m_osc is not None, f"Mouse release did not emit OSC52 copy sequence: {up_chunk[:300]!r}"
    decoded_clip = base64.b64decode(m_osc.group(1)).decode("utf-8", errors="replace")
    assert len(decoded_clip) > 0, "Decoded OSC52 clipboard text is empty"
    assert "Copied " in up_chunk, f"Footer toast missing after mouse auto-copy: {up_chunk[:300]!r}"
    if expected_snip is not None:
        assert expected_snip in decoded_clip, f"Expected {expected_snip!r} in {decoded_clip!r}"

    # Drag away then back to anchor must NOT copy anything
    os.write(master, f"\x1b[<0;3;{target_row}M".encode())
    read_for(master, 0.08)
    os.write(master, f"\x1b[<32;12;{target_row}M".encode())
    read_for(master, 0.08)
    os.write(master, f"\x1b[<32;3;{target_row}M".encode())
    read_for(master, 0.08)
    os.write(master, f"\x1b[<0;3;{target_row}m".encode())
    back_chunk = read_for(master, 0.2)
    assert "\x1b]52;c;" not in back_chunk, f"Drag back to anchor must not copy: {back_chunk!r}"

    # Double-click on word "capture" on target_row copies exact word
    if expected_snip is not None:
        word_pos = None
        for rnum_s, rcontent in rows_seen:
            if int(rnum_s) == target_row:
                plain_r = re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", rcontent)
                idx_w = plain_r.find("capture")
                if idx_w >= 0:
                    word_pos = idx_w + 1
                break
        if word_pos is not None:
            os.write(master, f"\x1b[<0;{word_pos};{target_row}M".encode())
            read_for(master, 0.05)
            os.write(master, f"\x1b[<0;{word_pos};{target_row}m".encode())
            read_for(master, 0.05)
            os.write(master, f"\x1b[<0;{word_pos};{target_row}M".encode())
            read_for(master, 0.05)
            os.write(master, f"\x1b[<0;{word_pos};{target_row}m".encode())
            dclk_chunk = read_for(master, 0.25)
            m_dclk = re.search(r"\x1b\]52;c;([A-Za-z0-9+/=]+)\x07", dclk_chunk)
            assert m_dclk is not None, f"Double-click did not emit OSC52 copy: {dclk_chunk[:300]!r}"
            dclk_text = base64.b64decode(m_dclk.group(1)).decode("utf-8", errors="replace")
            assert dclk_text == "capture", f"Double-click copied {dclk_text!r}, expected 'capture'"
            buf += dclk_chunk

    buf += drag_chunk + up_chunk + back_chunk

    # Shift+Tab cycles mode: EDIT -> AUTO -> PLAN -> EDIT
    os.write(master, b"\x1b[Z")
    buf += read_for(master, 0.25)
    assert "AUTO" in buf, "Shift+Tab did not switch to AUTO mode"

    os.write(master, b"/help\r")
    buf += read_for(master, 0.25)
    assert "/sandbox" in buf and "PgUp/PgDn" in buf, "/help output missing in TUI"

    os.write(master, b"/debug-config\r")
    buf += read_for(master, 0.25)
    assert "Config layers:" in buf and "Trust:" in buf, "/debug-config output missing in TUI"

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

    os.write(master, b"/plan\r")
    buf += read_for(master, 0.25)
    assert "Mode set to PLAN" in buf, "/plan did not switch to PLAN mode"

    os.write(master, b"/personality terse\r")
    buf += read_for(master, 0.25)
    assert "Personality set to 'terse'" in buf, "/personality terse failed"

    os.write(master, b"/status\r")
    buf += read_for(master, 0.25)
    assert "terse" in buf, "/status did not show personality"

    os.write(master, b"/features\r")
    buf += read_for(master, 0.25)
    assert "Feature Flags" in buf, "/features modal did not open"
    os.write(master, b" ")
    buf += read_for(master, 0.2)
    os.write(master, b"\x1b")
    read_for(master, 0.15)

    os.write(master, b"/hooks\r")
    buf += read_for(master, 0.25)
    assert "Lifecycle hooks:" in buf, "/hooks output missing"

    os.write(master, b"/theme nord\r")
    buf += read_for(master, 0.2)
    assert "Theme set to 'nord'" in buf, "/theme nord failed"

    os.write(master, b"/theme list\r")
    tlist_chunk = read_for(master, 0.25)
    buf += tlist_chunk
    for tname in ("dracula", "tokyonight", "catppuccin", "gruvbox", "light", "mono"):
        assert tname in tlist_chunk, f"/theme list missing {tname}"

    os.write(master, b"/theme dracula\r")
    tdrac_chunk = read_for(master, 0.25)
    buf += tdrac_chunk
    assert "Theme set to 'dracula'" in tdrac_chunk, "/theme dracula failed"
    # In PLAN (read-only) mode, header/prompt use th->info (117) and divider/system use th->muted (103)
    assert "38;5;117m" in tdrac_chunk and "38;5;103m" in tdrac_chunk, "dracula ANSI palette missing after /theme dracula"
    import json
    cfg_json_path = os.path.join(env["PICO_AGENT_HOME"], "config.json")
    with open(cfg_json_path, "r", encoding="utf-8") as cf:
        persisted_cfg = json.load(cf)
    assert persisted_cfg.get("tui_theme") == "dracula", f"tui_theme not persisted: {persisted_cfg}"

    # Open /theme modal (uses th->accent_bold = 141 for dracula), move selection to preview tokyonight (111), then Esc to revert
    os.write(master, b"/theme\r")
    tmod_chunk = read_for(master, 0.25)
    assert "Select Theme" in tmod_chunk, "/theme modal did not open"
    assert "●" in tmod_chunk, "/theme modal missing color swatches"
    assert "38;5;141m" in tmod_chunk, "dracula accent missing in /theme modal"
    os.write(master, b"\x1b[B")  # down arrow -> tokyonight preview
    tprev_chunk = read_for(master, 0.2)
    assert "38;5;111m" in tprev_chunk, "live preview did not apply tokyonight accent"
    os.write(master, b"\x1b")  # Esc -> cancel and revert to dracula
    trev_chunk = read_for(master, 0.2)
    assert "38;5;117m" in trev_chunk and "38;5;111m" not in trev_chunk.split("Select Theme")[-1], "Esc did not revert live preview back to dracula"
    buf += tmod_chunk + tprev_chunk + trev_chunk

    os.write(master, b"/statusline tokens\r")
    buf += read_for(master, 0.2)
    assert "Statusline tokens: off" in buf, "/statusline tokens failed"

    os.write(master, b"/find pico\r")
    buf += read_for(master, 0.2)
    assert "match(es) for 'pico'" in buf, "/find pico failed"

    os.write(master, b"\x06")
    buf += read_for(master, 0.2)
    assert "Search Transcript" in buf, "Ctrl+F modal did not open"
    os.write(master, b"\x1b")
    read_for(master, 0.15)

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
    assert "\x1b[?1007h" in buf, "TUI did not restore alternate-screen scroll mode on exit"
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
    assert "\x1b[?1007h" in out2, "TUI Ctrl+D did not restore alternate-screen scroll mode"
    print("PTY Ctrl+D exit test PASSED.")

    # Test 2b: Opt-out SGR mouse reporting with -c tui_mouse_scroll=false
    master2b, slave2b = pty.openpty()
    set_winsize(slave2b, 24, 80)
    proc2b = subprocess.Popen(
        [f"{root}/build/pico-agent", "cli", "--cwd", root, "-c", "tui_mouse_scroll=false"],
        stdin=slave2b,
        stdout=slave2b,
        stderr=slave2b,
        close_fds=True,
        preexec_fn=os.setsid,
        env=env,
    )
    os.close(slave2b)
    out2b = read_for(master2b, 0.5)
    assert "\x1b[?1049h" in out2b, "Opt-out TUI did not enter alternate screen"
    assert "\x1b[?1007h" in out2b, "Opt-out TUI did not enable alternate-screen scroll (?1007h)"
    assert "\x1b[?1000h" not in out2b and "\x1b[?1002h" not in out2b and "\x1b[?1006h" not in out2b, "Opt-out TUI must not enable mouse reporting"
    assert "pico-agent TUI" in out2b, "Opt-out TUI did not render header"
    os.write(master2b, b"/exit\r")
    tail2b = read_for(master2b, 0.6)
    out2b += tail2b
    os.close(master2b)
    rc2b = proc2b.wait(timeout=5)
    assert rc2b == 0, f"Opt-out TUI exited with {rc2b}"
    assert "\x1b[?1049l" in out2b and "\x1b[?1002l" in out2b and "\x1b[?1006l" in out2b, "Opt-out TUI did not restore terminal"
    print("PTY opt-out mouse reporting test PASSED.")

    # Test 2c: Ctrl+Z suspend (SIGSTOP) & SIGCONT resume
    import signal
    master2c, slave2c = pty.openpty()
    set_winsize(slave2c, 24, 80)
    proc2c = subprocess.Popen(
        [f"{root}/build/pico-agent", "cli", "--cwd", root],
        stdin=slave2c,
        stdout=slave2c,
        stderr=slave2c,
        close_fds=True,
        preexec_fn=os.setsid,
        env=env,
    )
    os.close(slave2c)
    out2c = read_for(master2c, 0.5)
    assert "\x1b[?1049h" in out2c, "TUI did not enter alt screen before Ctrl+Z"
    os.write(master2c, b"\x1a")
    stopped = False
    for _ in range(30):
        wpid, wst = os.waitpid(proc2c.pid, os.WUNTRACED | os.WNOHANG)
        if wpid == proc2c.pid and os.WIFSTOPPED(wst):
            stopped = True
            break
        time.sleep(0.05)
    assert stopped, "TUI did not suspend on Ctrl+Z"
    out2c += read_for(master2c, 0.2)
    assert "\x1b[?1049l" in out2c, "TUI did not restore terminal before suspending"
    os.kill(proc2c.pid, signal.SIGCONT)
    resumed_out = read_for(master2c, 0.4)
    assert "\x1b[?1049h" in resumed_out, "TUI did not re-enter alt screen after SIGCONT"
    os.write(master2c, b"/exit\r")
    resumed_out += read_for(master2c, 0.6)
    os.close(master2c)
    rc2c = proc2c.wait(timeout=5)
    assert rc2c == 0, f"TUI after SIGCONT exited with {rc2c}"
    print("PTY Ctrl+Z suspend/resume test PASSED.")

    # Test 2d: --no-alt-screen inline mode must NOT emit ?1049h / ?1049l
    master2d, slave2d = pty.openpty()
    set_winsize(slave2d, 24, 80)
    proc2d = subprocess.Popen(
        [f"{root}/build/pico-agent", "cli", "--cwd", root, "--no-alt-screen"],
        stdin=slave2d,
        stdout=slave2d,
        stderr=slave2d,
        close_fds=True,
        preexec_fn=os.setsid,
        env=env,
    )
    os.close(slave2d)
    out2d = read_for(master2d, 0.5)
    os.write(master2d, b"/exit\r")
    out2d += read_for(master2d, 0.6)
    os.close(master2d)
    rc2d = proc2d.wait(timeout=5)
    assert rc2d == 0, f"--no-alt-screen TUI exited with {rc2d}"
    assert "\x1b[?1049h" not in out2d and "\x1b[?1049l" not in out2d, "--no-alt-screen must not emit alt-screen sequences"
    print("PTY --no-alt-screen test PASSED.")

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

assert_cmd_contains() {
  local pat="$1"
  shift
  local out
  out="$("$@")"
  grep -q -- "$pat" <<<"$out"
}

echo "[3/6] Testing non-TTY plain REPL fallback & vibe commands..."
OUT_PLAIN="$(printf '/help\n/mode auto\n/status\n!echo plain_vibe_ok\n/sessions\n/exit\n' | ./build/pico-agent cli --cwd "$ROOT")"
grep -q "pico-agent cli" <<<"$OUT_PLAIN"
grep -q -- "--plain" <<<"$OUT_PLAIN"
grep -q "Mode: auto" <<<"$OUT_PLAIN"
grep -q "Session:" <<<"$OUT_PLAIN"
grep -q "plain_vibe_ok" <<<"$OUT_PLAIN"

echo "[4/6] Testing explicit --plain flag..."
OUT_FLAG="$(printf '/help\n/exit\n' | ./build/pico-agent cli --cwd "$ROOT" --plain)"
grep -q "pico-agent cli" <<<"$OUT_FLAG"

echo "[5/6] Testing exec/cli/resume/fork/review/mcp --help, mcp CRUD, and exec automation..."
assert_cmd_contains "--continue" ./build/pico-agent cli --help
assert_cmd_contains "--output-schema" ./build/pico-agent exec --help
assert_cmd_contains "--last" ./build/pico-agent resume --help
assert_cmd_contains "--last" ./build/pico-agent fork --help
assert_cmd_contains "--uncommitted" ./build/pico-agent review --help
assert_cmd_contains "add" ./build/pico-agent mcp --help
assert_cmd_contains "--env-policy" ./build/pico-agent sandbox --help
assert_cmd_contains "profiles" ./build/pico-agent config --help
assert_cmd_contains "sessions" ./build/pico-agent completion bash
assert_cmd_contains "config" ./build/pico-agent completion zsh
assert_cmd_contains "apply" ./build/pico-agent completion fish
assert_cmd_contains "--check" ./build/pico-agent apply --help
assert_cmd_contains "rename" ./build/pico-agent sessions --help
assert_cmd_contains "--bearer-env" ./build/pico-agent mcp --help
assert_cmd_contains "trust" ./build/pico-agent config --help

python3 - "$ROOT" <<'PY'
import json
import os
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, HTTPServer

root = sys.argv[1]
bin_path = f"{root}/build/pico-agent"

with tempfile.TemporaryDirectory(prefix="pico-p3-test-") as td:
    env = os.environ.copy()
    env["PICO_AGENT_HOME"] = os.path.join(td, "home")
    env["PICO_AGENT_SESSION_DIR"] = os.path.join(td, "sessions")
    env["PICO_AGENT_AI_ALLOW_LOCAL"] = "1"

    # mcp add / list / remove
    r = subprocess.run([bin_path, "mcp", "add", "demo", "--url", "http://127.0.0.1:9999/mcp"], env=env, capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    r = subprocess.run([bin_path, "mcp", "list"], env=env, capture_output=True, text=True)
    assert r.returncode == 0 and "demo" in r.stdout and "http" in r.stdout, r.stdout
    r = subprocess.run([bin_path, "mcp", "remove", "demo"], env=env, capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    r = subprocess.run([bin_path, "mcp", "list"], env=env, capture_output=True, text=True)
    assert "No local MCP servers" in r.stdout, r.stdout

    # Local mock OpenAI server for exec -o / --output-schema / exec resume --last / review / --search / -i / notify
    seen_msgs = []
    saw_web_search_tool = []
    saw_vision_image = []
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass
        def do_POST(self):
            ln = int(self.headers.get("Content-Length", "0"))
            body = json.loads(self.rfile.read(ln).decode("utf-8"))
            msgs = body.get("messages", [])
            # Detect vision request
            has_img = False
            for m in msgs:
                c = m.get("content")
                if isinstance(c, list) and any(isinstance(p, dict) and p.get("type") == "image_url" for p in c):
                    has_img = True
            if has_img:
                saw_vision_image.append(True)
                resp = {
                    "id": "vis-1",
                    "object": "chat.completion",
                    "choices": [{"index": 0, "message": {"role": "assistant", "content": "MOCK_IMAGE_DESC_OK"}, "finish_reason": "stop"}],
                    "usage": {"prompt_tokens": 5, "completion_tokens": 5, "total_tokens": 10},
                }
                raw = json.dumps(resp).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(raw)))
                self.end_headers()
                self.wfile.write(raw)
                return
            tools = body.get("tools") or []
            if any(isinstance(t, dict) and t.get("function", {}).get("name") == "web_search" for t in tools):
                saw_web_search_tool.append(True)
            seen_msgs.append(msgs)
            if len(seen_msgs) == 1:
                text = '{"status":"ok","count":2}'
            elif len(seen_msgs) == 2:
                text = "RESUMED_TURN_OK"
            elif len(seen_msgs) == 3:
                text = "REVIEW_FINDINGS_OK"
            elif len(seen_msgs) == 4:
                text = "SEARCH_IMG_NOTIFY_OK"
            elif len(seen_msgs) == 5:
                # First response intentionally violates schema to trigger auto-repair
                text = 'not valid json at all'
            elif len(seen_msgs) == 6:
                text = '{"status":"repaired","count":3}'
            else:
                text = "PROMPT_EXPAND_OK"
            if body.get("stream"):
                ev = {
                    "id": "cmpl-1",
                    "object": "chat.completion.chunk",
                    "choices": [{"index": 0, "delta": {"role": "assistant", "content": text}, "finish_reason": None}],
                }
                done_ev = {
                    "id": "cmpl-1",
                    "object": "chat.completion.chunk",
                    "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}],
                    "usage": {"prompt_tokens": 10, "completion_tokens": 5, "total_tokens": 15},
                }
                raw = (f"data: {json.dumps(ev)}\n\ndata: {json.dumps(done_ev)}\n\ndata: [DONE]\n\n").encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Content-Length", str(len(raw)))
                self.end_headers()
                self.wfile.write(raw)
                return
            resp = {
                "id": "cmpl-1",
                "object": "chat.completion",
                "choices": [{"index": 0, "message": {"role": "assistant", "content": text}, "finish_reason": "stop"}],
                "usage": {"prompt_tokens": 10, "completion_tokens": 5, "total_tokens": 15},
            }
            raw = json.dumps(resp).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)

    srv = HTTPServer(("127.0.0.1", 0), Handler)
    port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()
    try:
        ai_cfg = os.path.join(td, "ai.json")
        with open(ai_cfg, "w") as f:
            json.dump({
                "default_provider": "mock",
                "default_model": "mock-m",
                "providers": [{"id": "mock", "driver": "openai", "api_key": "sk-mock", "base_url": f"http://127.0.0.1:{port}/v1", "models": ["mock-m"]}],
            }, f)
        ws = os.path.join(td, "ws")
        os.makedirs(ws, exist_ok=True)
        schema = os.path.join(td, "schema.json")
        with open(schema, "w") as f:
            json.dump({"type": "object", "required": ["status", "count"]}, f)
        out1 = os.path.join(td, "out1.txt")
        r = subprocess.run([bin_path, "exec", "-C", ws, "--config", ai_cfg, "-o", out1, "--output-schema", schema, "return json"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, f"exec schema failed: {r.stderr}\n{r.stdout}"
        assert json.loads(open(out1).read())["status"] == "ok"

        out2 = os.path.join(td, "out2.txt")
        r = subprocess.run([bin_path, "exec", "resume", "--last", "-C", ws, "--config", ai_cfg, "-o", out2, "follow up"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, f"exec resume failed: {r.stderr}\n{r.stdout}"
        assert "RESUMED_TURN_OK" in open(out2).read()
        assert any("return json" in (m.get("content") or "") for m in seen_msgs[1]), "exec resume did not carry prior history!"

        out3 = os.path.join(td, "out3.txt")
        r = subprocess.run([bin_path, "review", "--uncommitted", "-C", ws, "--config", ai_cfg, "-o", out3], env=env, capture_output=True, text=True)
        assert r.returncode == 0, f"review failed: {r.stderr}\n{r.stdout}"
        assert "REVIEW_FINDINGS_OK" in open(out3).read()

        # sandbox subcommand & secret scrubbing
        env_sb = env.copy()
        env_sb["AI_API_KEY"] = "secret123"
        r = subprocess.run([bin_path, "sandbox", "-C", ws, "-s", "read-only", "--", "echo", "sandbox_ok"], env=env_sb, capture_output=True, text=True)
        assert r.returncode == 0 and "sandbox_ok" in r.stdout, r.stderr + r.stdout
        r = subprocess.run([bin_path, "sandbox", "-C", ws, "-s", "workspace-write", "--", "sh", "-c", 'echo "k=$AI_API_KEY"'], env=env_sb, capture_output=True, text=True)
        assert r.returncode == 0 and "k=" in r.stdout and "secret123" not in r.stdout, r.stdout

        # config set / show --json / profiles
        r = subprocess.run([bin_path, "config", "set", "model", "gpt-5-codex"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([bin_path, "config", "show", "-C", ws, "--json"], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and json.loads(r.stdout)["model"] == "gpt-5-codex", r.stdout
        r = subprocess.run([bin_path, "config", "profiles", "-C", ws], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr

        # config tui_mouse_scroll bool default/set/get/show
        r = subprocess.run([bin_path, "config", "get", "tui_mouse_scroll", "-C", ws], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and r.stdout.strip() == "true", r.stdout
        r = subprocess.run([bin_path, "config", "set", "tui_mouse_scroll", "false"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([bin_path, "config", "get", "tui_mouse_scroll", "-C", ws], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and r.stdout.strip() == "false", r.stdout
        r = subprocess.run([bin_path, "config", "show", "-C", ws, "--json"], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and json.loads(r.stdout)["tui_mouse_scroll"] is False, r.stdout
        r = subprocess.run([bin_path, "config", "show", "-C", ws], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and "tui_mouse_scroll:" in r.stdout and "off" in r.stdout, r.stdout
        r = subprocess.run([bin_path, "config", "set", "tui_mouse_scroll", "true"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([bin_path, "config", "get", "tui_mouse_scroll", "-C", ws], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and r.stdout.strip() == "true", r.stdout
        r = subprocess.run([bin_path, "config", "show", "-C", ws, "--json"], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and json.loads(r.stdout)["tui_mouse_scroll"] is True, r.stdout
        r = subprocess.run([bin_path, "config", "show", "-C", ws], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and "tui_mouse_scroll:" in r.stdout and "on" in r.stdout, r.stdout

        # Phase 2 Codex config keys: model_verbosity, project_doc_max_bytes, history_persistence, sandbox_network_access
        for k, v in [("model_verbosity", "high"), ("project_doc_max_bytes", "16384"),
                     ("history_persistence", "none"), ("sandbox_network_access", "true")]:
            r = subprocess.run([bin_path, "config", "set", k, v], env=env, capture_output=True, text=True)
            assert r.returncode == 0, f"{k}={v}: {r.stderr}"
            r = subprocess.run([bin_path, "config", "get", k, "-C", ws], env=env, capture_output=True, text=True)
            assert r.returncode == 0 and r.stdout.strip() == v, f"get {k}: {r.stdout}"
        r = subprocess.run([bin_path, "config", "show", "-C", ws, "--json"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        cj = json.loads(r.stdout)
        assert cj["model_verbosity"] == "high" and cj["project_doc_max_bytes"] == 16384
        assert cj["history_persistence"] == "none" and cj["sandbox_network_access"] is True
        r = subprocess.run([bin_path, "config", "set", "sandbox_network_access", "false"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([bin_path, "config", "set", "history_persistence", "save-all"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr

        # apply subcommand (Codex *** Begin Patch)
        patch_text = "*** Begin Patch\n*** Add File: applied.txt\n+hello_from_apply\n*** End Patch\n"
        r = subprocess.run([bin_path, "apply", "-C", ws, "-"], input=patch_text, env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr + r.stdout
        assert open(os.path.join(ws, "applied.txt")).read().strip() == "hello_from_apply"

        # exec --search -i <png> -c notify=...
        img_path = os.path.join(ws, "sample.png")
        with open(img_path, "wb") as f:
            f.write(b"\x89PNG\r\n\x1a\n\x00\x00\x00\x0dIHDR")
        notify_out = os.path.join(td, "notify.json")
        out4 = os.path.join(td, "out4.txt")
        r = subprocess.run(
            [bin_path, "exec", "-C", ws, "--config", ai_cfg, "--search", "-i", img_path,
             "-c", f'notify=printf "%s" "$1" > {notify_out}', "-o", out4, "inspect image"],
            env=env, capture_output=True, text=True,
        )
        assert r.returncode == 0, f"exec --search -i notify failed: {r.stderr}\n{r.stdout}"
        assert "SEARCH_IMG_NOTIFY_OK" in open(out4).read()
        assert saw_web_search_tool, "web_search tool was not injected when --search was set"
        assert saw_vision_image, "vision request was not sent when -i was set"
        assert os.path.exists(notify_out) and json.loads(open(notify_out).read())["event"] == "turn_complete"

        # sessions list / show / rename / export / delete
        r = subprocess.run([bin_path, "sessions", "list", "--all", "--json"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        slist = json.loads(r.stdout)
        assert len(slist) >= 1
        sid0 = slist[0]["id"]
        r = subprocess.run([bin_path, "sessions", "rename", sid0, "RenamedSession"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([bin_path, "sessions", "show", sid0, "--json"], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and json.loads(r.stdout)["title"] == "RenamedSession", r.stdout
        exp_md = os.path.join(td, "exported.md")
        r = subprocess.run([bin_path, "sessions", "export", sid0, exp_md], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and os.path.exists(exp_md), r.stderr
        # Phase 3: sessions search & prune
        r = subprocess.run([bin_path, "sessions", "search", "RenamedSession", "--all", "--json"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        sr = json.loads(r.stdout)
        assert len(sr) == 1 and sr[0]["id"] == sid0 and sr[0]["matched_in"] == "title", sr
        r = subprocess.run([bin_path, "sessions", "prune", "--keep", "0", "--all", "--dry-run", "--json"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        pj = json.loads(r.stdout)
        assert pj["dry_run"] is True and pj["pruned_count"] >= 1, pj
        r = subprocess.run([bin_path, "sessions", "prune", "--keep", "0", "--all", "--json"], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and json.loads(r.stdout)["pruned_count"] >= 1, r.stderr

        # Phase 3: execpolicy validate (.rules match/not_match)
        good_r = os.path.join(td, "good.rules")
        with open(good_r, "w") as f:
            f.write('prefix_rule(pattern=["git","status"], decision="allow", match=["git status -s"], not_match=["git push"])\n')
        bad_r = os.path.join(td, "bad.rules")
        with open(bad_r, "w") as f:
            f.write('prefix_rule(pattern=["git","status"], decision="allow", match=["git push"])\n')
        r = subprocess.run([bin_path, "execpolicy", "validate", "--rules", good_r, "--json"], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and json.loads(r.stdout)["ok"] is True and json.loads(r.stdout)["passed"] == 2, r.stdout
        r = subprocess.run([bin_path, "execpolicy", "validate", "--rules", bad_r, "--json"], env=env, capture_output=True, text=True)
        assert r.returncode != 0 and json.loads(r.stdout)["ok"] is False and json.loads(r.stdout)["failed"] == 1, r.stdout

        # Phase 3: completion scripts include new sub-actions
        for sh in ("bash", "zsh", "fish"):
            r = subprocess.run([bin_path, "completion", sh], env=env, capture_output=True, text=True)
            assert r.returncode == 0 and "prune" in r.stdout and "read-resource" in r.stdout and "validate" in r.stdout, f"completion {sh}: {r.stdout}"

        # Phase 3: mcp tools / resources / read-resource
        mscript = os.path.join(td, "mcp_cli_mock.py")
        with open(mscript, "w") as f:
            f.write(
                "import json, sys\n"
                "for line in sys.stdin:\n"
                "    line = line.strip()\n"
                "    if not line: continue\n"
                "    m = json.loads(line)\n"
                "    mid = m.get('id')\n"
                "    if mid is None: continue\n"
                "    meth = m.get('method')\n"
                "    if meth == 'initialize':\n"
                "        res = {'protocolVersion':'2024-11-05','capabilities':{'tools':{},'resources':{}},'serverInfo':{'name':'cm','version':'1.0'}}\n"
                "    elif meth == 'tools/list':\n"
                "        res = {'tools':[{'name':'hello_tool','description':'hi','inputSchema':{'type':'object'}}]}\n"
                "    elif meth == 'resources/list':\n"
                "        res = {'resources':[{'uri':'doc://readme','name':'readme','mimeType':'text/plain'}]}\n"
                "    elif meth == 'resources/read':\n"
                "        res = {'contents':[{'uri':m['params']['uri'],'text':'CLI_MCP_RES_OK'}]}\n"
                "    else:\n"
                "        res = {}\n"
                "    sys.stdout.write(json.dumps({'jsonrpc':'2.0','id':mid,'result':res}) + '\\n')\n"
                "    sys.stdout.flush()\n"
            )
        r = subprocess.run([bin_path, "mcp", "add", "cli_mock", "--", "python3", mscript], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([bin_path, "mcp", "tools", "cli_mock", "-C", ws, "--json"], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and "hello_tool" in json.loads(r.stdout)["tools"], r.stdout
        r = subprocess.run([bin_path, "mcp", "resources", "cli_mock", "-C", ws, "--json"], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and "doc://readme" in r.stdout, r.stdout
        r = subprocess.run([bin_path, "mcp", "read-resource", "cli_mock", "doc://readme", "-C", ws], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and "CLI_MCP_RES_OK" in r.stdout, r.stdout
        subprocess.run([bin_path, "mcp", "remove", "cli_mock"], env=env, capture_output=True, text=True)

        # mcp add --env --header --bearer-env --timeout / get / disable / enable
        r = subprocess.run(
            [bin_path, "mcp", "add", "secure_srv", "--env", "FOO=BAR", "--bearer-env", "MY_MCP_TOK", "--timeout", "9000", "--url", "http://127.0.0.1:9998/mcp"],
            env=env, capture_output=True, text=True,
        )
        assert r.returncode == 0, r.stderr
        r = subprocess.run([bin_path, "mcp", "get", "secure_srv"], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and json.loads(r.stdout)["timeout_ms"] == 9000, r.stdout
        r = subprocess.run([bin_path, "mcp", "disable", "secure_srv"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([bin_path, "mcp", "get", "secure_srv"], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and json.loads(r.stdout)["enabled"] is False, r.stdout
        r = subprocess.run([bin_path, "mcp", "enable", "secure_srv"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([bin_path, "mcp", "remove", "secure_srv"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr

        # config get / unset / trust / untrust / rules
        r = subprocess.run([bin_path, "config", "get", "model", "-C", ws], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and r.stdout.strip() == "gpt-5-codex", r.stdout
        r = subprocess.run([bin_path, "config", "unset", "model"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([bin_path, "config", "untrust", "-C", ws], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([bin_path, "config", "get", "trust_level", "-C", ws], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and r.stdout.strip() == "untrusted", r.stdout
        r = subprocess.run([bin_path, "config", "trust", "-C", ws], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([bin_path, "config", "get", "trust_level", "-C", ws], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and r.stdout.strip() == "trusted", r.stdout
        r = subprocess.run([bin_path, "config", "rules", "add", "allow", "git status"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([bin_path, "config", "rules", "list", "-C", ws], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and "git status" in r.stdout, r.stdout
        r = subprocess.run([bin_path, "config", "rules", "remove", "git status"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr

        # apply --check --stat must NOT write file
        chk_patch = "*** Begin Patch\n*** Add File: should_not_exist.txt\n+dry\n*** End Patch\n"
        r = subprocess.run([bin_path, "apply", "-C", ws, "--check", "--stat", "-"], input=chk_patch, env=env, capture_output=True, text=True)
        assert r.returncode == 0 and "checked" in r.stdout, r.stderr + r.stdout
        assert not os.path.exists(os.path.join(ws, "should_not_exist.txt"))

        # exec --output-schema auto-repair retry (msg 5 fails, msg 6 repairs)
        out5 = os.path.join(td, "out5.txt")
        r = subprocess.run([bin_path, "exec", "-C", ws, "--config", ai_cfg, "--skip-git-repo-check", "-o", out5, "--output-schema", schema, "trigger repair"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, f"exec auto-repair failed: {r.stderr}\n{r.stdout}"
        assert json.loads(open(out5).read())["status"] == "repaired"

        # exec /prompts:<name> expansion (msg 7)
        pr_dir = os.path.join(env["PICO_AGENT_HOME"], "prompts")
        os.makedirs(pr_dir, exist_ok=True)
        with open(os.path.join(pr_dir, "greet.md"), "w") as f:
            f.write("---\ndescription: sample greeting\n---\nGREET_MARKER $1\n")
        out6 = os.path.join(td, "out6.txt")
        r = subprocess.run([bin_path, "exec", "-C", ws, "--config", ai_cfg, "--skip-git-repo-check", "-o", out6, "/prompts:greet WORLD"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, f"exec prompt expand failed: {r.stderr}\n{r.stdout}"
        assert any("GREET_MARKER WORLD" in (m.get("content") or "") for m in seen_msgs[-1]), "prompt template did not expand!"

        # --version / -V
        r = subprocess.run([bin_path, "--version"], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and "pico-agent 0.2.0" in r.stdout, r.stdout
        r = subprocess.run([bin_path, "-V"], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and "pico-agent 0.2.0" in r.stdout, r.stdout

        # execpolicy check --json
        r = subprocess.run([bin_path, "execpolicy", "check", "-C", ws, "--json", "--", "git", "status"], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and json.loads(r.stdout)["decision"] == "allow", r.stdout + r.stderr
        r = subprocess.run([bin_path, "execpolicy", "check", "-C", ws, "--json", "--", "curl", "https://example.com"], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and json.loads(r.stdout)["decision"] == "prompt", r.stdout + r.stderr
        r = subprocess.run([bin_path, "execpolicy", "check", "-C", ws, "--rule", "forbid:npm publish", "--json", "--", "npm", "publish"], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and json.loads(r.stdout)["decision"] == "forbid", r.stdout + r.stderr

        # execpolicy check --rules <file> (Codex prefix_rule + justification)
        rfile = os.path.join(td, "custom.rules")
        with open(rfile, "w") as f:
            f.write('prefix_rule(pattern=["cargo", ["check", "test"]], decision="allow", justification="Safe cargo")\n'
                    'prefix_rule(pattern=["npm", "publish"], decision="forbidden", justification="Blocked release")\n')
        r = subprocess.run([bin_path, "execpolicy", "check", "-C", ws, "--rules", rfile, "--json", "--", "cargo", "test"], env=env, capture_output=True, text=True)
        j = json.loads(r.stdout)
        assert r.returncode == 0 and j["decision"] == "allow" and j["justification"] == "Safe cargo", r.stdout + r.stderr
        r = subprocess.run([bin_path, "execpolicy", "check", "-C", ws, "--rules", rfile, "--json", "--", "bash", "-c", "npm publish"], env=env, capture_output=True, text=True)
        j = json.loads(r.stdout)
        assert r.returncode == 0 and j["decision"] == "forbid" and j["justification"] == "Blocked release", r.stdout + r.stderr

        # login --with-api-key, auth status --json (masked), logout
        r = subprocess.run([bin_path, "login", "--with-api-key", "--provider", "openai", "--model", "gpt-5-codex"], input="sk-test-secret-9876\n", env=env, capture_output=True, text=True)
        assert r.returncode == 0 and "sk-...9876" in r.stdout and "secret" not in r.stdout, r.stdout + r.stderr
        r = subprocess.run([bin_path, "auth", "status", "--json"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        ast = json.loads(r.stdout)
        assert ast["default_provider"] == "openai" and "sk-test-secret-9876" not in r.stdout
        assert any(p["provider"] == "openai" and p["key_preview"] == "sk-...9876" for p in ast["providers"])
        r = subprocess.run([bin_path, "logout", "--provider", "openai"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([bin_path, "auth", "status", "--json"], env=env, capture_output=True, text=True)
        assert len(json.loads(r.stdout)["providers"]) == 0

        # features list/enable/disable
        r = subprocess.run([bin_path, "features", "enable", "web_search"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([bin_path, "features", "list", "-C", ws, "--json"], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and json.loads(r.stdout)["web_search"] is True, r.stdout
        r = subprocess.run([bin_path, "features", "disable", "web_search"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([bin_path, "features", "list", "-C", ws, "--json"], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and json.loads(r.stdout)["web_search"] is False, r.stdout

        # shell completions include new subcommands
        for sh in ("bash", "zsh", "fish"):
            r = subprocess.run([bin_path, "completion", sh], env=env, capture_output=True, text=True)
            assert r.returncode == 0 and "mcp-server" in r.stdout and "execpolicy" in r.stdout and "features" in r.stdout and "login" in r.stdout and "doctor" in r.stdout, f"{sh}: {r.stdout}"

        # doctor --json
        r = subprocess.run([bin_path, "doctor", "-C", ws, "--json"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        doc = json.loads(r.stdout)
        for k in ("version", "bwrap_available", "trust_level", "exec_policy_rules_count", "skills_count", "mcp_servers_count", "subagent_defs_count", "subagent_limits"):
            assert k in doc, f"doctor missing {k}: {doc}"

        # agents subcommand: list --json, show explorer, create custom-check
        r = subprocess.run([bin_path, "agents", "list", "-C", ws, "--json"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        al = json.loads(r.stdout)
        anames = {a["name"] for a in al.get("agents", [])}
        assert {"default", "explorer", "reviewer", "worker"}.issubset(anames), al
        r = subprocess.run([bin_path, "agents", "show", "explorer", "-C", ws], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and "Explorer subagent" in r.stdout, r.stdout
        r = subprocess.run([bin_path, "agents", "create", "custom-check", "--workspace", "-C", ws, "--description", "Check bot"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([bin_path, "agents", "show", "custom-check", "-C", ws, "--json"], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and json.loads(r.stdout).get("source") == "workspace", r.stdout

        # exec --experimental-json (Codex canonical JSONL events)
        r = subprocess.run([bin_path, "exec", "--experimental-json", "-C", ws, "--config", ai_cfg, "--skip-git-repo-check", "hello codex events"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, f"exec --experimental-json failed: {r.stderr}\n{r.stdout}"
        evs = [json.loads(ln) for ln in r.stdout.splitlines() if ln.strip()]
        etypes = [e.get("type") for e in evs]
        assert "thread.started" in etypes and "turn.started" in etypes and "turn.completed" in etypes, etypes
        assert any(e.get("type") == "item.completed" and e.get("item", {}).get("type") == "agent_message" for e in evs), evs
        tc_ev = [e for e in evs if e.get("type") == "turn.completed"][0]
        assert "input_tokens" in tc_ev.get("usage", {}), tc_ev

        # mcp-server stdio JSON-RPC live test (capabilities, prompts, resources, progress, session continuity)
        pdir = os.path.join(env["PICO_AGENT_HOME"], "prompts")
        os.makedirs(pdir, exist_ok=True)
        with open(os.path.join(pdir, "mcp_hi.md"), "w") as f:
            f.write("---\ndescription: Greet via MCP\nargument_hint: <name>\n---\nHello $1 from MCP prompt\n")
        mp = subprocess.Popen(
            [bin_path, "mcp-server", "-C", ws, "--config", ai_cfg, "-s", "read-only"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env,
        )
        try:
            def mrpc(rid, method, params=None):
                notifs = []
                mp.stdin.write(json.dumps({"jsonrpc": "2.0", "id": rid, "method": method, "params": params or {}}) + "\n")
                mp.stdin.flush()
                while True:
                    ln = mp.stdout.readline()
                    assert ln, f"EOF on mcp-server {method}"
                    resp = json.loads(ln)
                    if "id" not in resp:
                        notifs.append(resp)
                        continue
                    assert resp.get("id") == rid and "result" in resp, resp
                    return resp["result"], notifs
            ir, _ = mrpc(1, "initialize", {"protocolVersion": "2024-11-05"})
            assert ir["serverInfo"]["name"] == "pico-agent-mcp-server"
            caps = ir.get("capabilities", {})
            assert {"tools", "logging", "prompts", "resources"}.issubset(caps.keys()), caps
            mp.stdin.write(json.dumps({"jsonrpc": "2.0", "method": "notifications/initialized"}) + "\n")
            mp.stdin.flush()
            mrpc(2, "ping")
            mrpc(20, "logging/setLevel", {"level": "info"})
            pl, _ = mrpc(21, "prompts/list")
            assert any(p["name"] == "mcp_hi" for p in pl.get("prompts", [])), pl
            pg, _ = mrpc(22, "prompts/get", {"name": "mcp_hi", "arguments": {"arguments": "Codex"}})
            assert "Hello Codex from MCP prompt" in pg["messages"][0]["content"]["text"], pg
            rl, _ = mrpc(23, "resources/list")
            ruris = {r["uri"] for r in rl.get("resources", [])}
            assert {"workspace://git/status", "workspace://git/diff", "workspace://config"}.issubset(ruris), ruris
            rr, _ = mrpc(24, "resources/read", {"uri": "workspace://config"})
            assert '"workspace"' in rr["contents"][0]["text"], rr
            tl, _ = mrpc(3, "tools/list")
            tnames = {t["name"] for t in tl["tools"]}
            assert "codex" in tnames and "codex-reply" in tnames, tnames
            c1, n1 = mrpc(4, "tools/call", {"name": "codex", "arguments": {"prompt": "MCP_FIRST_TURN"}, "_meta": {"progressToken": "tok-1"}})
            assert c1["isError"] is False and "session_id" in c1["structuredContent"]
            assert any(n.get("method") == "notifications/message" for n in n1), n1
            assert any(n.get("method") == "notifications/progress" and n["params"].get("progressToken") == "tok-1" for n in n1), n1
            sid = c1["structuredContent"]["session_id"]
            c2, _ = mrpc(5, "tools/call", {"name": "codex-reply", "arguments": {"session_id": sid, "prompt": "MCP_SECOND_TURN"}})
            assert c2["isError"] is False and c2["structuredContent"]["session_id"] == sid
            assert any("MCP_FIRST_TURN" in (m.get("content") or "") for m in seen_msgs[-1]), "mcp-server codex-reply did not preserve session history!"
        finally:
            mp.stdin.close()
            mp.wait(timeout=5)

        print("Codex CLI subcommands & exec automation PASSED.")
    finally:
        srv.shutdown()
PY

echo "[5b/6] Verifying Track 3 CLI flags (--strict-config, --ignore-user-config, --ignore-rules, --approve-for-me)..."
python3 - "$ROOT" <<'PY'
import json, os, subprocess, sys, tempfile
root = sys.argv[1]
bin_p = os.path.join(root, "build", "pico-agent")
with tempfile.TemporaryDirectory() as tmp:
    home = os.path.join(tmp, "home")
    ws = os.path.join(tmp, "ws")
    os.makedirs(home); os.makedirs(ws)
    env = os.environ.copy()
    env["PICO_AGENT_HOME"] = home
    with open(os.path.join(home, "ai.json"), "w") as f:
        json.dump({"providers":[{"id":"m","name":"M","driver":"openai","api_key":"sk","base_url":"http://127.0.0.1:1/v1","models":["m1"]}],"default_provider":"m","default_model":"m1"}, f)
    with open(os.path.join(home, "config.json"), "w") as f:
        json.dump({"bad_unknown_field": True, "exec_policy":[{"prefix":"echo","action":"forbid"}]}, f)
    r_strict = subprocess.run([bin_p, "exec", "-C", ws, "--strict-config", "--config", os.path.join(home, "ai.json"), "hi"], env=env, capture_output=True, text=True)
    assert r_strict.returncode != 0 and "bad_unknown_field" in (r_strict.stderr + r_strict.stdout), r_strict.stderr
    r_ign_rules = subprocess.run([bin_p, "execpolicy", "check", "-C", ws, "--ignore-rules", "--json", "--", "echo", "hi"], env=env, capture_output=True, text=True)
    assert r_ign_rules.returncode == 0 and json.loads(r_ign_rules.stdout)["matched_rule"] == "none", r_ign_rules.stdout
    r_help = subprocess.run([bin_p, "exec", "--help"], env=env, capture_output=True, text=True)
    for flag in ("--approve-for-me", "--strict-config", "--ignore-user-config", "--ignore-rules", "--remote"):
        assert flag in r_help.stdout, f"missing {flag} in exec --help"
    print("Track 3 CLI flags check PASSED.")
PY

echo "[6/6] Running E2E real-PTY + mock-LLM TUI suite..."
python3 "$ROOT/tests/e2e/verify_tui_e2e.py" "$ROOT"

echo "TUI & vibe-coding CLI verification PASSED."
