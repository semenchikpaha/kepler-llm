#!/usr/bin/env python3
"""Tiny stdio MCP server exposing engram tools for tests/test_mcp.c.

Usage: fake_engram_server.py LOG_PATH [--search-only]

Every tools/call appends one JSON line with the tool name and arguments to
LOG_PATH. engram_context answers with a deterministic fact card; a query
containing "nothing" returns an explicit empty answer so the client's
empty-result filtering can be checked. --search-only exposes engram_search
without engram_context to exercise the fallback.
"""
import json
import sys

log_path = sys.argv[1] if len(sys.argv) > 1 else ""
search_only = "--search-only" in sys.argv[2:]

CONTEXT = {
    "name": "engram_context",
    "description": "Context card from durable memory.",
    "inputSchema": {
        "type": "object",
        "properties": {
            "project": {"type": "string"},
            "query": {"type": "string"},
            "limit": {"type": "integer"},
        },
    },
}
SEARCH = {
    "name": "engram_search",
    "description": "Search durable memory facts.",
    "inputSchema": {
        "type": "object",
        "properties": {
            "project": {"type": "string"},
            "query": {"type": "string"},
            "limit": {"type": "integer"},
        },
    },
}


def log_call(name, args):
    if not log_path:
        return
    with open(log_path, "a", encoding="utf-8") as f:
        f.write(json.dumps({"name": name, "arguments": args},
                           ensure_ascii=False) + "\n")


def reply(obj):
    sys.stdout.write(json.dumps(obj, ensure_ascii=False) + "\n")
    sys.stdout.flush()


def result(rid, res):
    reply({"jsonrpc": "2.0", "id": rid, "result": res})


def dispatch(method, params):
    if method == "initialize":
        return {
            "protocolVersion": "2025-03-26",
            "capabilities": {"tools": {}},
            "serverInfo": {"name": "engram-fake", "version": "1"},
        }
    if method == "tools/list":
        return {"tools": [SEARCH] if search_only else [CONTEXT, SEARCH]}
    if method == "tools/call":
        name = params.get("name")
        args = params.get("arguments") or {}
        log_call(name, args)
        query = str(args.get("query", ""))
        project = str(args.get("project", ""))
        if name == "engram_context":
            if "nothing" in query.lower():
                text = "(no facts found)"
            else:
                text = ("ENGRAM FACTS project=%s query=%s: "
                        "user prefers dark mode" % (project, query))
            return {"content": [{"type": "text", "text": text}]}
        if name == "engram_search":
            return {"content": [{"type": "text",
                                 "text": "SEARCH FALLBACK project=%s query=%s"
                                         % (project, query)}]}
    raise ValueError("unsupported method")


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
            continue
        rid = msg["id"]
        try:
            result(rid, dispatch(msg.get("method"), msg.get("params") or {}))
        except Exception as e:  # noqa: BLE001
            reply({"jsonrpc": "2.0", "id": rid,
                   "error": {"code": -32601, "message": str(e)}})


if __name__ == "__main__":
    main()
