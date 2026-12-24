#!/usr/bin/env python3
"""Minimal Content-Length framed LSP mock server for pico-agent unit tests."""

import json
import os
import sys
import time
from urllib.parse import unquote, urlparse

MODE = "normal"
for arg in sys.argv[1:]:
    if arg.startswith("--mode="):
        MODE = arg.split("=", 1)[1]

if MODE == "crash":
    sys.stderr.write("mock_lsp_server: simulated crash\n")
    sys.stderr.flush()
    sys.exit(1)

DOCS = {}
OOO_QUEUE = []
DID_INTERLEAVE = False


def read_msg():
    headers = {}
    while True:
        line = sys.stdin.buffer.readline()
        if not line:
            return None
        if line in (b"\r\n", b"\n"):
            break
        text = line.decode("ascii", errors="replace").strip()
        if ":" in text:
            k, v = text.split(":", 1)
            headers[k.strip().lower()] = v.strip()
    cl = int(headers.get("content-length", "0"))
    if cl <= 0:
        return None
    body = b""
    while len(body) < cl:
        chunk = sys.stdin.buffer.read(cl - len(body))
        if not chunk:
            return None
        body += chunk
    return json.loads(body.decode("utf-8"))


def send_msg(obj):
    raw = json.dumps(obj).encode("utf-8")
    hdr = f"Content-Length: {len(raw)}\r\n\r\n".encode("ascii")
    sys.stdout.buffer.write(hdr + raw)
    sys.stdout.buffer.flush()


def publish_diags(uri, text):
    diags = []
    for idx, line in enumerate(text.splitlines()):
        if "LSP_ERR:" in line:
            col = line.index("LSP_ERR:")
            diags.append({
                "range": {
                    "start": {"line": idx, "character": col},
                    "end": {"line": idx, "character": len(line)},
                },
                "severity": 1,
                "code": "MOCK001",
                "message": line[col:].strip(),
            })
    send_msg({
        "jsonrpc": "2.0",
        "method": "textDocument/publishDiagnostics",
        "params": {"uri": uri, "diagnostics": diags},
    })


def uri_to_path(uri):
    parsed = urlparse(uri)
    return unquote(parsed.path)


def make_sym_range(line):
    return {
        "start": {"line": line, "character": 0},
        "end": {"line": line, "character": 10},
    }


