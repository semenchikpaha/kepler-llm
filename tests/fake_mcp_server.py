#!/usr/bin/env python3
"""A tiny MCP server used by tests/test_mcp.c.

It implements just enough of the protocol: initialize, tools/list (in two
pages, to exercise the cursor) and tools/call for a few synthetic tools.
Without arguments it speaks newline-delimited JSON-RPC on stdin/stdout; with
`--http --port-file PATH` it serves the Streamable HTTP transport (POST + SSE)
on a random loopback port and writes the chosen port to PATH. `--delete-log
PATH` appends every DELETE session id, so a test can see the teardown.
"""
import json
import sys
import threading
import time
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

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


class RpcError(Exception):
    def __init__(self, code, message):
        super().__init__(message)
        self.code = code
        self.message = message


class Crash(Exception):
    pass


def dispatch(method, params):
    if method == "initialize":
        return {
            "protocolVersion": "2025-03-26",
            "capabilities": {"tools": {}},
            "serverInfo": {"name": "fake", "version": "1"},
        }
    if method == "tools/list":
        if params.get("cursor") == "page2":
            return {"tools": TOOLS_PAGE2}
        return {"tools": TOOLS_PAGE1, "nextCursor": "page2"}
    if method == "tools/call":
        name = params.get("name")
        args = params.get("arguments") or {}
        if name == "echo":
            return {"content": [{"type": "text", "text": json.dumps(args, ensure_ascii=False)}]}
        if name == "fail":
            return {
                "isError": True,
                "content": [{"type": "text", "text": "boom: intentional failure"}],
            }
        if name == "slow":
            time.sleep(2)
            return {"content": [{"type": "text", "text": "late"}]}
        if name == "crash":
            raise Crash()
        if name == "big":
            return {"content": [{"type": "text", "text": "x" * 20000}]}
        if name == "do-thing":
            return {"content": [{"type": "text", "text": "did it"}]}
        raise RpcError(-32601, "no such tool")
    raise RpcError(-32601, "no such method")


def reply(obj):
    sys.stdout.write(json.dumps(obj, ensure_ascii=False) + "\n")
    sys.stdout.flush()


def result(req_id, res):
    reply({"jsonrpc": "2.0", "id": req_id, "result": res})


def stdio_main():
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
        rid = msg["id"]
        try:
            result(rid, dispatch(msg.get("method"), msg.get("params") or {}))
        except Crash:
            import os
            os._exit(3)
        except RpcError as e:
            reply({"jsonrpc": "2.0", "id": rid,
                   "error": {"code": e.code, "message": e.message}})


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    sessions = set()
    lock = threading.Lock()
    delete_log = None

    def log_message(self, fmt, *args):
        pass

    def _raw(self):
        n = int(self.headers.get("Content-Length") or 0)
        return self.rfile.read(n) if n else b""

    def _simple(self, status, body=b"", ctype="application/json"):
        self.send_response(status)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if body:
            try:
                self.wfile.write(body)
            except (BrokenPipeError, ConnectionResetError):
                pass
        self.close_connection = True

    def _sse(self, payload, session=None):
        data = ("event: message\ndata: " + payload + "\n\n").encode()
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-cache")
        self.send_header("Transfer-Encoding", "chunked")
        if session:
            self.send_header("Mcp-Session-Id", session)
        self.end_headers()
        # Split in two chunks so the client has to decode the framing.
        mid = len(data) // 2
        try:
            for part in (data[:mid], data[mid:]):
                if not part:
                    continue
                self.wfile.write(("%x\r\n" % len(part)).encode() + part + b"\r\n")
            self.wfile.write(b"0\r\n\r\n")
            self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError):
            pass   # the client gave up (a timeout test)
        self.close_connection = True

    def _json(self, payload, session=None):
        data = payload.encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        if session:
            self.send_header("Mcp-Session-Id", session)
        self.end_headers()
        try:
            self.wfile.write(data)
        except (BrokenPipeError, ConnectionResetError):
            pass
        self.close_connection = True

    def do_POST(self):
        path = self.path.split("?", 1)[0]
        json_mode = path == "/json"
        if path not in ("/mcp", "/json"):
            self._simple(404, b'{"error":"not found"}')
            return
        try:
            msg = json.loads(self._raw())
        except (json.JSONDecodeError, UnicodeDecodeError):
            self._simple(400, b'{"error":"bad json"}')
            return

        def send(payload, session=None):
            if json_mode:
                self._json(payload, session)
            else:
                self._sse(payload, session)

        method = msg.get("method")
        if "id" not in msg:
            # notifications/initialized is accepted before any other check.
            if method == "notifications/initialized":
                self._simple(202)
                return
            self._simple(202)
            return

        rid = msg["id"]
        session = None
        if method == "initialize":
            session = "fake-" + uuid.uuid4().hex[:12]
            with self.lock:
                self.sessions.add(session)
        else:
            sid = self.headers.get("Mcp-Session-Id")
            if not sid or sid not in self.sessions:
                self._simple(400, b'{"error":"missing or unknown session"}')
                return
            if not self.headers.get("MCP-Protocol-Version"):
                self._simple(400, b'{"error":"missing protocol version"}')
                return

        try:
            res = dispatch(method, msg.get("params") or {})
        except Crash:
            # Drop the connection without a reply, as a crashed child would.
            self.close_connection = True
            return
        except RpcError as e:
            payload = json.dumps({"jsonrpc": "2.0", "id": rid,
                                  "error": {"code": e.code, "message": e.message}})
            send(payload, session)
            return
        payload = json.dumps({"jsonrpc": "2.0", "id": rid, "result": res},
                             ensure_ascii=False)
        send(payload, session)

    def do_DELETE(self):
        sid = self.headers.get("Mcp-Session-Id") or "NO-SESSION"
        if self.delete_log:
            try:
                with open(self.delete_log, "a") as f:
                    f.write(sid + "\n")
            except OSError:
                pass
        if sid != "NO-SESSION" and sid not in self.sessions:
            self._simple(404, b'{"error":"unknown session"}')
            return
        self._simple(204)

    def do_GET(self):
        self._simple(405, b'{"error":"use POST"}')


def http_main(port, port_file, delete_log=None):
    Handler.delete_log = delete_log
    srv = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    srv.daemon_threads = True
    if port_file:
        with open(port_file, "w") as f:
            f.write(str(srv.server_port))
    srv.serve_forever()


def main():
    if "--http" in sys.argv:
        port = 0
        port_file = None
        delete_log = None
        if "--port" in sys.argv:
            port = int(sys.argv[sys.argv.index("--port") + 1])
        if "--port-file" in sys.argv:
            port_file = sys.argv[sys.argv.index("--port-file") + 1]
        if "--delete-log" in sys.argv:
            delete_log = sys.argv[sys.argv.index("--delete-log") + 1]
        http_main(port, port_file, delete_log)
    else:
        stdio_main()


if __name__ == "__main__":
    main()
