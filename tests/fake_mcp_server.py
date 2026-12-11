#!/usr/bin/env python3
"""A tiny MCP server over stdio, used by tests/test_mcp.c.

It implements just enough of the protocol: initialize, tools/list (in two
pages, to exercise the cursor) and tools/call for a few synthetic tools.
"""
import json
import os
import sys
import time

TOOLS_PAGE2 = [
    {
        "name": "fail",
        "description": "Always fails with isError.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "slow",
        "description": "Sleeps before answering.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "crash",
        "description": "Exits the server.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "big",
        "description": "Returns a large text block.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "do-thing",
        "description": "A name that needs sanitising: \"quoted\".",
        "inputSchema": {"type": "object", "properties": {}},
    },
]

TOOLS_PAGE1 = [
    {
        "name": "echo",
        "description": "Echo the arguments.",
        "inputSchema": {
            "type": "object",
            "properties": {"text": {"type": "string"}},
            "required": ["text"],
        },
    },
]


def reply(obj):
    sys.stdout.write(json.dumps(obj, ensure_ascii=False) + "\n")
    sys.stdout.flush()


def result(req_id, res):
    reply({"jsonrpc": "2.0", "id": req_id, "result": res})


def main():
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            msg = json.loads(line)
        except json.JSONDecodeError:
            continue
        if "id" not in msg:
            continue  # notification
        method = msg.get("method")
        rid = msg["id"]
        params = msg.get("params") or {}
        if method == "initialize":
            result(rid, {
                "protocolVersion": "2024-11-05",
                "capabilities": {"tools": {}},
                "serverInfo": {"name": "fake", "version": "1"},
            })
        elif method == "tools/list":
            if params.get("cursor") == "page2":
                result(rid, {"tools": TOOLS_PAGE2})
            else:
                result(rid, {"tools": TOOLS_PAGE1, "nextCursor": "page2"})
        elif method == "tools/call":
            name = params.get("name")
            args = params.get("arguments") or {}
            if name == "echo":
                result(rid, {
                    "content": [{"type": "text", "text": json.dumps(args, ensure_ascii=False)}],
                })
            elif name == "fail":
                result(rid, {
                    "isError": True,
                    "content": [{"type": "text", "text": "boom: intentional failure"}],
                })
            elif name == "slow":
                time.sleep(2)
                result(rid, {"content": [{"type": "text", "text": "late"}]})
            elif name == "crash":
                os._exit(3)
            elif name == "big":
                result(rid, {"content": [{"type": "text", "text": "x" * 20000}]})
            elif name == "do-thing":
                result(rid, {"content": [{"type": "text", "text": "did it"}]})
            else:
                reply({"jsonrpc": "2.0", "id": rid,
                       "error": {"code": -32601, "message": "no such tool"}})
        else:
            reply({"jsonrpc": "2.0", "id": rid,
                   "error": {"code": -32601, "message": "no such method"}})


if __name__ == "__main__":
    main()
