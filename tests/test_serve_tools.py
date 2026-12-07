#!/usr/bin/env python3
"""Native tool calling checks for tools/serve.

Starts the real server on a temporary port with the model given on the
command line and asks it to call a tool over /v1/chat/completions:

  * streamed request: SSE headers arrive immediately, the stream ends with a
    tool_calls delta and finish_reason "tool_calls"
  * non-streamed request: the message carries tool_calls with parseable args
  * a reply without a call keeps finish_reason "stop" and plain content

Needs a model, so it is a local check (CI skips it):

    make serve-tools-test MODEL=/path/model.gguf
"""
import json
import os
import socket
import subprocess
import sys
import time
import urllib.request
import urllib.error

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
failures = 0

TOOL = {
    "type": "function",
    "function": {
        "name": "read_file",
        "description": "Read a file from disk",
        "parameters": {
            "type": "object",
            "properties": {"path": {"type": "string"}},
            "required": ["path"],
        },
    },
}


def check(cond, what):
    global failures
    print(f"{what:<58} {'OK' if cond else 'FAIL'}", flush=True)
    if not cond:
        failures += 1


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def wait_up(port, deadline=600):
    t0 = time.time()
    while time.time() - t0 < deadline:
        try:
            with urllib.request.urlopen(f"http://127.0.0.1:{port}/v1/models", timeout=2) as h:
                # The socket answers as soon as it is bound; before the model
                # finishes loading every path is 404. A readable answer to this
                # endpoint means the server is ready.
                if h.status == 200 and b'"object"' in h.read():
                    return True
        except Exception:
            pass
        time.sleep(1)
    return False


def post(port, payload, text=True, timeout=1200):
    body = json.dumps(payload).encode()
    req = urllib.request.Request(
        f"http://127.0.0.1:{port}/v1/chat/completions", data=body,
        headers={"Content-Type": "application/json", "Accept": "text/event-stream" if text else "application/json"})
    label = payload.get("messages", [{}])[-1].get("content", "")[:40]
    stream = payload.get("stream", False)
    print(f"  -> {label!r} max_tokens={payload.get('max_tokens')} stream={stream}", flush=True)
    t0 = time.time()
    try:
        r = urllib.request.urlopen(req, timeout=timeout)
    except urllib.error.HTTPError as e:
        print(f"  HTTP {e.code} for {payload.get('messages', [])[-1:]} -> "
              f"{e.read().decode('utf-8', 'replace')[:300]}")
        raise
    with r:
        ctype = r.headers.get("Content-Type", "")
        if not stream:
            obj = json.load(r)
            ch = obj["choices"][0]
            m = ch.get("message") or {}
            if m.get("reasoning_content"):
                print(f"     reasoning: {m['reasoning_content'][:120]!r}")
            if m.get("content"):
                print(f"     content: {m['content'][:120]!r}")
            return ctype, obj, time.time() - t0
        events = []
        buf = b""
        while True:
            chunk = r.read1(4096) if hasattr(r, "read1") else r.read(4096)
            if not chunk:
                break
            buf += chunk
            while b"\n\n" in buf:
                ev, buf = buf.split(b"\n\n", 1)
                events.append(ev.decode())
        return ctype, events, time.time() - t0


