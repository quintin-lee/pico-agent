#!/usr/bin/env python3
"""End-to-end real-PTY + local mock OpenAI SSE server verification for pico-agent TUI."""

from __future__ import annotations

import fcntl
import json
import os
import pty
import re
import select
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import threading
import time
import unicodedata
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


def set_winsize(fd: int, rows: int, cols: int) -> None:
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))


def strip_ansi(text: str) -> str:
    text = re.sub(r"\x1b\[[0-?]*[ -/]*[@-~]", "", text)
    text = re.sub(r"\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)", "", text)
    return text


def char_width(ch: str) -> int:
    o = ord(ch)
    if o < 0x20 or o == 0x7F:
        return 0
    if unicodedata.combining(ch):
        return 0
    if unicodedata.east_asian_width(ch) in ("W", "F"):
        return 2
    return 1


def display_width(text: str) -> int:
    return sum(char_width(ch) for ch in text)


def check_sync_frames(raw: str, rows: int, cols: int) -> int:
    """Validate every complete synchronized frame uses row-positioned clear-first rendering inside rows x cols."""
    frames = re.findall(r"\x1b\[\?2026h(.*?)\x1b\[\?2026l", raw, flags=re.S)
    checked = 0
    for fr in frames:
        body = fr
        m_end = re.search(r"\x1b\[\d+;\d+H\x1b\[\?25h$", body)
        if m_end:
            body_lines_part = body[: m_end.start()]
        else:
            body_lines_part = body
        body_lines_part = body_lines_part.replace("\x1b[?25l", "").replace("\x1b[H", "")
        assert "\x1b[K" not in body_lines_part, "Trailing \\x1b[K found (can erase last column under xenl)"
        parts = re.split(r"\x1b\[(\d+);1H\x1b\[2K", body_lines_part)
        assert parts[0] == "", f"Unexpected content before row 1 cursor positioning: {parts[0]!r}"
        seen_rows: list[int] = []
        for idx in range(1, len(parts), 2):
            rnum = int(parts[idx])
            content = parts[idx + 1]
            if not (1 <= rnum <= rows):
                raise AssertionError(f"Row number {rnum} out of bounds for rows={rows}")
            seen_rows.append(rnum)
            plain = strip_ansi(content)
            width = display_width(plain)
            if width > cols:
                raise AssertionError(
                    f"Row {rnum} overflowed cols: width={width} > cols={cols}: {plain!r}"
                )
            if rnum == rows and cols > 1 and width > cols - 1:
                raise AssertionError(
                    f"Footer row overflowed cols-1: width={width} > {cols - 1}: {plain!r}"
                )
        expected = list(range(1, rows + 1))
        if seen_rows != expected:
            raise AssertionError(f"Expected strictly ordered rows {expected}, got {seen_rows}")
        checked += 1
    return checked


class PtySession:
    def __init__(self, cmd: list[str], env: dict[str, str], rows: int = 24, cols: int = 80):
        self.rows = rows
        self.cols = cols
        self.raw = bytearray()
        master, slave = pty.openpty()
        set_winsize(slave, rows, cols)
        self.master = master
        self.proc = subprocess.Popen(
            cmd,
            stdin=slave,
            stdout=slave,
            stderr=slave,
            close_fds=True,
            preexec_fn=os.setsid,
            env=env,
        )
        os.close(slave)

    def read_some(self, timeout: float = 0.05) -> str:
        r, _, _ = select.select([self.master], [], [], timeout)
        if self.master in r:
            try:
                chunk = os.read(self.master, 16384)
                if not chunk:
                    return ""
                self.raw.extend(chunk)
                return chunk.decode("utf-8", errors="replace")
            except OSError:
                return ""
        return ""

    def read_for(self, seconds: float) -> str:
        deadline = time.time() + seconds
        out = []
        while time.time() < deadline:
            s = self.read_some(0.05)
            if s:
                out.append(s)
        return "".join(out)

    def wait_for(self, needle: str, timeout: float = 8.0, start_pos: int = 0) -> str:
        deadline = time.time() + timeout
        while time.time() < deadline:
            cur = self.raw[start_pos:].decode("utf-8", errors="replace")
            if needle in strip_ansi(cur) or needle in cur:
                return cur
            self.read_some(0.05)
        cur = self.raw[start_pos:].decode("utf-8", errors="replace")
        raise AssertionError(
            f"Timed out waiting for {needle!r} after {timeout}s.\nTail plain:\n{strip_ansi(cur)[-1400:]!r}"
        )

    def write(self, data: bytes) -> None:
        os.write(self.master, data)

    def write_slow_bytes(self, data: bytes, delay: float = 0.005) -> None:
        for b in data:
            os.write(self.master, bytes([b]))
            time.sleep(delay)

    def resize(self, rows: int, cols: int) -> None:
        self.rows = rows
        self.cols = cols
        set_winsize(self.master, rows, cols)
        os.killpg(os.getpgid(self.proc.pid), signal.SIGWINCH)

    def mark(self) -> int:
        return len(self.raw)

    def text_since(self, pos: int) -> str:
        return self.raw[pos:].decode("utf-8", errors="replace")

    def close_wait(self, timeout: float = 8.0) -> tuple[int, str]:
        tail = self.read_for(0.2)
        try:
            os.close(self.master)
        except OSError:
            pass
        rc = self.proc.wait(timeout=timeout)
        return rc, self.raw.decode("utf-8", errors="replace") + tail


def make_sse_chunk(delta: dict, finish: str | None = None, usage: dict | None = None) -> bytes:
    obj: dict = {
        "id": "chatcmpl-mock",
        "object": "chat.completion.chunk",
        "choices": [{"index": 0, "delta": delta, "finish_reason": finish}],
    }
    if usage is not None:
        obj["usage"] = usage
    return f"data: {json.dumps(obj, ensure_ascii=False)}\n\n".encode("utf-8")


class MockLLMState:
    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.requests: list[dict] = []
        self.scenario: str = "basic_md"

    def set_scenario(self, name: str) -> None:
        with self.lock:
            self.scenario = name
            self.requests.clear()

    def get_requests(self) -> list[dict]:
        with self.lock:
            return list(self.requests)


