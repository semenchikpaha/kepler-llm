#!/usr/bin/env python3
"""Multi-turn prefix reuse for tools/serve.

The renderer ends a prompt with a generation suffix (assistant header + empty
thinking block); the next turn replaces that suffix with the reply. A snapshot
taken at the very end would never match, so serve cuts the stable prefix first.
This test drives two turns in one process, repeats the second prompt, then
restarts the server and sends a third turn. `cached_tokens` must stay close to
the previous prompt size instead of dropping to zero, and no request may 500.

Needs a model, so it is a local check:

    python3 tests/test_serve_snapshot.py /path/model.gguf
"""
import json
import os
import socket
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
failures = 0


def check(cond, what):
    global failures
    print(f"{what:<58} {'OK' if cond else 'FAIL'}")
    if not cond:
        failures += 1


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def exchange(port, raw, timeout=60.0):
    s = socket.create_connection(("127.0.0.1", port), timeout=timeout)
    try:
        s.sendall(raw)
        try:
            s.shutdown(socket.SHUT_WR)
        except OSError:
            pass
        chunks = []
        while True:
            try:
                b = s.recv(65536)
            except socket.timeout:
                break
            if not b:
                break
            chunks.append(b)
    finally:
        s.close()
    data = b"".join(chunks)
    head, _, body = data.partition(b"\r\n\r\n")
    first = head.split(b"\r\n", 1)[0]
    try:
        status = int(first.split()[1])
    except (IndexError, ValueError):
        status = 0
    return status, body


def chat(port, messages):
    req = json.dumps({
        "model": "test",
        "messages": messages,
        "stream": False,
        "options": {"num_predict": 1, "temperature": 0},
    }).encode()
    raw = (b"POST /api/chat HTTP/1.1\r\nHost: localhost\r\n"
           b"Content-Length: " + str(len(req)).encode() + b"\r\n\r\n" + req)
    status, body = exchange(port, raw)
    if status != 200:
        return status, None
    try:
        return status, json.loads(body.decode())
    except (ValueError, UnicodeDecodeError):
        return status, None


def wait_ready(port, proc, timeout=120.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if proc.poll() is not None:
            return False
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=1.0):
                return True
        except OSError:
            time.sleep(0.2)
    return False


def start(model, port, env_extra):
    env = dict(os.environ, **env_extra)
    env.setdefault("KLLM_PREFIX_DIR", "off")
    return subprocess.Popen(
        [os.path.join(ROOT, "tools", "serve"), "-m", model,
         "--port", str(port), "--ctx", "1024"],
        cwd=ROOT, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def stop(proc):
    proc.terminate()
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()


def main():
    model = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("KLLM_MODEL")
    if not model or not os.path.exists(model):
        print("serve-snapshot-test: no KLLM_MODEL, skipped")
        return 0

    system = "You are a terse assistant. " * 40
    msgs1 = [{"role": "system", "content": system},
             {"role": "user", "content": "Say OK."}]
    with tempfile.TemporaryDirectory(prefix="kepler-snap-serve-") as td:
        snap = os.path.join(td, "prefix.bin")
        env_extra = {"KLLM_SNAP_FILE": snap, "KLLM_SNAP_SAVE": "1"}
        port = free_port()
        proc = start(model, port, env_extra)
        try:
            if not wait_ready(port, proc):
                print("serve-snapshot-test: server did not start")
                return 1

            st, r1 = chat(port, msgs1)
            check(st == 200 and r1 is not None, "turn 1 is 200")
            if not r1:
                return 1
            n1 = r1.get("prompt_eval_count", 0)
            c1 = r1.get("cached_tokens", -1)
            reply1 = (r1.get("message") or {}).get("content", "")
            check(c1 == 0, f"turn 1 cold (cached={c1})")
            check(n1 > 100, f"turn 1 prompt is long enough ({n1})")

            msgs2 = msgs1 + [{"role": "assistant", "content": reply1},
                             {"role": "user", "content": "Now say DONE."}]
            st, r2 = chat(port, msgs2)
            check(st == 200 and r2 is not None, "turn 2 is 200")
            if not r2:
                return 1
            n2, c2 = r2.get("prompt_eval_count", 0), r2.get("cached_tokens", -1)
            reply2 = (r2.get("message") or {}).get("content", "")
            check(c2 >= n1 - 8,
                  f"turn 2 reuses turn 1 prefix (cached={c2}/{n2}, prev={n1})")
            check(n2 > n1, f"turn 2 prompt grew ({n2} > {n1})")

            # The same prompt again must not rewind or duplicate the suffix.
            st, r2b = chat(port, msgs2)
            ok = st == 200 and r2b is not None and r2b.get("cached_tokens", -1) >= n1 - 8
            check(ok, "repeat of turn 2 reuses the same prefix")
        finally:
            stop(proc)

        # A new process must restore the stable prefix from disk.
        port = free_port()
        proc = start(model, port, env_extra)
        try:
            if not wait_ready(port, proc):
                print("serve-snapshot-test: restarted server did not start")
                return 1
            msgs3 = msgs2 + [{"role": "assistant", "content": reply2},
                             {"role": "user", "content": "And now FINISHED."}]
            st, r3 = chat(port, msgs3)
            check(st == 200 and r3 is not None, "turn 3 after restart is 200")
            if r3:
                n3, c3 = r3.get("prompt_eval_count", 0), r3.get("cached_tokens", -1)
                check(c3 >= n2 - 8,
                      f"restart restores the prefix (cached={c3}/{n3}, prev={n2})")
        finally:
            stop(proc)

    print(f"{failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