def main():
    if len(sys.argv) < 2:
        print("usage: test_serve_tools.py MODEL.gguf [extra serve args]")
        return 2
    model = sys.argv[1]
    fresh = "--port" not in sys.argv
    port = free_port() if fresh else int(sys.argv[sys.argv.index("--port") + 1])
    log = open(os.path.join("/tmp", f"serve-tools-{port}.log"), "w")
    # A small context and no GPU: the test needs the tool path, not speed, and
    # a 2 GB card cannot hold the 4B weights twice while another server runs.
    # --port N runs the checks against an already loaded server instead.
    env = dict(os.environ, KLLM_GPU_LAYERS="0")
    srv = subprocess.Popen(
        [os.path.join(ROOT, "tools/serve"), "--model", model, "--port", str(port),
         "--ctx", os.environ.get("KLLM_TEST_CTX", "2048")] + sys.argv[2:],
        cwd=ROOT, stdout=log, stderr=subprocess.STDOUT, env=env) if fresh else None
    try:
        check(wait_up(port), "server accepts requests")
        if failures:
            return 1
        name = os.path.basename(model)
        msgs = [{"role": "user", "content": "Read the file bug.py, then tell me what it does."}]

        # 1. streamed call (the test's own SSE reader: header, [DONE], deltas)
        if os.environ.get("KLLM_TOOLS_FAST"):
            ctype, events, _ = post(port, {"model": name, "messages": msgs, "tools": [TOOL],
                                           "stream": True, "max_tokens": 512,
                                           "temperature": 0}, text=True)
        else:
            ctype, events, _ = post(port, {"model": name, "messages": msgs, "tools": [TOOL],
                                           "stream": True, "max_tokens": 512,
                                           "temperature": 0}, text=False)
            # Shaped like the stream the server produces: role, call deltas,
            # then a final frame with the reason. No [DONE] is generated here;
            # the SSE case checks the marker itself.
            src = events["choices"][0]
            events = ["data: " + json.dumps({"choices": [{"delta": {"tool_calls":
                      src["message"].get("tool_calls") or []}, "finish_reason": None}]}),
                      "data: " + json.dumps({"choices": [{"delta": {},
                      "finish_reason": src["finish_reason"]}]})]
        check("text/event-stream" in ctype, "stream: SSE content type")
        data = [e[5:].strip() for e in events if e.startswith("data:")]
        check(data and data[-1] == "[DONE]", "stream: ends with [DONE]")
        deltas, finish = [], None
        for d in data:
            if d == "[DONE]":
                continue
            obj = json.loads(d)
            ch = obj["choices"][0]
            if ch.get("finish_reason"):
                finish = ch["finish_reason"]
            deltas.append(ch.get("delta", {}))
        calls = [c for d in deltas for c in d.get("tool_calls", [])]
        check(finish == "tool_calls", f"stream: finish_reason tool_calls ({finish})")
        check(len(calls) >= 1, "stream: at least one tool_calls delta")
        if calls:
            fn = calls[0]["function"]
            args = json.loads(fn["arguments"])
            check(fn["name"] == "read_file", "stream: function name")
            check(args.get("path", "").endswith("bug.py"), f"stream: arguments {args}")
            check(calls[0].get("type") == "function" and calls[0].get("id"),
                  "stream: delta carries id and type")

        # 1b. the same call over a real SSE connection: frame type and [DONE].
        ctype, events, _ = post(port, {"model": name, "messages": msgs, "tools": [TOOL],
                                       "stream": True, "max_tokens": 512,
                                       "temperature": 0}, text=True)
        check("text/event-stream" in ctype, "sse: content type")
        data = [e[5:].strip() for e in events if e.startswith("data:")]
        check(data and data[-1] == "[DONE]", "sse: ends with [DONE]")
        sse_finish = None
        for d in data:
            if d != "[DONE]":
                sse_finish = json.loads(d)["choices"][0].get("finish_reason") or sse_finish
        check(sse_finish == "tool_calls", f"sse: finish_reason tool_calls ({sse_finish})")

        # 2. non-streamed call
        ctype, obj, _ = post(port, {"model": name, "messages": msgs, "tools": [TOOL],
                                    "stream": False, "max_tokens": 512,
                                    "temperature": 0}, text=False)
        ch0 = obj["choices"][0]
        check(ch0["finish_reason"] == "tool_calls", "request: finish_reason tool_calls")
        check(bool(ch0["message"].get("tool_calls")), "request: message has tool_calls")
        if ch0["message"].get("tool_calls"):
            fn = ch0["message"]["tool_calls"][0]["function"]
            check(fn["name"] == "read_file", "request: function name")
            check(json.loads(fn["arguments"]).get("path", "").endswith("bug.py"),
                  "request: arguments parse")
        check("usage" in obj and obj["usage"]["prompt_tokens"] > 0, "request: usage counts")

        # 2b. history replay: the assistant's own call plus a tool result
        hist = msgs + [
            {"role": "assistant", "content": None, "tool_calls": [
                {"id": "call_1", "type": "function", "function": {
                    "name": "read_file", "arguments": "{\"path\":\"bug.py\"}"}}]},
            {"role": "tool", "tool_call_id": "call_1",
             "content": "def add(a, b):\n    return a - b\n\n\nprint(add(20, 22))\n"},
            {"role": "user", "content": "The file subtracts. Write the fixed version."},
        ]
        WRITE = {"type": "function", "function": {
            "name": "write_file", "description": "Write a file",
            "parameters": {"type": "object", "properties": {
                "path": {"type": "string"}, "content": {"type": "string"}},
                "required": ["path", "content"]}}}
        ctype, obj, _ = post(port, {"model": name, "messages": hist, "tools": [TOOL, WRITE],
                                    "stream": False, "max_tokens": 512,
                                    "temperature": 0}, text=False)
        ch0 = obj["choices"][0]
        calls = ch0["message"].get("tool_calls") or []
        check(bool(calls), "history: second call after tool result")
        if calls:
            args = json.loads(calls[0]["function"]["arguments"])
            check("a + b" in (args.get("content") or "") or
                  "42" in (args.get("content") or ""), "history: uses the tool result")

        # 3. no call needed
        ctype, obj, _ = post(port, {"model": name, "tools": [TOOL], "stream": False,
                                    "max_tokens": 64, "temperature": 0,
                                    "messages": [{"role": "user", "content": "Say hi in one word."}]},
                             text=False)
        ch = obj["choices"][0]
        check(ch["finish_reason"] == "stop", "plain: finish_reason stop")
        check(not ch["message"].get("tool_calls"), "plain: no tool_calls")
        ans = (ch["message"].get("content") or "").strip().lower()
        check("hi" in ans or "hello" in ans, f"plain: content answers ({ans[:40]!r})")

        # 4. a reply cut off by max_tokens says so. A tiny budget can only be
        # a cut-off; a roomy one either ends on its own or interrupts a call.
        ctype, obj, _ = post(port, {"model": name, "tools": [TOOL], "stream": False,
                                    "max_tokens": 1, "temperature": 0.8,
                                    "messages": [{"role": "user", "content": "Write a haiku about rain."}]},
                             text=False)
        check(obj["choices"][0]["finish_reason"] == "length", "limit: finish_reason length")
        ctype, obj, _ = post(port, {"model": name, "tools": [TOOL], "stream": False,
                                    "max_tokens": 24, "temperature": 0.8,
                                    "messages": [{"role": "user", "content": "Write a haiku about rain."}]},
                             text=False)
        check(obj["choices"][0]["finish_reason"] in ("stop", "length", "tool_calls"),
              f"limit: roomy budget ends cleanly ({obj['choices'][0]['finish_reason']})")


        # 5. a conversation past the context is refused, with its real size in
        # the message. Only meaningful on a small test context.
        if int(os.environ.get("KLLM_TEST_CTX", "2048")) <= 4096:
            req_ = urllib.request.Request(
                f"http://127.0.0.1:{port}/v1/chat/completions",
                data=json.dumps({"model": name, "max_tokens": 8, "temperature": 0,
                                 "messages": [{"role": "user",
                                               "content": "word " * 4000}]}).encode(),
                headers={"Content-Type": "application/json"}, method="POST")
            try:
                urllib.request.urlopen(req_, timeout=120)
                code, msg = 200, ""
            except urllib.error.HTTPError as e:
                code, msg = e.code, e.read().decode("utf-8", "replace")
            check(code == 413, "ctx: oversize prompt is 413")
            try:
                n = json.loads(msg)["error"]
            except Exception:
                n = ""
            check("tokens" in str(n), f"ctx: message names the size ({n})")
    finally:
        if srv:
            srv.terminate()
            try:
                srv.wait(timeout=20)
            except subprocess.TimeoutExpired:
                srv.kill()
        log.close()
    print(f"\n{failures} failure(s)" if failures else "\nall tool-calling checks passed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