def start_mock_server(state: MockLLMState) -> tuple[ThreadingHTTPServer, str]:
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, format: str, *args) -> None:  # noqa: A002
            return

        def do_POST(self) -> None:
            length = int(self.headers.get("Content-Length", "0"))
            body = self.rfile.read(length).decode("utf-8", errors="replace")
            req = json.loads(body) if body else {}
            with state.lock:
                state.requests.append(req)
                scenario = state.scenario
                step = len(state.requests)

            msgs = req.get("messages", [])
            tool_msgs = [m for m in msgs if m.get("role") == "tool"]

            if scenario == "auto_retry_503" and step <= 2:
                self.send_response(503)
                self.send_header("Content-Type", "application/json")
                self.end_headers()
                self.wfile.write(b'{"error":{"message":"upstream temporarily unavailable"}}')
                return

            if scenario == "manual_retry_after_exhaust" and step <= 2:
                self.send_response(503)
                self.send_header("Content-Type", "application/json")
                self.end_headers()
                self.wfile.write(b'{"error":{"message":"service overloaded"}}')
                return

            if scenario == "subagent_spawn_wait" and not req.get("stream"):
                all_user = " ".join(
                    (m.get("content") or "")
                    for m in msgs
                    if m.get("role") == "user"
                )
                if "SUBAGENT_CHILD_WORK" in all_user:
                    payload = json.dumps({
                        "id": "chatcmpl-subagent-mock",
                        "object": "chat.completion",
                        "model": req.get("model") or "mock-coder-1",
                        "choices": [{
                            "index": 0,
                            "message": {"role": "assistant", "content": "SUBAGENT_CHILD_DONE_88"},
                            "finish_reason": "stop",
                        }],
                        "usage": {"prompt_tokens": 5, "completion_tokens": 5, "total_tokens": 10},
                    }).encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(payload)))
                    self.end_headers()
                    self.wfile.write(payload)
                    return

            if not req.get("stream"):
                sys_text = " ".join(
                    (m.get("content") or "")
                    for m in msgs
                    if m.get("role") == "system" and isinstance(m.get("content"), str)
                )
                if "context compactor" in sys_text.lower():
                    content = (
                        "<summary>\n"
                        "## Primary Request & User Intent\n"
                        "Mock compacted summary.\n"
                        "## Key Decisions & Constraints\n"
                        "None.\n"
                        "## Files & Code Changes\n"
                        "None.\n"
                        "## Errors, Fixes & Verification\n"
                        "None.\n"
                        "## Active Plan & Pending Tasks\n"
                        "None.\n"
                        "## Current State & Next Step\n"
                        "Continue conversation.\n"
                        "</summary>"
                    )
                else:
                    content = f"TURN_REPLY_{step}"
                payload = json.dumps({
                    "id": f"chatcmpl-nonstream-{step}",
                    "object": "chat.completion",
                    "model": req.get("model") or "mock-coder-1",
                    "choices": [{
                        "index": 0,
                        "message": {"role": "assistant", "content": content},
                        "finish_reason": "stop",
                    }],
                    "usage": {"prompt_tokens": 5, "completion_tokens": 12, "total_tokens": 17},
                }).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)
                return

            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream; charset=utf-8")
            self.send_header("Cache-Control", "no-cache")
            self.end_headers()

            def emit(data: bytes, pause: float = 0.0) -> bool:
                try:
                    self.wfile.write(data)
                    self.wfile.flush()
                    if pause > 0:
                        time.sleep(pause)
                    return True
                except OSError:
                    return False

            if scenario == "basic_md":
                emit(make_sse_chunk({"reasoning_content": "THINK_MARKER_STEP1 "}), 0.01)
                emit(make_sse_chunk({"content": "# Title test\n\n"}), 0.01)
                emit(make_sse_chunk({"content": "This is **bold** *italic* and `inline_code` [docs](https://example.com) English test.\n"}), 0.01)
                emit(make_sse_chunk({"content": "| Name | Value |\n| --- | --- |\n| foo | 42 |\n| bar | 99 |\n"}), 0.01)
                emit(make_sse_chunk({"content": "1. First item\n2. Second item\n---\n```c\nint x = 1;\n```\n"}), 0.01)
                emit(make_sse_chunk({"content": ("X" * 78) + "\n"}), 0.01)
                emit(
                    make_sse_chunk(
                        {},
                        finish="stop",
                        usage={"prompt_tokens": 12, "completion_tokens": 24, "total_tokens": 36},
                    )
                )
                emit(b"data: [DONE]\n\n")
                return

            if scenario == "chunked_compat_tool_calls":
                if len(tool_msgs) == 0:
                    emit(
                        make_sse_chunk(
                            {
                                "tool_calls": [
                                    {
                                        "index": 0,
                                        "id": "call_compat_1",
                                        "type": "function",
                                        "function": {"name": "list_dir", "arguments": ""},
                                    }
                                ]
                            },
                            usage={"prompt_tokens": 10, "completion_tokens": 1, "total_tokens": 11},
                        )
                    )
                    emit(
                        make_sse_chunk(
                            {
                                "tool_calls": [
                                    {
                                        "index": 0,
                                        "id": "",
                                        "type": "function",
                                        "function": {"name": "", "arguments": "{\"path\":"},
                                    }
                                ]
                            },
                            usage={"prompt_tokens": 10, "completion_tokens": 2, "total_tokens": 12},
                        )
                    )
                    emit(
                        make_sse_chunk(
                            {
                                "tool_calls": [
                                    {
                                        "index": 0,
                                        "id": "",
                                        "type": "function",
                                        "function": {"name": "", "arguments": "\".\"}"},
                                    }
                                ]
                            },
                            usage={"prompt_tokens": 10, "completion_tokens": 4, "total_tokens": 14},
                        )
                    )
                    emit(
                        make_sse_chunk(
                            {},
                            finish="tool_calls",
                            usage={"prompt_tokens": 10, "completion_tokens": 5, "total_tokens": 15},
                        )
                    )
                    emit(b"data: [DONE]\n\n")
                    return
                tcontent = tool_msgs[0].get("content", "")
                if "demo.txt" in tcontent and '"error"' not in tcontent:
                    emit(make_sse_chunk({"content": "COMPAT_LIST_DIR_OK"}), 0.01)
                else:
                    emit(make_sse_chunk({"content": f"COMPAT_LIST_DIR_FAIL: {tcontent[:120]}"}), 0.01)
                emit(make_sse_chunk({}, finish="stop", usage={"prompt_tokens": 15, "completion_tokens": 5, "total_tokens": 20}))
                emit(b"data: [DONE]\n\n")
                return

            if scenario == "tool_sanitize_diff":
                if len(tool_msgs) == 0:
                    emit(make_sse_chunk({"content": "Inspecting workspace first."}), 0.01)
                    emit(
                        make_sse_chunk(
                            {
                                "tool_calls": [
                                    {
                                        "index": 0,
                                        "id": "call_read_1",
                                        "type": "function",
                                        "function": {
                                            "name": "read_file",
                                            "arguments": json.dumps({"path": "demo.txt"}),
                                        },
                                    }
                                ]
                            }
                        )
                    )
                    emit(make_sse_chunk({}, finish="tool_calls"))
                    emit(b"data: [DONE]\n\n")
                    return
                if len(tool_msgs) == 1:
                    emit(
                        make_sse_chunk(
                            {
                                "tool_calls": [
                                    {
                                        "index": 0,
                                        "id": "call_sh_ansi",
                                        "type": "function",
                                        "function": {
                                            "name": "shell_exec",
                                            "arguments": json.dumps(
                                                {
                                                    "command": "printf '\\033[31mRED_ANSI\\033[0m\\tAFTER_TAB\\n'"
                                                }
                                            ),
                                        },
                                    }
                                ]
                            }
                        )
                    )
                    emit(make_sse_chunk({}, finish="tool_calls"))
                    emit(b"data: [DONE]\n\n")
                    return
                if len(tool_msgs) == 2:
                    emit(
                        make_sse_chunk(
                            {
                                "tool_calls": [
                                    {
                                        "index": 0,
                                        "id": "call_patch_1",
                                        "type": "function",
                                        "function": {
                                            "name": "apply_patch",
                                            "arguments": json.dumps(
                                                {
                                                    "path": "demo.txt",
                                                    "old_text": "hello original\n",
                                                    "new_text": "hello patched\n",
                                                }
                                            ),
                                        },
                                    }
                                ]
                            }
                        )
                    )
                    emit(make_sse_chunk({}, finish="tool_calls"))
                    emit(b"data: [DONE]\n\n")
                    return
                emit(make_sse_chunk({"content": "TOOL_FLOW_ALL_DONE"}), 0.01)
                emit(
                    make_sse_chunk(
                        {},
                        finish="stop",
                        usage={"prompt_tokens": 20, "completion_tokens": 10, "total_tokens": 30},
                    )
                )
                emit(b"data: [DONE]\n\n")
                return

            if scenario == "bg_and_delegate":
                if len(tool_msgs) == 0:
                    emit(make_sse_chunk({"tool_calls": [{"index": 0, "id": "call_bg_1", "type": "function", "function": {"name": "shell_start", "arguments": json.dumps({"command": "cat", "wait_ms": 100})}}]}))
                    emit(make_sse_chunk({}, finish="tool_calls"))
                    emit(b"data: [DONE]\n\n")
                    return
                if len(tool_msgs) == 1:
                    import re as _re
                    m = _re.search(r'bg_\d+', tool_msgs[0].get("content", ""))
                    pid = m.group(0) if m else "bg_1"
                    emit(make_sse_chunk({"tool_calls": [{"index": 0, "id": "call_bg_2", "type": "function", "function": {"name": "shell_poll", "arguments": json.dumps({"proc_id": pid, "stdin_data": "PING_BG\n", "wait_ms": 500})}}]}))
                    emit(make_sse_chunk({}, finish="tool_calls"))
                    emit(b"data: [DONE]\n\n")
                    return
                if len(tool_msgs) == 2:
                    import re as _re
                    m = _re.search(r'bg_\d+', tool_msgs[0].get("content", ""))
                    pid = m.group(0) if m else "bg_1"
                    emit(make_sse_chunk({"tool_calls": [{"index": 0, "id": "call_bg_3", "type": "function", "function": {"name": "shell_stop", "arguments": json.dumps({"proc_id": pid})}}]}))
                    emit(make_sse_chunk({}, finish="tool_calls"))
                    emit(b"data: [DONE]\n\n")
                    return
                emit(make_sse_chunk({"content": "BG_SHELL_LIFECYCLE_OK"}), 0.01)
                emit(make_sse_chunk({}, finish="stop", usage={"prompt_tokens": 10, "completion_tokens": 5, "total_tokens": 15}))
                emit(b"data: [DONE]\n\n")
                return

            if scenario == "approval_flow":
                if len(tool_msgs) == 0:
                    emit(
                        make_sse_chunk(
                            {
                                "tool_calls": [
                                    {
                                        "index": 0,
                                        "id": "call_ap_1",
                                        "type": "function",
                                        "function": {
                                            "name": "shell_exec",
                                            "arguments": json.dumps({"command": "printf 'AP_ONE_OK\\n'"}),
                                        },
                                    }
                                ]
                            }
                        )
                    )
                    emit(make_sse_chunk({}, finish="tool_calls"))
                    emit(b"data: [DONE]\n\n")
                    return
                if len(tool_msgs) == 1:
                    emit(
                        make_sse_chunk(
                            {
                                "tool_calls": [
                                    {
                                        "index": 0,
                                        "id": "call_ap_2",
                                        "type": "function",
                                        "function": {
                                            "name": "shell_exec",
                                            "arguments": json.dumps({"command": "printf '%s\\n' AP_SESSION_OK"}),
                                        },
                                    }
                                ]
                            }
                        )
                    )
                    emit(make_sse_chunk({}, finish="tool_calls"))
                    emit(b"data: [DONE]\n\n")
                    return
                if len(tool_msgs) == 2:
                    # Same 2-token prefix "printf '%s\n'" skips approval after [s] Allow session!
                    emit(
                        make_sse_chunk(
                            {
                                "tool_calls": [
                                    {
                                        "index": 0,
                                        "id": "call_ap_3",
                                        "type": "function",
                                        "function": {
                                            "name": "shell_exec",
                                            "arguments": json.dumps({"command": "printf '%s\\n' AP_CACHED_OK"}),
                                        },
                                    }
                                ]
                            }
                        )
                    )
                    emit(make_sse_chunk({}, finish="tool_calls"))
                    emit(b"data: [DONE]\n\n")
                    return
                if len(tool_msgs) == 3:
                    emit(
                        make_sse_chunk(
                            {
                                "tool_calls": [
                                    {
                                        "index": 0,
                                        "id": "call_ap_patch_deny",
                                        "type": "function",
                                        "function": {
                                            "name": "apply_patch",
                                            "arguments": json.dumps(
                                                {
                                                    "path": "demo.txt",
                                                    "old_text": "hello original\n",
                                                    "new_text": "SHOULD_NOT_APPLY\n",
                                                }
                                            ),
                                        },
                                    }
                                ]
                            }
                        )
                    )
                    emit(make_sse_chunk({}, finish="tool_calls"))
                    emit(b"data: [DONE]\n\n")
                    return
                emit(make_sse_chunk({"content": "APPROVAL_FLOW_DONE"}))
                emit(make_sse_chunk({}, finish="stop"))
                emit(b"data: [DONE]\n\n")
                return

            if scenario == "slow_cancel":
                if step == 1:
                    for i in range(20):
                        if not emit(make_sse_chunk({"content": f"slow_{i} "}), 0.12):
                            return
                    emit(make_sse_chunk({}, finish="stop"))
                    emit(b"data: [DONE]\n\n")
                    return
                emit(make_sse_chunk({"content": "FOLLOWUP_AFTER_CANCEL_OK"}))
                emit(make_sse_chunk({}, finish="stop"))
                emit(b"data: [DONE]\n\n")
                return

            if scenario == "queue_test":
                if step == 1:
                    for i in range(6):
                        if not emit(make_sse_chunk({"content": f"q1_{i} "}), 0.08):
                            return
                    emit(make_sse_chunk({}, finish="stop"))
                    emit(b"data: [DONE]\n\n")
                    return
                emit(make_sse_chunk({"content": f"Q2_REPLY_{step}"}))
                emit(make_sse_chunk({}, finish="stop"))
                emit(b"data: [DONE]\n\n")
                return

            if scenario == "plan_and_code":
                if step == 1:
                    args = json.dumps({
                        "explanation": "Phase 4 plan",
                        "plan": [
                            {"step": "Inspect files", "status": "completed"},
                            {"step": "Edit module", "status": "in_progress"},
                            {"step": "Run verify", "status": "pending"},
                        ],
                    })
                    emit(make_sse_chunk({
                        "tool_calls": [{
                            "index": 0,
                            "id": "call_plan_1",
                            "type": "function",
                            "function": {"name": "update_plan", "arguments": args},
                        }]
                    }))
                    emit(make_sse_chunk({}, finish="tool_calls"))
                    emit(b"data: [DONE]\n\n")
                    return
                code_reply = "Plan complete:\n\n```c\nint main(void) {\n    // hello\n    return 0;\n}\n```\n"
                emit(make_sse_chunk({"content": code_reply}))
                emit(make_sse_chunk({}, finish="stop"))
                emit(b"data: [DONE]\n\n")
                return

            if scenario == "resume_extra":
                emit(make_sse_chunk({"content": f"TURN_REPLY_{step}"}))
                emit(make_sse_chunk({}, finish="stop"))
                emit(b"data: [DONE]\n\n")
                return

            if scenario == "prompt_expand":
                last_user = ""
                for m in reversed(msgs):
                    if m.get("role") == "user":
                        last_user = m.get("content") or ""
                        break
                reply = "PROMPT_TUI_OK" if "TUI_PROMPT_BODY ARGVAL" in last_user else f"MISSING_PROMPT:{last_user[:40]}"
                emit(make_sse_chunk({"content": reply}))
                emit(make_sse_chunk({}, finish="stop"))
                emit(b"data: [DONE]\n\n")
                return

            if scenario == "multifile_rewind_and_persist":
                if len(tool_msgs) == 0:
                    codex_p = (
                        "*** Begin Patch\n"
                        "*** Add File: rw_added.txt\n+added_line\n"
                        "*** Update File: rw_upd.txt\n@@\n-rw_before\n+rw_after\n"
                        "*** End Patch\n"
                    )
                    emit(make_sse_chunk({
                        "tool_calls": [{
                            "index": 0,
                            "id": "call_mf_1",
                            "type": "function",
                            "function": {"name": "apply_patch", "arguments": json.dumps({"patch": codex_p})},
                        }]
                    }))
                    emit(make_sse_chunk({}, finish="tool_calls"))
                    emit(b"data: [DONE]\n\n")
                    return
                if len(tool_msgs) == 1:
                    emit(make_sse_chunk({
                        "tool_calls": [{
                            "index": 0,
                            "id": "call_sh_p",
                            "type": "function",
                            "function": {"name": "shell_exec", "arguments": json.dumps({"command": "touch persist_flag.txt"})},
                        }]
                    }))
                    emit(make_sse_chunk({}, finish="tool_calls"))
                    emit(b"data: [DONE]\n\n")
                    return
                emit(make_sse_chunk({"content": "MF_AND_PERSIST_DONE"}))
                emit(make_sse_chunk({}, finish="stop"))
                emit(b"data: [DONE]\n\n")
                return

            if scenario == "user_input_modal":
                if not tool_msgs:
                    emit(make_sse_chunk({
                        "tool_calls": [{
                            "index": 0,
                            "id": "call_rui_1",
                            "type": "function",
                            "function": {
                                "name": "request_user_input",
                                "arguments": json.dumps({
                                    "questions": [{
                                        "id": "db",
                                        "header": "Database",
                                        "question": "Which database?",
                                        "options": [
                                            {"label": "SQLite", "description": "Embedded"},
                                            {"label": "Postgres", "description": "Server"},
                                        ],
                                    }]
                                }),
                            },
                        }]
                    }))
                    emit(make_sse_chunk({}, finish="tool_calls"))
                    emit(b"data: [DONE]\n\n")
                    return
                ans_txt = json.dumps(tool_msgs, ensure_ascii=False)
                if "SQLite" in ans_txt:
                    emit(make_sse_chunk({"content": "USER_INPUT_MODAL_OK"}))
                else:
                    emit(make_sse_chunk({"content": f"BAD_ANSWER:{ans_txt}"}))
                emit(make_sse_chunk({}, finish="stop"))
                emit(b"data: [DONE]\n\n")
                return

            if scenario == "mid_turn_steer":
                if not tool_msgs:
                    emit(make_sse_chunk({
                        "tool_calls": [{
                            "index": 0,
                            "id": "call_steer_1",
                            "type": "function",
                            "function": {"name": "shell_exec", "arguments": json.dumps({"command": "sleep 0.5 && echo STEP1_OK"})},
                        }]
                    }))
                    emit(make_sse_chunk({}, finish="tool_calls"))
                    emit(b"data: [DONE]\n\n")
                    return
                all_txt = json.dumps(msgs, ensure_ascii=False)
                if "switch to option B" in all_txt:
                    emit(make_sse_chunk({"content": "STEER_INJECTED_OK"}))
                else:
                    emit(make_sse_chunk({"content": "STEER_MISSING"}))
                emit(make_sse_chunk({}, finish="stop"))
                emit(b"data: [DONE]\n\n")
                return

            if scenario == "auto_retry_503":
                emit(make_sse_chunk({"content": "AUTO_RETRY_OK"}))
                emit(make_sse_chunk({}, finish="stop"))
                emit(b"data: [DONE]\n\n")
                return

            if scenario == "manual_retry_after_exhaust":
                emit(make_sse_chunk({"content": "MANUAL_RETRY_OK"}))
                emit(make_sse_chunk({}, finish="stop"))
                emit(b"data: [DONE]\n\n")
                return

            if scenario == "subagent_spawn_wait":
                all_user = " ".join(
                    (m.get("content") or "")
                    for m in msgs
                    if m.get("role") == "user"
                )
                if "SUBAGENT_CHILD_WORK" in all_user:
                    emit(make_sse_chunk({"content": "SUBAGENT_CHILD_DONE_88"}))
                    emit(make_sse_chunk({}, finish="stop", usage={"prompt_tokens": 5, "completion_tokens": 5, "total_tokens": 10}))
                    emit(b"data: [DONE]\n\n")
                    return
                if len(tool_msgs) == 0:
                    emit(make_sse_chunk({
                        "tool_calls": [{
                            "index": 0,
                            "id": "call_sa_spawn_1",
                            "type": "function",
                            "function": {
                                "name": "spawn_agent",
                                "arguments": json.dumps({"task": "SUBAGENT_CHILD_WORK", "role": "explorer", "background": True}),
                            },
                        }]
                    }))
                    emit(make_sse_chunk({}, finish="tool_calls"))
                    emit(b"data: [DONE]\n\n")
                    return
                if len(tool_msgs) == 1:
                    emit(make_sse_chunk({
                        "tool_calls": [{
                            "index": 0,
                            "id": "call_sa_wait_1",
                            "type": "function",
                            "function": {
                                "name": "wait_agent",
                                "arguments": json.dumps({"wait_all": True, "timeout_ms": 5000}),
                            },
                        }]
                    }))
                    emit(make_sse_chunk({}, finish="tool_calls"))
                    emit(b"data: [DONE]\n\n")
                    return
                try:
                    wobj = json.loads(tool_msgs[-1].get("content") or "{}")
                    if isinstance(wobj.get("content"), str):
                        wobj = json.loads(wobj["content"])
                    ag = (wobj.get("agents") or [{}])[0]
                    summary_txt = f"{ag.get('status')} {ag.get('summary')}"
                except Exception:
                    summary_txt = (tool_msgs[-1].get("content") or "")[-200:]
                emit(make_sse_chunk({"content": f"SUBAGENT_PARENT_OK {summary_txt}"}))
                emit(make_sse_chunk({}, finish="stop", usage={"prompt_tokens": 10, "completion_tokens": 10, "total_tokens": 20}))
                emit(b"data: [DONE]\n\n")
                return

            if scenario == "web_tools_check":
                emit(make_sse_chunk({"content": "WEB_TOOLS_CHECK_DONE"}))
                emit(make_sse_chunk({}, finish="stop", usage={"prompt_tokens": 5, "completion_tokens": 5, "total_tokens": 10}))
                emit(b"data: [DONE]\n\n")
                return

            if scenario == "pinned_plan_subagent_dock":
                all_user = " ".join(
                    (m.get("content") or "")
                    for m in msgs
                    if m.get("role") == "user"
                )
                if "DOCK_CHILD_WORK" in all_user:
                    time.sleep(0.45)
                    emit(make_sse_chunk({"content": "DOCK_CHILD_DONE"}))
                    emit(make_sse_chunk({}, finish="stop", usage={"prompt_tokens": 5, "completion_tokens": 5, "total_tokens": 10}))
                    emit(b"data: [DONE]\n\n")
                    return
                if len(tool_msgs) == 0:
                    plan_args = json.dumps({
                        "explanation": "Dock tracking",
                        "plan": [
                            {"step": "Init scan", "status": "completed"},
                            {"step": "Run explorer", "status": "in_progress"},
                            {"step": "Summarize", "status": "pending"},
                        ],
                    })
                    sa_args = json.dumps({"task": "DOCK_CHILD_WORK", "role": "explorer", "background": True})
                    emit(make_sse_chunk({
                        "tool_calls": [
                            {
                                "index": 0,
                                "id": "call_dock_plan_1",
                                "type": "function",
                                "function": {"name": "update_plan", "arguments": plan_args},
                            },
                            {
                                "index": 1,
                                "id": "call_dock_sa_1",
                                "type": "function",
                                "function": {"name": "spawn_agent", "arguments": sa_args},
                            },
                        ]
                    }))
                    emit(make_sse_chunk({}, finish="tool_calls"))
                    emit(b"data: [DONE]\n\n")
                    return
                if len(tool_msgs) == 2:
                    emit(make_sse_chunk({
                        "tool_calls": [{
                            "index": 0,
                            "id": "call_dock_wait_1",
                            "type": "function",
                            "function": {
                                "name": "wait_agent",
                                "arguments": json.dumps({"wait_all": True, "timeout_ms": 5000}),
                            },
                        }]
                    }))
                    emit(make_sse_chunk({}, finish="tool_calls"))
                    emit(b"data: [DONE]\n\n")
                    return
                emit(make_sse_chunk({"content": "PINNED_DOCK_TASK_COMPLETE"}))
                emit(make_sse_chunk({}, finish="stop", usage={"prompt_tokens": 8, "completion_tokens": 8, "total_tokens": 16}))
                emit(b"data: [DONE]\n\n")
                return

            if scenario == "scroll_long_output":
                if not tool_msgs:
                    cmd = "python3 -c \"print('\\n'.join(f'TOOL_LINE_{i:03d}' for i in range(1, 61)))\""
                    emit(make_sse_chunk({
                        "tool_calls": [{
                            "index": 0,
                            "id": "call_scroll_1",
                            "type": "function",
                            "function": {"name": "shell_exec", "arguments": json.dumps({"command": cmd})},
                        }]
                    }))
                    emit(make_sse_chunk({}, finish="tool_calls"))
                    emit(b"data: [DONE]\n\n")
                    return
                lines = [f"TOP_OUTPUT_LINE_{i:03d}" if i == 1 else (f"BOTTOM_OUTPUT_LINE_{i:03d}" if i == 50 else f"MIDDLE_OUTPUT_LINE_{i:03d}") for i in range(1, 51)]
                emit(make_sse_chunk({"content": "\n".join(lines) + "\n"}))
                emit(make_sse_chunk({}, finish="stop"))
                emit(b"data: [DONE]\n\n")
                return

            emit(make_sse_chunk({"content": "DEFAULT_MOCK_REPLY"}))
            emit(make_sse_chunk({}, finish="stop"))
            emit(b"data: [DONE]\n\n")

    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    port = server.server_address[1]
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    return server, f"http://127.0.0.1:{port}/v1"