def handle_request(msg):
    global DID_INTERLEAVE
    mid = msg.get("id")
    method = msg.get("method", "")
    params = msg.get("params") or {}

    if method == "initialize":
        send_msg({
            "jsonrpc": "2.0",
            "id": mid,
            "result": {
                "serverInfo": {"name": "mock-lsp", "version": "1.0"},
                "capabilities": {
                    "textDocumentSync": 1,
                    "definitionProvider": True,
                    "declarationProvider": True,
                    "implementationProvider": True,
                    "referencesProvider": True,
                    "hoverProvider": True,
                    "documentSymbolProvider": True,
                    "workspaceSymbolProvider": True,
                    "callHierarchyProvider": True,
                },
            },
        })
        return

    if method == "shutdown":
        send_msg({"jsonrpc": "2.0", "id": mid, "result": None})
        return

    if MODE == "slow":
        time.sleep(2.5)

    if MODE == "rpc_error":
        send_msg({
            "jsonrpc": "2.0",
            "id": mid,
            "error": {"code": -32603, "message": "mock rpc error"},
        })
        return

    if method in ("textDocument/definition", "textDocument/declaration", "textDocument/implementation"):
        if not DID_INTERLEAVE and MODE == "normal":
            DID_INTERLEAVE = True
            send_msg({
                "jsonrpc": "2.0",
                "method": "$/progress",
                "params": {"token": "idx", "value": {"kind": "begin", "title": "indexing"}},
            })
            send_msg({
                "jsonrpc": "2.0",
                "id": 9001,
                "method": "workspace/configuration",
                "params": {"items": [{"section": "mock"}]},
            })
            # Wait for client's response to workspace/configuration before answering
            reply = read_msg()
            if reply is None:
                return
            send_msg({
                "jsonrpc": "2.0",
                "method": "$/progress",
                "params": {"token": "idx", "value": {"kind": "end"}},
            })
        td = params.get("textDocument") or {}
        uri = td.get("uri", "")
        pos = params.get("position") or {}
        if MODE == "ooo":
            OOO_QUEUE.append((mid, uri, pos))
            if len(OOO_QUEUE) >= 2:
                # Reply in reverse order to prove async id multiplexing!
                for r_id, r_uri, r_pos in reversed(OOO_QUEUE):
                    ln = int(r_pos.get("line", 0))
                    ch = int(r_pos.get("character", 0))
                    send_msg({
                        "jsonrpc": "2.0",
                        "id": r_id,
                        "result": [{
                            "uri": r_uri,
                            "range": {
                                "start": {"line": ln, "character": ch},
                                "end": {"line": ln, "character": ch + 1},
                            },
                        }],
                    })
                OOO_QUEUE.clear()
            return
        ln = int(pos.get("line", 0))
        ch = int(pos.get("character", 0))
        send_msg({
            "jsonrpc": "2.0",
            "id": mid,
            "result": [{
                "uri": uri,
                "range": {
                    "start": {"line": ln, "character": ch},
                    "end": {"line": ln, "character": ch + 5},
                },
            }],
        })
        return

    if method == "textDocument/hover":
        if MODE == "env_check":
            val = (
                f"path={int(bool(os.environ.get('PATH')))} "
                f"secret={int('PICO_TEST_SECRET_KEY' in os.environ)} "
                f"ld={int('LD_PRELOAD' in os.environ)}"
            )
            send_msg({
                "jsonrpc": "2.0",
                "id": mid,
                "result": {"contents": {"kind": "markdown", "value": val}},
            })
            return
        td = params.get("textDocument") or {}
        pos = params.get("position") or {}
        ch = int(pos.get("character", 0))
        ln = int(pos.get("line", 0))
        send_msg({
            "jsonrpc": "2.0",
            "id": mid,
            "result": {
                "contents": {
                    "kind": "markdown",
                    "value": f"```c\nint mock_fn(int x); // pid={os.getpid()} line={ln + 1} col={ch + 1}\n```",
                }
            },
        })
        return

    if method == "textDocument/references":
        td = params.get("textDocument") or {}
        uri = td.get("uri", "")
        # Emit 65 unique refs (+ 1 duplicate) to test dedup, pagination, and spill_path
        refs = []
        for i in range(65):
            refs.append({
                "uri": uri,
                "range": {
                    "start": {"line": i % 5 + 1, "character": i},
                    "end": {"line": i % 5 + 1, "character": i + 3},
                },
            })
        refs.append(refs[0])
        send_msg({"jsonrpc": "2.0", "id": mid, "result": refs})
        return

    if method == "textDocument/documentSymbol":
        send_msg({
            "jsonrpc": "2.0",
            "id": mid,
            "result": [
                {
                    "name": "MockStruct",
                    "kind": 23,
                    "range": make_sym_range(0),
                    "selectionRange": make_sym_range(0),
                    "children": [
                        {
                            "name": "mock_field",
                            "kind": 8,
                            "range": make_sym_range(1),
                            "selectionRange": make_sym_range(1),
                        }
                    ],
                },
                {
                    "name": "lsp_magic_symbol",
                    "kind": 12,
                    "range": {"start": {"line": 3, "character": 0}, "end": {"line": 6, "character": 1}},
                    "selectionRange": make_sym_range(3),
                },
            ],
        })
        return

    if method == "workspace/symbol":
        q = params.get("query", "")
        sample_uri = next(iter(DOCS.keys()), "file:///tmp/sample.c")
        send_msg({
            "jsonrpc": "2.0",
            "id": mid,
            "result": [
                {
                    "name": f"ws_{q or 'sym'}",
                    "kind": 12,
                    "containerName": "mock_mod",
                    "location": {"uri": sample_uri, "range": make_sym_range(2)},
                }
            ],
        })
        return

    if method == "textDocument/prepareCallHierarchy":
        td = params.get("textDocument") or {}
        uri = td.get("uri", "")
        pos = params.get("position") or {}
        ln = int(pos.get("line", 0))
        send_msg({
            "jsonrpc": "2.0",
            "id": mid,
            "result": [{
                "name": "target_fn",
                "kind": 12,
                "uri": uri,
                "range": make_sym_range(ln),
                "selectionRange": make_sym_range(ln),
            }],
        })
        return

    if method == "callHierarchy/incomingCalls":
        item = params.get("item") or {}
        uri = item.get("uri", "")
        send_msg({
            "jsonrpc": "2.0",
            "id": mid,
            "result": [{
                "from": {
                    "name": "caller_fn",
                    "kind": 12,
                    "uri": uri,
                    "range": make_sym_range(0),
                    "selectionRange": make_sym_range(0),
                },
                "fromRanges": [make_sym_range(1)],
            }],
        })
        return

    if method == "callHierarchy/outgoingCalls":
        item = params.get("item") or {}
        uri = item.get("uri", "")
        send_msg({
            "jsonrpc": "2.0",
            "id": mid,
            "result": [{
                "to": {
                    "name": "callee_fn",
                    "kind": 12,
                    "uri": uri,
                    "range": make_sym_range(5),
                    "selectionRange": make_sym_range(5),
                },
                "fromRanges": [make_sym_range(3)],
            }],
        })
        return

    send_msg({"jsonrpc": "2.0", "id": mid, "result": None})


def main():
    while True:
        msg = read_msg()
        if msg is None:
            break
        method = msg.get("method")
        if not method:
            continue
        if "id" not in msg:
            params = msg.get("params") or {}
            if method == "exit":
                break
            if method == "textDocument/didOpen":
                td = params.get("textDocument") or {}
                uri = td.get("uri", "")
                text = td.get("text", "")
                DOCS[uri] = text
                publish_diags(uri, text)
            elif method == "textDocument/didChange":
                td = params.get("textDocument") or {}
                uri = td.get("uri", "")
                chs = params.get("contentChanges") or []
                if chs:
                    DOCS[uri] = chs[-1].get("text", "")
                publish_diags(uri, DOCS.get(uri, ""))
            elif method == "textDocument/didSave":
                td = params.get("textDocument") or {}
                uri = td.get("uri", "")
                if uri in DOCS:
                    publish_diags(uri, DOCS[uri])
            continue
        handle_request(msg)


if __name__ == "__main__":
    main()