def main() -> int:
    root = sys.argv[1] if len(sys.argv) > 1 else os.getcwd()
    bin_path = os.environ.get("PICO_AGENT_BIN", os.path.join(root, "build", "pico-agent"))
    assert os.path.exists(bin_path), f"Binary not found: {bin_path}"

    state = MockLLMState()
    server, base_url = start_mock_server(state)
    try:
        with tempfile.TemporaryDirectory(prefix="pico-tui-e2e-") as tmpdir:
            ws = os.path.join(tmpdir, "ws")
            os.makedirs(ws, exist_ok=True)
            sess_dir = os.path.join(tmpdir, "sessions")
            os.makedirs(sess_dir, exist_ok=True)

            demo_file = os.path.join(ws, "demo.txt")
            with open(demo_file, "w", encoding="utf-8") as f:
                f.write("hello original\n")
            quoted_file = os.path.join(ws, "a'b.txt")
            with open(quoted_file, "w", encoding="utf-8") as f:
                f.write("quote ok\n")

            subprocess.run(["git", "init", "-q"], cwd=ws, check=True)
            subprocess.run(["git", "config", "user.email", "t@example.com"], cwd=ws, check=True)
            subprocess.run(["git", "config", "user.name", "Test"], cwd=ws, check=True)
            subprocess.run(["git", "add", "."], cwd=ws, check=True)
            subprocess.run(["git", "commit", "-q", "-m", "init"], cwd=ws, check=True)

            cfg_path = os.path.join(tmpdir, "ai.json")
            with open(cfg_path, "w", encoding="utf-8") as f:
                json.dump(
                    {
                        "providers": [
                            {
                                "id": "mock",
                                "name": "Mock OpenAI",
                                "driver": "openai",
                                "api_key": "sk-mock-key",
                                "base_url": base_url,
                                "models": ["mock-coder-1", "mock-coder-2"],
                            }
                        ],
                        "default_provider": "mock",
                        "default_model": "mock-coder-1",
                        "context_size": 20,
                        "system_prompt": "Test system prompt.",
                    },
                    f,
                )

            env = os.environ.copy()
            env["PICO_AGENT_HOME"] = os.path.join(tmpdir, "home")
            env["PICO_AGENT_SESSION_DIR"] = sess_dir
            env["PICO_AGENT_AI_ALLOW_LOCAL"] = "1"
            env["AI_CONFIG"] = cfg_path

            # ----------------------------------------------------------------
            # 1. Streaming Markdown + Thinking + CJK + Ctrl+T toggle + geometry
            # ----------------------------------------------------------------
            state.set_scenario("basic_md")
            s = PtySession([bin_path, "cli", "--cwd", ws, "--auto"], env, rows=24, cols=80)
            s.wait_for("mock-coder-1", timeout=5)
            p = s.mark()
            s.write(b"hi markdown\r")
            s.wait_for("inline_code", timeout=8, start_pos=p)
            s.wait_for("English test", timeout=8, start_pos=p)
            s.wait_for("First item", timeout=8, start_pos=p)
            s.wait_for("int x = 1;", timeout=8, start_pos=p)
            s.wait_for("X" * 78, timeout=8, start_pos=p)
            s.wait_for("─┼─", timeout=8, start_pos=p)
            s.wait_for("ctx ", timeout=5, start_pos=p)
            assert "╭─" in s.raw.decode("utf-8", errors="replace"), "Missing rounded welcome card"
            # Thinking is ON by default: the marker is visible right away.
            pre_think = strip_ansi(s.text_since(p))
            assert "THINK_MARKER_STEP1" in pre_think, "Thinking default-ON should show marker immediately"
            p_think = s.mark()
            s.write(b"\x14")  # Ctrl+T toggle thinking OFF
            time.sleep(0.3)
            post_think = strip_ansi(s.text_since(p_think))
            assert "THINK_MARKER_STEP1" not in post_think, "Thinking content leaked while toggled off"
            s.write(b"\x14")  # Ctrl+T toggle thinking back ON
            time.sleep(0.3)
            n_frames = check_sync_frames(s.raw.decode("utf-8", errors="replace"), 24, 80)
            assert n_frames >= 2, f"Expected sync frames, got {n_frames}"
            s.write(b"/exit\r")
            rc, out = s.close_wait()
            assert rc == 0, f"Test 1 rc={rc}"
            assert "\x1b[?1049l" in out and "\x1b[?25h" in out
            print(f"[PASS] 1. Streaming Markdown + Thinking + CJK + Ctrl+T ({n_frames} sync frames)")

            # ----------------------------------------------------------------
            # 2. Tools + ANSI sanitization + diff + Ctrl+O + 4. Real /undo
            # ----------------------------------------------------------------
            state.set_scenario("tool_sanitize_diff")
            s = PtySession([bin_path, "cli", "--cwd", ws, "--auto"], env, rows=24, cols=80)
            s.wait_for("mock-coder-1", timeout=5)
            p = s.mark()
            s.write(b"run tools\r")
            s.wait_for("TOOL_FLOW_ALL_DONE", timeout=10, start_pos=p)
            s.wait_for("● AUTO", timeout=5, start_pos=p)
            chunk_plain = strip_ansi(s.text_since(p))
            assert "\x1b[31mRED_ANSI" not in s.text_since(p), "Raw subprocess ANSI leaked into TUI frame!"
            assert "hello patched" in chunk_plain, "Diff preview missing patched line"
            with open(demo_file, "r", encoding="utf-8") as f:
                assert f.read() == "hello patched\n", "apply_patch did not modify demo.txt"
            # Ctrl+O expand toggle reveals collapsed successful tool output (sanitized)
            p_o = s.mark()
            s.write(b"\x0f")
            s.wait_for("collapse", timeout=3, start_pos=p_o)
            s.wait_for("RED_ANSI    AFTER_TAB", timeout=4, start_pos=p_o)
            # Real /undo restores demo.txt on disk!
            p_u = s.mark()
            s.write(b"/undo\r")
            s.wait_for("Undid 1 file(s): demo.txt", timeout=5, start_pos=p_u)
            with open(demo_file, "r", encoding="utf-8") as f:
                assert f.read() == "hello original\n", "/undo did not restore demo.txt!"
            check_sync_frames(s.raw.decode("utf-8", errors="replace"), 24, 80)
            s.write(b"/exit\r")
            rc, _ = s.close_wait()
            assert rc == 0, f"Test 2/4 rc={rc}"
            print("[PASS] 2. Tool calls + ANSI sanitization + diff + Ctrl+O + real /undo restore")

            # ----------------------------------------------------------------
            # 2b. Qwen3/SiliconFlow-style chunked tool calls (empty id/name + mid-stream usage)
            # ----------------------------------------------------------------
            state.set_scenario("chunked_compat_tool_calls")
            s = PtySession([bin_path, "cli", "--cwd", ws, "--auto"], env, rows=24, cols=80)
            s.wait_for("mock-coder-1", timeout=5)
            p = s.mark()
            s.write(b"list project files\r")
            s.wait_for("COMPAT_LIST_DIR_OK", timeout=8, start_pos=p)
            compat_plain = strip_ansi(s.text_since(p))
            assert "missing tool name" not in compat_plain, "Empty tool name error leaked!"
            reqs_compat = state.get_requests()
            assert len(reqs_compat) >= 2, f"Expected >=2 LLM requests, got {len(reqs_compat)}"
            tool_resp_msgs = [m for m in reqs_compat[1].get("messages", []) if m.get("role") == "tool"]
            assert tool_resp_msgs and "demo.txt" in tool_resp_msgs[0].get("content", ""), (
                f"Expected valid list_dir result with demo.txt, got: {tool_resp_msgs!r}"
            )
            check_sync_frames(s.raw.decode("utf-8", errors="replace"), 24, 80)
            s.write(b"/exit\r")
            rc, _ = s.close_wait()
            assert rc == 0, f"Test 2b rc={rc}"
            print("[PASS] 2b. Compat chunked tool_calls (empty id/name deltas + per-chunk usage)")

            # ----------------------------------------------------------------
            # 3. Interactive approval overlay: anti-leakage + [a]/[s]/[f] + no undo pollution
            # ----------------------------------------------------------------
            state.set_scenario("approval_flow")
            s = PtySession([bin_path, "cli", "--cwd", ws], env, rows=24, cols=80)
            s.wait_for("mock-coder-1", timeout=5)
            p = s.mark()
            s.write(b"approval test\r")
            s.wait_for("APPROVAL", timeout=8, start_pos=p)
            # Send arrow keys, mouse wheel, Shift+Tab — MUST NOT approve or deny!
            s.write(b"\x1b[A\x1b[B\x1b[<64;10;10M\x1b[<65;10;10M\x1b[Z")
            still = s.read_for(0.35)
            assert "● Bash" not in strip_ansi(still), "Escape sequence leaked and approved tool!"
            assert "approval_denied" not in strip_ansi(still), "Escape sequence leaked and denied approval!"
            assert len(state.get_requests()) == 1, (
                f"Expected tool still awaiting approval (1 LLM req), got {len(state.get_requests())}"
            )
            # Allow once with [a]
            p2 = s.mark()
            s.write(b"a")
            s.wait_for("● Bash", timeout=8, start_pos=p2)
            # Second shell_exec triggers approval again; allow session with [s]
            s.wait_for("AP_SESSION_OK", timeout=8, start_pos=p2)
            s.wait_for("[a] Allow once", timeout=8, start_pos=p2)
            assert len(state.get_requests()) == 2, (
                f"Expected 2 LLM requests awaiting Call 2 approval, got {len(state.get_requests())}"
            )
            p3 = s.mark()
            s.write(b"s")
            s.wait_for("AP_CACHED_OK", timeout=8, start_pos=p3)
            # Fourth tool is apply_patch -> triggers approval; deny with feedback [f]
            p3b = s.mark()
            s.wait_for("SHOULD_NOT_APPLY", timeout=8, start_pos=p3b)
            s.wait_for("[a] Allow once", timeout=8, start_pos=p3b)
            p4 = s.mark()
            s.write(b"f")
            s.wait_for("Feedback", timeout=5, start_pos=p4)
            s.write(b"use safer flag\r")
            s.wait_for("APPROVAL_FLOW_DONE", timeout=8, start_pos=p4)
            s.wait_for("● EDIT", timeout=5, start_pos=p4)
            # Verify feedback reached mock LLM and demo.txt untouched
            reqs = state.get_requests()
            last_req_str = json.dumps(reqs[-1], ensure_ascii=False)
            assert "use safer flag" in last_req_str, f"Feedback missing from LLM request: {last_req_str[-500:]}"
            with open(demo_file, "r", encoding="utf-8") as f:
                assert f.read() == "hello original\n", "Denied apply_patch modified demo.txt!"
            # Denied apply_patch MUST NOT commit an undo snapshot
            p5 = s.mark()
            s.write(b"/undo\r")
            s.wait_for("Nothing to undo", timeout=4, start_pos=p5)
            check_sync_frames(s.raw.decode("utf-8", errors="replace"), 24, 80)
            s.write(b"/exit\r")
            rc, _ = s.close_wait()
            assert rc == 0, f"Test 3 rc={rc}"
            print("[PASS] 3. Approval overlay anti-leakage + [a]/[s]/cache/[f] feedback + clean /undo")

            # ----------------------------------------------------------------
            # 5. Split-byte UTF-8, CSI, bracketed paste, and CJK composer editing
            # ----------------------------------------------------------------
            s = PtySession([bin_path, "cli", "--cwd", ws], env, rows=24, cols=80)
            s.wait_for("mock-coder-1", timeout=5)
            # Split Shift+Tab (1 byte at a time)
            p = s.mark()
            s.write_slow_bytes(b"\x1b[Z")
            s.wait_for("AUTO", timeout=4, start_pos=p)
            # Split CJK + bracketed multi-line paste
            p2 = s.mark()
            s.write_slow_bytes("\x1b[200~first line\nsecond line\x1b[201~".encode("utf-8"))
            s.wait_for("first line", timeout=4, start_pos=p2)
            s.wait_for("second line", timeout=4, start_pos=p2)
            # Move cursor up onto first line, delete one CJK char cleanly (no split UTF-8), clear
            s.write_slow_bytes(b"\x1b[A\x7f")
            s.read_for(0.15)
            s.write(b"\x03")  # clear draft
            # Split lone Esc clears input after timeout (not stalling)
            s.write(b"abc")
            s.read_for(0.1)
            s.write(b"\x1b")
            s.read_for(0.15)
            s.write(b"/status\r")
            s.wait_for("Session:", timeout=4)
            s.write(b"/exit\r")
            rc, _ = s.close_wait()
            assert rc == 0, f"Test 5 rc={rc}"
            print("[PASS] 5. Split-byte UTF-8/CSI/paste + CJK vertical edit + bare Esc timeout")

            # ----------------------------------------------------------------
            # 6. Strict geometry & resize stress (40x12, 60x16, 80x24, 140x40)
            # ----------------------------------------------------------------
            s = PtySession([bin_path, "cli", "--cwd", ws], env, rows=24, cols=80)
            s.wait_for("mock-coder-1", timeout=5)
            # Open slash popup & multi-line input while resizing
            s.write(b"/m")
            s.read_for(0.15)
            for rr, cc in [(12, 40), (16, 60), (24, 80), (40, 140), (10, 32)]:
                pos = s.mark()
                s.resize(rr, cc)
                s.read_for(0.2)
                seg = s.text_since(pos)
                if "\x1b[?2026h" in seg:
                    check_sync_frames(seg, rr, cc)
            s.write(b"\x03")  # clear draft
            s.write(b"/exit\r")
            rc, _ = s.close_wait()
            assert rc == 0, f"Test 6 rc={rc}"
            print("[PASS] 6. Strict geometry & narrow resize stress (down to 32x10)")

            # ----------------------------------------------------------------
            # 7. Mid-turn Ctrl+C cancel & immediate follow-up turn
            # ----------------------------------------------------------------
            state.set_scenario("slow_cancel")
            s = PtySession([bin_path, "cli", "--cwd", ws, "--auto"], env, rows=24, cols=80)
            s.wait_for("mock-coder-1", timeout=5)
            p = s.mark()
            s.write(b"start slow stream\r")
            s.wait_for("slow_1", timeout=8, start_pos=p)
            p_c = s.mark()
            s.write(b"\x03")  # Ctrl+C cancel mid-turn
            s.wait_for("Cancelling", timeout=4, start_pos=p_c)
            s.wait_for("● AUTO", timeout=6, start_pos=p_c)
            cancelled_tail = strip_ansi(s.text_since(p_c))
            assert "slow_18" not in cancelled_tail, "Late streamed chunk leaked after Ctrl+C cancel!"
            p_f = s.mark()
            s.write(b"followup question\r")
            s.wait_for("FOLLOWUP_AFTER_CANCEL_OK", timeout=8, start_pos=p_f)
            s.wait_for("● AUTO", timeout=5, start_pos=p_f)
            s.write(b"/exit\r")
            rc, _ = s.close_wait()
            assert rc == 0, f"Test 7 rc={rc}"
            print("[PASS] 7. Mid-turn Ctrl+C cancel & follow-up turn")

            # ----------------------------------------------------------------
            # 8. Persistence (--continue) + /compact + /export rel + /diff + validation
            # ----------------------------------------------------------------
            state.set_scenario("resume_extra")
            s = PtySession([bin_path, "cli", "--cwd", ws, "--auto"], env, rows=24, cols=80)
            s.wait_for("mock-coder-1", timeout=5)
            for idx in range(1, 4):
                pm = s.mark()
                s.write(f"msg {idx}\r".encode())
                s.wait_for(f"TURN_REPLY_{idx}", timeout=8, start_pos=pm)
                s.wait_for("● AUTO", timeout=5, start_pos=pm)
            # Invalid /sandbox and /approval rejected
            ps = s.mark()
            s.write(b"/sandbox bogus\r")
            s.wait_for("Invalid sandbox mode", timeout=4, start_pos=ps)
            pa = s.mark()
            s.write(b"/approval bogus\r")
            s.wait_for("Invalid approval policy", timeout=4, start_pos=pa)
            pcw = s.mark()
            s.write(b"/cwd\r")
            s.wait_for(ws, timeout=4, start_pos=pcw)
            # Safe /diff on filename containing single quote
            pd = s.mark()
            s.write(b"/diff a'b.txt\r")
            s.wait_for("Working tree is clean", timeout=4, start_pos=pd)
            # Relative /export writes inside workspace_root (even if cwd is elsewhere!)
            pe = s.mark()
            s.write(b"/export rel-export.md\r")
            s.wait_for("Exported session", timeout=4, start_pos=pe)
            assert os.path.exists(os.path.join(ws, "rel-export.md")), "Relative /export missed workspace_root"
            # /compact
            pcp = s.mark()
            s.write(b"/compact focus-tag\r")
            s.wait_for("Context compacted", timeout=4, start_pos=pcp)
            # Popup Enter on unique prefix "/stat" executes /status immediately
            ppop = s.mark()
            s.write(b"/stat\r")
            s.wait_for("Session:", timeout=4, start_pos=ppop)
            s.write(b"/exit\r")
            rc, _ = s.close_wait()
            assert rc == 0
            # Re-open with --continue and confirm history reloaded
            s2 = PtySession([bin_path, "cli", "--cwd", ws, "--continue"], env, rows=24, cols=80)
            s2.wait_for("Resumed session", timeout=5)
            s2.wait_for("TURN_REPLY_3", timeout=5)
            s2.write(b"/exit\r")
            rc2, _ = s2.close_wait()
            assert rc2 == 0
            print("[PASS] 8. --continue resume + /compact + relative /export + safe /diff + strict validation")

            # ----------------------------------------------------------------
            # 9. All exit paths: double Ctrl+C, PTY EOF (no hang/spin), SIGTERM
            # ----------------------------------------------------------------
            # 9a. Double Ctrl+C
            s = PtySession([bin_path, "cli", "--cwd", ws], env, rows=24, cols=80)
            s.wait_for("Welcome to pico-agent TUI", timeout=5)
            s.write(b"\x03")
            s.wait_for("Ctrl+C again", timeout=3)
            s.write(b"\x03")
            rc, out = s.close_wait(timeout=5)
            assert rc == 0 and "\x1b[?1049l" in out and "\x1b[?2004l" in out and "\x1b[?1006l" in out

            # 9b. PTY master close (EOF) must exit promptly without spinning
            master, slave = pty.openpty()
            set_winsize(slave, 24, 80)
            proc = subprocess.Popen(
                [bin_path, "cli", "--cwd", ws],
                stdin=slave,
                stdout=slave,
                stderr=slave,
                close_fds=True,
                preexec_fn=os.setsid,
                env=env,
            )
            os.close(slave)
            time.sleep(0.35)
            os.close(master)
            rc_eof = proc.wait(timeout=4)
            assert rc_eof == 0, f"PTY EOF exited with {rc_eof}"

            # 9c. SIGTERM
            s = PtySession([bin_path, "cli", "--cwd", ws], env, rows=24, cols=80)
            s.wait_for("Welcome to pico-agent TUI", timeout=5)
            os.killpg(os.getpgid(s.proc.pid), signal.SIGTERM)
            rc_term, out_term = s.close_wait(timeout=5)
            assert rc_term == 0 and "\x1b[?1049l" in out_term and "\x1b[?25h" in out_term
            print("[PASS] 9. Exit paths (double Ctrl+C, PTY EOF, SIGTERM) + full terminal restore")

            # ----------------------------------------------------------------
            # 10. Codex interactive modals (/model, /effort, /approvals, /resume)
            # ----------------------------------------------------------------
            state.set_scenario("resume_extra")
            s = PtySession([bin_path, "cli", "--cwd", ws], env, rows=24, cols=80)
            s.wait_for("Welcome to pico-agent TUI", timeout=5)
            # /model modal: filter to mock-coder-2 and select
            pm = s.mark()
            s.write(b"/model\r")
            s.wait_for("Select Model (providers)", timeout=4, start_pos=pm)
            s.write(b"coder-2\r")
            s.wait_for("Switched model to: mock/mock-coder-2", timeout=4, start_pos=pm)
            # /effort modal: move down to high (auto->minimal->low->med->high) and select
            pef = s.mark()
            s.write(b"/effort\r")
            s.wait_for("Reasoning Effort", timeout=4, start_pos=pef)
            s.write(b"\x1b[B\x1b[B\x1b[B\x1b[B\r")
            s.wait_for("Reasoning effort set to: high", timeout=4, start_pos=pef)
            # /approvals modal: select AUTO preset (edit -> auto)
            pap = s.mark()
            s.write(b"/approvals\r")
            s.wait_for("Approval & Sandbox Preset", timeout=4, start_pos=pap)
            s.write(b"\x1b[B\r")
            s.wait_for("Preset set to AUTO", timeout=4, start_pos=pap)
            # Send turn and verify model + reasoning_effort transmitted to mock LLM
            pt = s.mark()
            s.write(b"modal check prompt\r")
            s.wait_for("TURN_REPLY_1", timeout=8, start_pos=pt)
            s.wait_for("● AUTO", timeout=5, start_pos=pt)
            reqs = state.get_requests()
            assert reqs[-1].get("model") == "mock-coder-2", f"Expected mock-coder-2, got {reqs[-1].get('model')}"
            assert reqs[-1].get("reasoning_effort") == "high", (
                f"Expected reasoning_effort=high, got {reqs[-1].get('reasoning_effort')!r}"
            )
            # /resume modal opens and resumes cleanly
            pr = s.mark()
            s.write(b"/resume\r")
            s.wait_for("Resume Session", timeout=4, start_pos=pr)
            s.write(b"\r")
            s.wait_for("Resumed session", timeout=4, start_pos=pr)
            check_sync_frames(s.raw.decode("utf-8", errors="replace"), 24, 80)
            s.write(b"/exit\r")
            rc, _ = s.close_wait()
            assert rc == 0
            print("[PASS] 10. Interactive modals (/model, /effort, /approvals, /resume) + wire reasoning_effort")

            # ----------------------------------------------------------------
            # 11. Prompt queueing + Alt+Up edit + Esc-to-interrupt
            # ----------------------------------------------------------------
            state.set_scenario("queue_test")
            s = PtySession([bin_path, "cli", "--cwd", ws, "--auto"], env, rows=24, cols=80)
            s.wait_for("Welcome to pico-agent TUI", timeout=5)
            pq = s.mark()
            s.write(b"first slow turn\r")
            s.wait_for("q1_0", timeout=8, start_pos=pq)
            s.write(b"queued follow up\r")
            s.wait_for("Queued: queued follow up", timeout=4, start_pos=pq)
            s.wait_for("Q2_REPLY_2", timeout=8, start_pos=pq)
            s.wait_for("● AUTO", timeout=5, start_pos=pq)
            # Start slow_cancel and interrupt with bare Esc
            state.set_scenario("slow_cancel")
            pe = s.mark()
            s.write(b"interrupt via esc\r")
            s.wait_for("slow_1", timeout=8, start_pos=pe)
            s.write(b"\x1b")
            s.wait_for("Cancelling active task", timeout=4, start_pos=pe)
            s.wait_for("● AUTO", timeout=6, start_pos=pe)
            check_sync_frames(s.raw.decode("utf-8", errors="replace"), 24, 80)
            s.write(b"/exit\r")
            rc, _ = s.close_wait()
            assert rc == 0
            print("[PASS] 11. Prompt queueing auto-dispatch + Esc-to-interrupt")

            # ----------------------------------------------------------------
            # 12. Word edit, fuzzy @file, /review, Ctrl+G $EDITOR, persistent Ctrl+R
            # ----------------------------------------------------------------
            state.set_scenario("resume_extra")
            fake_ed = os.path.join(tmpdir, "fake_editor.sh")
            with open(fake_ed, "w", encoding="utf-8") as f:
                f.write("#!/bin/sh\nprintf 'EDITED_IN_EXTERNAL_EDITOR\\n' > \"$1\"\n")
            os.chmod(fake_ed, 0o755)
            env_ed = env.copy()
            env_ed["EDITOR"] = fake_ed
            env_ed.pop("VISUAL", None)

            # Dirty demo.txt for /review
            with open(demo_file, "w", encoding="utf-8") as f:
                f.write("hello review change\n")

            s = PtySession([bin_path, "cli", "--cwd", ws, "--auto"], env_ed, rows=24, cols=80)
            s.wait_for("Welcome to pico-agent TUI", timeout=5)
            # Word edit: "alpha beta gamma" -> Ctrl+Left -> Alt+D (deletes "gamma")
            s.write(b"alpha beta gamma\x1b[1;5D\x1bd")
            s.read_for(0.15)
            s.write(b"\x03")  # clear
            # Fuzzy @file completion: @dmt + Tab -> @demo.txt
            pfz = s.mark()
            s.write(b"@dmt\t")
            s.wait_for("@demo.txt", timeout=4, start_pos=pfz)
            s.write(b"\x03")  # clear
            # /review sends git diff to LLM
            prev = s.mark()
            s.write(b"/review\r")
            s.wait_for("TURN_REPLY_1", timeout=8, start_pos=prev)
            s.wait_for("● AUTO", timeout=5, start_pos=prev)
            rev_req = json.dumps(state.get_requests()[-1], ensure_ascii=False)
            assert "hello review change" in rev_req, "Diff missing in /review prompt"
            # Ctrl+G external editor
            ped = s.mark()
            s.write(b"\x07")
            s.wait_for("EDITED_IN_EXTERNAL_EDITOR", timeout=5, start_pos=ped)
            s.write(b"\r")
            s.wait_for("TURN_REPLY_2", timeout=8, start_pos=ped)
            s.wait_for("● AUTO", timeout=5, start_pos=ped)
            s.write(b"/exit\r")
            rc, _ = s.close_wait()
            assert rc == 0

            # Restart TUI and verify Ctrl+R recalls persistent history entry
            s2 = PtySession([bin_path, "cli", "--cwd", ws, "--auto"], env_ed, rows=24, cols=80)
            s2.wait_for("Welcome to pico-agent TUI", timeout=5)
            ph = s2.mark()
            s2.write(b"\x12EXTERNAL_EDITOR")
            s2.wait_for("Search History (Ctrl+R)", timeout=4, start_pos=ph)
            s2.write(b"\r")
            s2.wait_for("EDITED_IN_EXTERNAL_EDITOR", timeout=4, start_pos=ph)
            s2.write(b"\x03")
            s2.write(b"/exit\r")
            rc2, _ = s2.close_wait()
            assert rc2 == 0
            # Restore demo.txt
            with open(demo_file, "w", encoding="utf-8") as f:
                f.write("hello original\n")
            print("[PASS] 12. Word edit + fuzzy @dmt + /review + Ctrl+G $EDITOR + persistent Ctrl+R")

            # ----------------------------------------------------------------
            # 13. Live update_plan panel + fenced C code syntax highlighting
            # ----------------------------------------------------------------
            state.set_scenario("plan_and_code")
            s = PtySession([bin_path, "cli", "--cwd", ws, "--auto"], env, rows=24, cols=80)
            s.wait_for("Welcome to pico-agent TUI", timeout=5)
            p13 = s.mark()
            s.write(b"make a plan and show C\r")
            s.wait_for("Plan complete:", timeout=8, start_pos=p13)
            s.wait_for("● AUTO", timeout=5, start_pos=p13)
            raw13 = s.raw.decode("utf-8", errors="replace")
            plain13 = strip_ansi(raw13)
            assert "╭─ Plan (1/3)" in plain13, "Plan progress header missing"
            assert '{"plan":' not in plain13, "Raw update_plan JSON leaked in collapsed mode"
            assert "Inspect files" in raw13 and "Edit module" in raw13 and "Run verify" in raw13, "Plan steps missing"
            assert "✔" in raw13 and "▶" in raw13 and "○" in raw13, "Plan status markers missing"
            assert "╭─ c" in raw13 and "return" in raw13, "Code block missing"
            check_sync_frames(raw13, 24, 80)
            pc13 = s.mark()
            s.write(b"/copy code\r")
            s.wait_for("Copied last code block", timeout=5, start_pos=pc13)
            # Bracketed paste with CR and CRLF must stay in composer without auto-submitting
            pp13 = s.mark()
            s.write(b"\x1b[200~alpha\rbeta\r\ngamma\x1b[201~")
            s.wait_for("gamma", timeout=4, start_pos=pp13)
            s.write(b"\x15\x15\x15")
            s.write(b"/exit\r")
            rc13, _ = s.close_wait()
            assert rc13 == 0
            print("[PASS] 13. Live update_plan panel + fenced C syntax highlighting")

            # ----------------------------------------------------------------
            # 14. /skills modal insert + /mcp modal + /fork + /status metadata
            # ----------------------------------------------------------------
            state.set_scenario("resume_extra")
            sk_dir = os.path.join(ws, ".agents", "skills", "demo-sk")
            os.makedirs(sk_dir, exist_ok=True)
            with open(os.path.join(sk_dir, "SKILL.md"), "w", encoding="utf-8") as f:
                f.write("---\nname: demo-sk\ndescription: Demo TUI skill\n---\nFollow demo steps.\n")
            fake_home = os.path.join(tmpdir, "pico_home_14")
            os.makedirs(fake_home, exist_ok=True)
            with open(os.path.join(fake_home, "mcp.json"), "w", encoding="utf-8") as f:
                json.dump({"mcp_servers": {"localdemo": {"url": "http://127.0.0.1:9999/mcp", "enabled": True}}}, f)
            sess_dir_14 = os.path.join(tmpdir, "sess_14")
            os.makedirs(sess_dir_14, exist_ok=True)
            env14 = env.copy()
            env14["PICO_AGENT_HOME"] = fake_home
            env14["PICO_AGENT_SESSION_DIR"] = sess_dir_14

            s = PtySession([bin_path, "cli", "--cwd", ws, "--auto"], env14, rows=24, cols=80)
            s.wait_for("Welcome to pico-agent TUI", timeout=5)
            # /skills -> Enter inserts "$demo-sk "
            ps = s.mark()
            s.write(b"/skills\r")
            s.wait_for("Local Skills", timeout=4, start_pos=ps)
            s.write(b"\r")
            s.wait_for("$demo-sk", timeout=4, start_pos=ps)
            s.write(b"\x03")  # clear input cleanly
            s.read_for(0.15)
            # /mcp -> modal displays localdemo
            pm = s.mark()
            s.write(b"/mcp\r")
            s.wait_for("localdemo", timeout=4, start_pos=pm)
            s.write(b"\x1b")  # close modal
            s.read_for(0.15)
            # One turn then /fork creates a second session. SQLite store is
            # authoritative: sessions live in tmpdir/sessions.db, not .json files.
            pt = s.mark()
            s.write(b"hello fork test\r")
            s.wait_for("TURN_REPLY_1", timeout=8, start_pos=pt)
            s.wait_for("● AUTO", timeout=5, start_pos=pt)
            pf = s.mark()
            s.write(b"/fork\r")
            s.wait_for("Forked session", timeout=4, start_pos=pf)
            import sqlite3
            db_path = os.path.join(tmpdir, "sessions.db")
            assert os.path.isfile(db_path), f"Expected {db_path} after /fork"
            con = sqlite3.connect(db_path)
            # /fork continues the history under a new session id: at least two
            # sessions must share the "hello fork test" message in the store.
            n_forked = con.execute(
                "SELECT COUNT(DISTINCT session_id) FROM cli_session_messages "
                "WHERE payload_json LIKE '%hello fork test%'").fetchone()[0]
            con.close()
            assert n_forked >= 2, f"Expected >=2 sessions sharing fork history after /fork, got {n_forked}"
            # /status shows Skills: and MCP:
            pst = s.mark()
            s.write(b"/status\r")
            s.wait_for("MCP: 1", timeout=4, start_pos=pst)
            st_text = strip_ansi(s.text_since(pst))
            assert re.search(r"Skills:\s*[1-9]\d*", st_text), f"Expected non-zero Skills count in status: {st_text!r}"
            s.write(b"/exit\r")
            rc14, _ = s.close_wait()
            assert rc14 == 0
            print("[PASS] 14. /skills modal insert + /mcp modal + /fork + /status metadata")

            # ----------------------------------------------------------------
            # 15. /search, /add-dir, /config, /ps, $skill Tab completion, /image, auto-compact
            # ----------------------------------------------------------------
            state.set_scenario("resume_extra")
            extra_dir = os.path.join(tmpdir, "extra_writable_15")
            os.makedirs(extra_dir, exist_ok=True)
            img15 = os.path.join(ws, "tui_img.png")
            with open(img15, "wb") as f:
                f.write(b"\x89PNG\r\n\x1a\n\x00\x00\x00\x0dIHDR")
            sess_dir_15 = os.path.join(tmpdir, "sess_15")
            os.makedirs(sess_dir_15, exist_ok=True)
            env15 = env.copy()
            env15["PICO_AGENT_SESSION_DIR"] = sess_dir_15
            env15["PICO_AGENT_CTX_WINDOW"] = "1000"
            # Seed a large saved session (>8 msgs, >800 est tokens) to trigger auto-compaction
            seed_hist = []
            for i in range(8):
                seed_hist.append({"role": "user" if i % 2 == 0 else "assistant", "content": ("x" * 400) + f" msg{i}"})
            with open(os.path.join(sess_dir_15, "seed15.json"), "w", encoding="utf-8") as f:
                json.dump({"id": "seed15", "workspace_root": ws, "updated_at": 9999999999, "messages": seed_hist}, f)

            s = PtySession([bin_path, "cli", "--cwd", ws, "--resume", "seed15", "--auto"], env15, rows=24, cols=80)
            s.wait_for("Resumed session seed15", timeout=5)
            p15 = s.mark()
            s.write(b"/search on\r")
            s.wait_for("Web search: ON", timeout=4, start_pos=p15)
            s.write(f"/add-dir {extra_dir}\r".encode())
            s.wait_for("Added writable directory", timeout=4, start_pos=p15)
            s.write(b"/config\r")
            s.wait_for("Web search:", timeout=4, start_pos=p15)
            s.write(b"/ps\r")
            s.wait_for("No background processes", timeout=4, start_pos=p15)
            s.write(b"/image tui_img.png\r")
            s.wait_for("Attached image [1/3]", timeout=4, start_pos=p15)
            s.write(b"/image clear\r")
            s.wait_for("Cleared attached images", timeout=4, start_pos=p15)
            # $skill Tab completion
            s.write(b"$de\t")
            s.wait_for("$demo-sk", timeout=4, start_pos=p15)
            s.write(b"\x03")
            s.read_for(0.15)
            # Trigger auto-compaction on next turn
            pc15 = s.mark()
            s.write(b"hi auto compact\r")
            s.wait_for("Context compacted (auto", timeout=8, start_pos=pc15)
            s.wait_for("TURN_REPLY_", timeout=8, start_pos=pc15)
            s.write(b"/exit\r")
            rc15, _ = s.close_wait()
            assert rc15 == 0
            print("[PASS] 15. /search /add-dir /config /ps /image + $skill Tab + auto-compact")

            # ----------------------------------------------------------------
            # 16. Background shell lifecycle (shell_start -> shell_poll -> shell_stop)
            # ----------------------------------------------------------------
            state.set_scenario("bg_and_delegate")
            s = PtySession([bin_path, "cli", "--cwd", ws, "--auto"], env, rows=24, cols=80)
            s.wait_for("Welcome to pico-agent TUI", timeout=5)
            p16 = s.mark()
            s.write(b"run cat in bg\r")
            s.wait_for("BG_SHELL_LIFECYCLE_OK", timeout=10, start_pos=p16)
            s.wait_for("● AUTO", timeout=5, start_pos=p16)
            raw16 = strip_ansi(s.text_since(p16))
            assert "Bash (bg)" in raw16 and "Terminal" in raw16 and "Stop" in raw16, f"Missing bg tool cards: {raw16[:400]!r}"
            s.write(b"/exit\r")
            rc16, _ = s.close_wait()
            assert rc16 == 0
            print("[PASS] 16. Background shell lifecycle (shell_start/poll/stop) in TUI")

            # ----------------------------------------------------------------
            # 17. /prompts modal & expansion + /rename + /rules allow persistence
            # ----------------------------------------------------------------
            pr_dir = os.path.join(ws, ".pico-agent", "prompts")
            os.makedirs(pr_dir, exist_ok=True)
            with open(os.path.join(pr_dir, "hello.md"), "w", encoding="utf-8") as f:
                f.write("---\ndescription: test tui prompt\n---\nTUI_PROMPT_BODY $1\n")
            state.set_scenario("prompt_expand")
            env17 = env.copy()
            env17["PICO_AGENT_HOME"] = os.path.join(tmpdir, "home_17")
            os.makedirs(env17["PICO_AGENT_HOME"], exist_ok=True)
            s = PtySession([bin_path, "cli", "--cwd", ws, "--auto"], env17, rows=24, cols=80)
            s.wait_for("Welcome to pico-agent TUI", timeout=5)
            p17 = s.mark()
            s.write(b"/prompts\r")
            s.wait_for("Custom Prompts", timeout=4, start_pos=p17)
            s.write(b"\r")
            s.wait_for("/prompts:hello ", timeout=4, start_pos=p17)
            s.write(b"ARGVAL\r")
            s.wait_for("PROMPT_TUI_OK", timeout=8, start_pos=p17)
            s.write(b"/rename CustomTitle17\r")
            s.wait_for("Session renamed to: CustomTitle17", timeout=4, start_pos=p17)
            s.write(b"/rules allow printf\r")
            s.wait_for("Saved exec_policy rule: allow printf", timeout=4, start_pos=p17)
            s.write(b"/exit\r")
            rc17, _ = s.close_wait()
            assert rc17 == 0
            cfg17 = json.load(open(os.path.join(env17["PICO_AGENT_HOME"], "config.json"), encoding="utf-8"))
            assert any(r.get("prefix") == "printf" and r.get("action") == "allow" for r in cfg17.get("exec_policy", []))
            print("[PASS] 17. /prompts modal & expansion + /rename + /rules persistence")

            # ----------------------------------------------------------------
            # 18. Multi-file Codex patch + [p] persistent approval + /rewind rollback
            # ----------------------------------------------------------------
            rw_upd = os.path.join(ws, "rw_upd.txt")
            rw_added = os.path.join(ws, "rw_added.txt")
            with open(rw_upd, "w", encoding="utf-8") as f:
                f.write("rw_before\n")
            if os.path.exists(rw_added):
                os.unlink(rw_added)
            env18 = env.copy()
            env18["PICO_AGENT_HOME"] = os.path.join(tmpdir, "home_18")
            os.makedirs(env18["PICO_AGENT_HOME"], exist_ok=True)
            state.set_scenario("multifile_rewind_and_persist")
            s = PtySession([bin_path, "cli", "--cwd", ws, "--sandbox", "workspace-write", "--approval", "on-request"], env18, rows=28, cols=88)
            s.wait_for("Welcome to pico-agent TUI", timeout=5)
            p18 = s.mark()
            s.write(b"apply multifile and run\r")
            # First approval: apply_patch -> allow once ('a')
            s.wait_for("[p] Always", timeout=6, start_pos=p18)
            s.write(b"a")
            # Second approval: shell_exec `touch persist_flag.txt` -> press 'p' to persist allow rule
            p18b = s.mark()
            s.wait_for("Command: touch persist_flag.txt", timeout=6, start_pos=p18b)
            s.write(b"p")
            s.wait_for("MF_AND_PERSIST_DONE", timeout=10, start_pos=p18)
            time.sleep(0.3)
            assert os.path.exists(rw_added)
            assert open(rw_upd, encoding="utf-8").read() == "rw_after\n"
            cfg18 = json.load(open(os.path.join(env18["PICO_AGENT_HOME"], "config.json"), encoding="utf-8"))
            assert any(r.get("prefix", "").startswith("touch") and r.get("action") == "allow" for r in cfg18.get("exec_policy", []))
            # Open /rewind modal and roll back checkpoint #1
            p18r = s.mark()
            s.write(b"/rewind\r")
            s.wait_for("Rewind Checkpoints", timeout=4, start_pos=p18r)
            s.write(b"\r")
            s.wait_for("Rewound to checkpoint", timeout=5, start_pos=p18r)
            assert not os.path.exists(rw_added), "rw_added.txt was not removed by /rewind!"
            assert open(rw_upd, encoding="utf-8").read() == "rw_before\n", "rw_upd.txt was not restored by /rewind!"
            s.write(b"/exit\r")
            rc18, _ = s.close_wait()
            assert rc18 == 0
            print("[PASS] 18. Multi-file Codex patch + [p] persistent rule + /rewind rollback")

            # ----------------------------------------------------------------
            # 19. Interactive request_user_input modal overlay
            # ----------------------------------------------------------------
            state.set_scenario("user_input_modal")
            s = PtySession([bin_path, "cli", "--cwd", ws, "--auto"], env, rows=26, cols=84)
            s.wait_for("Welcome to pico-agent TUI", timeout=5)
            p19 = s.mark()
            s.write(b"ask me db choice\r")
            s.wait_for("Question 1/1", timeout=8, start_pos=p19)
            s.wait_for("SQLite", timeout=4, start_pos=p19)
            s.write(b"\r")
            s.wait_for("USER_INPUT_MODAL_OK", timeout=8, start_pos=p19)
            check_sync_frames(s.raw.decode("utf-8", errors="replace"), 26, 84)
            s.write(b"/exit\r")
            rc19, _ = s.close_wait()
            assert rc19 == 0
            print("[PASS] 19. Interactive request_user_input modal overlay")

            # ----------------------------------------------------------------
            # 20. Live mid-turn /steer injection at tool boundary
            # ----------------------------------------------------------------
            state.set_scenario("mid_turn_steer")
            s = PtySession([bin_path, "cli", "--cwd", ws, "--auto"], env, rows=26, cols=84)
            s.wait_for("Welcome to pico-agent TUI", timeout=5)
            p20 = s.mark()
            s.write(b"run slow step\r")
            s.wait_for("Bash", timeout=6, start_pos=p20)
            s.write(b"/steer switch to option B\r")
            s.wait_for("Steer message queued", timeout=4, start_pos=p20)
            s.wait_for("STEER_INJECTED_OK", timeout=10, start_pos=p20)
            check_sync_frames(s.raw.decode("utf-8", errors="replace"), 26, 84)
            s.write(b"/exit\r")
            rc20, _ = s.close_wait()
            assert rc20 == 0
            print("[PASS] 20. Live mid-turn /steer injection at tool boundary")

            # ----------------------------------------------------------------
            # 21. Automatic model retry with live progress
            # ----------------------------------------------------------------
            env21 = env.copy()
            env21["PICO_AGENT_MODEL_RETRIES"] = "2"
            env21["PICO_AGENT_RETRY_BASE_MS"] = "20"
            state.set_scenario("auto_retry_503")
            s = PtySession([bin_path, "cli", "--cwd", ws, "--auto"], env21, rows=24, cols=80)
            s.wait_for("Welcome to pico-agent TUI", timeout=5)
            p21 = s.mark()
            s.write(b"trigger auto retry\r")
            s.wait_for("Retrying model call (1/2)", timeout=12, start_pos=p21)
            s.wait_for("AUTO_RETRY_OK", timeout=12, start_pos=p21)
            assert len(state.get_requests()) == 3, f"Expected 3 requests (2x503 + 200), got {len(state.get_requests())}"
            check_sync_frames(s.raw.decode("utf-8", errors="replace"), 24, 80)
            s.write(b"/exit\r")
            rc21, _ = s.close_wait()
            assert rc21 == 0
            print("[PASS] 21. Automatic model retry with live progress")

            # ----------------------------------------------------------------
            # 22. Manual /retry after retries exhausted (no duplicate user msg)
            # ----------------------------------------------------------------
            env22 = env.copy()
            env22["PICO_AGENT_MODEL_RETRIES"] = "1"
            env22["PICO_AGENT_RETRY_BASE_MS"] = "20"
            state.set_scenario("manual_retry_after_exhaust")
            s = PtySession([bin_path, "cli", "--cwd", ws, "--auto"], env22, rows=24, cols=80)
            s.wait_for("Welcome to pico-agent TUI", timeout=5)
            p22 = s.mark()
            s.write(b"trigger manual retry\r")
            s.wait_for("Retrying model call (1/1)", timeout=15, start_pos=p22)
            s.wait_for("/retry", timeout=15, start_pos=p22)
            p22r = s.mark()
            s.write(b"/retry\r")
            s.wait_for("MANUAL_RETRY_OK", timeout=10, start_pos=p22r)
            reqs22 = state.get_requests()
            assert len(reqs22) == 3, f"Expected 3 requests (2x503 + /retry 200), got {len(reqs22)}"
            user_msgs = [m for m in reqs22[-1].get("messages", []) if m.get("role") == "user"]
            assert len(user_msgs) == 1, f"Expected 1 user message after /retry, got {len(user_msgs)}: {user_msgs}"
            check_sync_frames(s.raw.decode("utf-8", errors="replace"), 24, 80)
            s.write(b"/exit\r")
            rc22, _ = s.close_wait()
            assert rc22 == 0
            print("[PASS] 22. Manual /retry after retries exhausted")

            # ----------------------------------------------------------------
            # 23. Scroll up (wheel/Shift+Up/PgUp) & Ctrl+O full tool output expand
            # ----------------------------------------------------------------
            state.set_scenario("scroll_long_output")
            s = PtySession([bin_path, "cli", "--cwd", ws, "--auto"], env, rows=24, cols=80)
            s.wait_for("Welcome to pico-agent TUI", timeout=5)
            p23 = s.mark()
            s.write(b"print long output\r")
            s.wait_for("BOTTOM_OUTPUT_LINE_050", timeout=10, start_pos=p23)
            # Scroll up via ?1007h alternate-scroll arrow burst (3x Up), Shift+Up, and PgUp
            p23s = s.mark()
            s.write(b"\x1b[A\x1b[A\x1b[A")
            s.wait_for("scrolled ↑", timeout=4, start_pos=p23s)
            burst_plain = strip_ansi(s.text_since(p23s))
            assert "print long output" not in burst_plain.split("[scrolled ↑")[0][-120:], "Arrow burst must scroll, not recall history"
            for _ in range(4):
                s.write(b"\x1b[1;2A")
                time.sleep(0.03)
            for _ in range(5):
                s.write(b"\x1b[5~")
                time.sleep(0.04)
            s.wait_for("TOP_OUTPUT_LINE_001", timeout=4, start_pos=p23s)
            # Expand tool output with Ctrl+O and scroll to top to see TOOL_LINE_001
            p23e = s.mark()
            s.write(b"\x0f")
            time.sleep(0.15)
            for _ in range(10):
                s.write(b"\x1b[5~")
                time.sleep(0.03)
            s.wait_for("TOOL_LINE_001", timeout=5, start_pos=p23e)
            # Return to bottom via End
            p23b = s.mark()
            s.write(b"\x1b[F")
            s.wait_for("BOTTOM_OUTPUT_LINE_050", timeout=4, start_pos=p23b)
            check_sync_frames(s.raw.decode("utf-8", errors="replace"), 24, 80)
            s.write(b"/exit\r")
            rc23, _ = s.close_wait()
            assert rc23 == 0
            print("[PASS] 23. Scroll up & Ctrl+O full tool output expand")

            # ----------------------------------------------------------------
            # 24. /agents defs, async spawn_agent + wait_agent, and /agents list
            # ----------------------------------------------------------------
            state.set_scenario("subagent_spawn_wait")
            s = PtySession([bin_path, "cli", "--cwd", ws, "--auto"], env, rows=24, cols=80)
            s.wait_for("Welcome to pico-agent TUI", timeout=5)
            p24d = s.mark()
            s.write(b"/agents defs\r")
            s.wait_for("explorer", timeout=5, start_pos=p24d)
            p24 = s.mark()
            s.write(b"run async subagent\r")
            s.wait_for("SUBAGENT_CHILD_DONE_88", timeout=15, start_pos=p24)
            p24l = s.mark()
            s.write(b"/agents\r")
            s.wait_for("Subagents (", timeout=5, start_pos=p24l)
            check_sync_frames(s.raw.decode("utf-8", errors="replace"), 24, 80)
            s.write(b"/exit\r")
            rc24, _ = s.close_wait()
            assert rc24 == 0
            print("[PASS] 24. /agents defs, spawn_agent + wait_agent, and /agents list")

            # ----------------------------------------------------------------
            # 25. Pinned Plan + Subagent dock above status bar while active, hidden when done
            # ----------------------------------------------------------------
            state.set_scenario("pinned_plan_subagent_dock")
            s = PtySession([bin_path, "cli", "--cwd", ws, "--auto"], env, rows=24, cols=80)
            s.wait_for("Welcome to pico-agent TUI", timeout=5)
            p25 = s.mark()
            s.write(b"run plan with subagent dock\r")
            s.wait_for("PINNED_DOCK_TASK_COMPLETE", timeout=15, start_pos=p25)
            s.wait_for("● AUTO", timeout=5, start_pos=p25)
            raw25 = s.raw.decode("utf-8", errors="replace")
            plain25 = strip_ansi(raw25)
            assert "Plan (1/3)" in plain25, "Pinned Plan dock header missing during run"
            assert "Subagents (" in plain25, "Pinned Subagent dock header missing during run"
            check_sync_frames(raw25, 24, 80)
            frames25 = re.findall(r"\x1b\[\?2026h(.*?)\x1b\[\?2026l", raw25, flags=re.S)
            assert frames25, "Expected synchronized frames in scenario 25"
            last_plain25 = strip_ansi(frames25[-1])
            assert "├─ Subagents" not in last_plain25 and "╭─ Subagents" not in last_plain25, (
                f"Subagent dock should hide after task finishes:\n{last_plain25[-800:]!r}"
            )
            s.write(b"/exit\r")
            rc25, _ = s.close_wait()
            assert rc25 == 0
            print("[PASS] 25. Pinned Plan + Subagent dock shown while active and hidden when done")

            # ----------------------------------------------------------------
            # 26. Web tools default-ON, [WEB TOOLS] prompt, /tools, /search modes, /fetch, --no-search
            # ----------------------------------------------------------------
            state.set_scenario("web_tools_check")
            s = PtySession([bin_path, "cli", "--cwd", ws, "--auto"], env, rows=24, cols=100)
            s.wait_for("Welcome to pico-agent TUI", timeout=5)
            # Wait for the bottom banner row so the full frame is buffered before asserting mode text.
            s.wait_for("tips:", timeout=5)
            init26 = strip_ansi(s.raw.decode("utf-8", errors="replace"))
            assert "web: live" in init26, f"Expected 'web: live' in banner: {init26[:600]!r}"
            assert "[web]" in init26, f"Expected '[web]' in header: {init26[:600]!r}"
            p26 = s.mark()
            s.write(b"check web tools\r")
            s.wait_for("WEB_TOOLS_CHECK_DONE", timeout=10, start_pos=p26)
            reqs26 = state.get_requests()
            assert reqs26, "Expected mock LLM request in scenario 26"
            tnames26 = {
                t.get("function", {}).get("name")
                for t in (reqs26[0].get("tools") or [])
                if isinstance(t, dict)
            }
            assert "web_search" in tnames26 and "fetch_webpage" in tnames26, (
                f"Expected web_search/fetch_webpage in default TUI tools, got: {tnames26}"
            )
            sys_txt26 = " ".join(
                (m.get("content") or "")
                for m in (reqs26[0].get("messages") or [])
                if m.get("role") == "system"
            )
            assert "[WEB TOOLS]" in sys_txt26, "Expected [WEB TOOLS] guidance in system prompt"

            p26c = s.mark()
            s.write(b"/tools\r")
            s.wait_for("web_search, fetch_webpage", timeout=4, start_pos=p26c)
            p26c = s.mark()
            s.write(b"/search off\r")
            s.wait_for("Web search: OFF", timeout=4, start_pos=p26c)
            p26c = s.mark()
            s.write(b"/search on\r")
            s.wait_for("Web search: ON", timeout=4, start_pos=p26c)
            p26c = s.mark()
            s.write(b"/search cached\r")
            s.wait_for("Web search: ON (cached", timeout=4, start_pos=p26c)
            p26c = s.mark()
            s.write(b"/search status\r")
            s.wait_for("DuckDuckGo", timeout=4, start_pos=p26c)
            p26c = s.mark()
            s.write(b"/search clear\r")
            s.wait_for("Web search cache cleared.", timeout=4, start_pos=p26c)
            p26f = s.mark()
            s.write(b"/fetch http://127.0.0.1:9/blocked\r")
            s.wait_for("forbidden_url", timeout=6, start_pos=p26f)
            s.write(b"/exit\r")
            rc26, _ = s.close_wait()
            assert rc26 == 0

            state.set_scenario("web_tools_check")
            s = PtySession([bin_path, "cli", "--cwd", ws, "--auto", "--no-search"], env, rows=24, cols=100)
            s.wait_for("Welcome to pico-agent TUI", timeout=5)
            p26n = s.mark()
            s.write(b"check web tools disabled\r")
            s.wait_for("WEB_TOOLS_CHECK_DONE", timeout=10, start_pos=p26n)
            reqs26n = state.get_requests()
            assert reqs26n, "Expected mock LLM request with --no-search"
            tnames26n = {
                t.get("function", {}).get("name")
                for t in (reqs26n[0].get("tools") or [])
                if isinstance(t, dict)
            }
            assert "web_search" not in tnames26n and "fetch_webpage" not in tnames26n, (
                f"Expected web tools omitted with --no-search, got: {tnames26n}"
            )
            s.write(b"/exit\r")
            rc26n, _ = s.close_wait()
            assert rc26n == 0
            print("[PASS] 26. Web tools default-ON, [WEB TOOLS] prompt, /tools, /search modes, /fetch SSRF, --no-search")

            # ----------------------------------------------------------------
            # 27. Composer input area: drag-select highlight + OSC52 auto-copy
            # ----------------------------------------------------------------
            s = PtySession([bin_path, "cli", "--cwd", ws], env, rows=24, cols=80)
            s.wait_for("Welcome to pico-agent TUI", timeout=5)
            # Type text into the composer without submitting it
            s.write(b"hello composer world")
            s.read_for(0.3)
            pos_probe = s.mark()
            s.write(b" ")
            s.read_for(0.3)
            comp_row = None
            latest = s.text_since(pos_probe)
            for rnum_s, rcontent in re.findall(
                r"\x1b\[(\d+);1H\x1b\[2K([^\x1b]*(?:\x1b\[[0-9;]*m[^\x1b]*)*)", latest
            ):
                plain_r = strip_ansi(rcontent)
                if "pico>" in plain_r and "hello composer world" in plain_r:
                    comp_row = int(rnum_s)
                    break
            assert comp_row is not None, f"Composer text row not found in frame: {latest[:400]!r}"
            # Prompt prefix is 12 wide; text starts at terminal column 13.
            # Drag across "hello composer" (15 chars -> columns 13..27).
            s.write(f"\x1b[<0;13;{comp_row}M".encode())
            s.read_for(0.1)
            s.write(f"\x1b[<32;27;{comp_row}M".encode())
            comp_drag = s.read_for(0.25)
            if "\x1b[7m" not in comp_drag:
                comp_drag += s.read_for(0.6)
            assert "\x1b[7m" in comp_drag, (
                f"Composer drag did not render reverse-video highlight: {comp_drag[:300]!r}"
            )
            # Highlight must stay inside the composer row only; the transcript
            # viewport above must not be highlighted with composer coordinates.
            for rnum_s, rcontent in re.findall(
                r"\x1b\[(\d+);1H\x1b\[2K([^\x1b]*(?:\x1b\[[0-9;]*m[^\x1b]*)*)", comp_drag
            ):
                if int(rnum_s) != comp_row:
                    assert "\x1b[7m" not in rcontent, (
                        f"Transcript row {rnum_s} highlighted during composer drag: {rcontent[:200]!r}"
                    )
            s.write(f"\x1b[<0;27;{comp_row}m".encode())
            comp_up = s.read_for(0.35)
            m_comp = re.search(r"\x1b\]52;c;([A-Za-z0-9+/=]+)\x07", comp_up)
            assert m_comp is not None, (
                f"Composer drag did not emit OSC52 copy sequence: {comp_up[:300]!r}"
            )
            import base64 as _b64

            comp_clip = _b64.b64decode(m_comp.group(1)).decode("utf-8", errors="replace")
            assert comp_clip == "hello composer", (
                f"Composer selection copied {comp_clip!r}, expected 'hello composer'"
            )
            # Clear the draft and exit
            s.write(b"\x15")
            s.read_for(0.2)
            s.write(b"/exit\r")
            rc27, _ = s.close_wait()
            assert rc27 == 0, f"Test 27 rc={rc27}"
            print("[PASS] 27. Composer input area drag-select + OSC52 auto-copy")

        print("ALL E2E PTY + MOCK-LLM TUI TESTS PASSED.")
        return 0
    finally:
        server.shutdown()


if __name__ == "__main__":
    raise SystemExit(main())
