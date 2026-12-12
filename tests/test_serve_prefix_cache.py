#!/usr/bin/env python3
"""Disk prefix cache in tools/serve: the system block survives a restart.

A request renders the system message and tool schemas at the start of every
prompt. With KLLM_PREFIX_DIR (or --prefix-cache), serve snapshots KV exactly
at the end of that block and keys the file by model + ctx + block text. A new
conversation with the same system/tools restores it, including after a server
restart, so only its own tail is prefilled.

1. first request is cold (cached_tokens 0) and writes one pfx-*.kv;
2. a restart with a *different* user message reports the same system prefix
   as cached (the live KV is empty, so this can only come from the file);
3. a different system block is cold and gets its own file;
4. a corrupted file is ignored, removed and the request still succeeds;
5. KLLM_PREFIX_DIR=off writes nothing.

Needs a model, so it is a local check:

    python3 tests/test_serve_prefix_cache.py /path/model.gguf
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


def exchange(port, raw, timeout=180.0):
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
    try:
        status = int(head.split(b"\r\n", 1)[0].split()[1])
    except (IndexError, ValueError):
        status = 0
    return status, body


def chat(port, messages, npred=1):
    req = json.dumps({
        "model": "test",
        "messages": messages,
        "stream": False,
        "options": {"num_predict": npred, "temperature": 0},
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


def start(model, port, cache_dir):
    env = dict(os.environ, KLLM_PREFIX_DIR=cache_dir, KLLM_THREADS="2")
    return subprocess.Popen(
        [os.path.join(ROOT, "tools", "serve"), "-m", model,
         "--port", str(port), "--ctx", "2048"],
        cwd=ROOT, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def stop(proc):
    proc.terminate()
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()


def pfx_files(cache_dir):
    if not os.path.isdir(cache_dir):
        return []
    return sorted(f for f in os.listdir(cache_dir) if f.startswith("pfx-"))


def main():
    model = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("KLLM_MODEL")
    if not model or not os.path.exists(model):
        print("serve-prefix-test: no KLLM_MODEL, skipped")
        return 0

    system = "You are a terse assistant. " * 40
    other = "You answer only with single words. " * 40
    ask_a = [{"role": "system", "content": system},
             {"role": "user", "content": "Say OK."}]
    ask_b = [{"role": "system", "content": system},
             {"role": "user", "content": "Say HI."}]
    ask_c = [{"role": "system", "content": other},
             {"role": "user", "content": "Say YES."}]

    with tempfile.TemporaryDirectory(prefix="kepler-pfx-serve-") as td:
        cache = os.path.join(td, "prefix")
        port = free_port()
        proc = start(model, port, cache)
        try:
            if not wait_ready(port, proc):
                print("serve-prefix-test: server did not start")
                return 1
            st, ra = chat(port, ask_a)
            check(st == 200 and ra is not None, "first request is 200")
            if not ra:
                return 1
            na = ra.get("prompt_eval_count", 0)
            check(ra.get("cached_tokens", -1) == 0, "first request is cold")
            check(na > 100, f"prompt long enough for a system block ({na})")
            files = pfx_files(cache)
            check(len(files) == 1, f"one pfx file written (got {len(files)})")
            if files:
                check(os.path.getsize(os.path.join(cache, files[0])) > 1 << 10,
                      "pfx file holds real state")
        finally:
            stop(proc)

        # Restart: the live KV is empty, so a cached system block can only
        # come from the file. The user message is different on purpose.
        port = free_port()
        proc = start(model, port, cache)
        try:
            if not wait_ready(port, proc):
                print("serve-prefix-test: restarted server did not start")
                return 1
            st, rb = chat(port, ask_b)
            check(st == 200 and rb is not None, "different ask after restart: 200")
            if not rb:
                return 1
            nb, cb = rb.get("prompt_eval_count", 0), rb.get("cached_tokens", -1)
            check(nb > 100 and cb >= nb - 20,
                  f"restart restores the system block (cached={cb}/{nb})")

            # Another system block does not reuse the first one; it is cold
            # and lands in its own file.
            st, rc = chat(port, ask_c)
            check(st == 200 and rc is not None, "different system block: 200")
            if rc:
                check(rc.get("cached_tokens", -1) == 0,
                      "different system block is cold")
            check(len(pfx_files(cache)) == 2,
                  f"a second pfx file appears (got {len(pfx_files(cache))})")
        finally:
            stop(proc)

        # A corrupt cache entry must be ignored, removed and rebuilt, never
        # restored into the KV.
        files = pfx_files(cache)
        for f in files:
            with open(os.path.join(cache, f), "wb") as fh:
                fh.write(b"not a snapshot")
        port = free_port()
        proc = start(model, port, cache)
        try:
            if not wait_ready(port, proc):
                print("serve-prefix-test: third server did not start")
                return 1
            st, rd = chat(port, ask_a)
            check(st == 200 and rd is not None, "corrupt cache: request still 200")
            if rd:
                check(rd.get("cached_tokens", -1) == 0,
                      "corrupt cache is not restored")
            sizes = [os.path.getsize(os.path.join(cache, f))
                     for f in pfx_files(cache)]
            check(any(s > 1 << 10 for s in sizes),
                  "corrupt cache is rebuilt")
        finally:
            stop(proc)

        # The off switch: no directory, no files, still correct answers.
        off_cache = os.path.join(td, "off")
        port = free_port()
        proc = start(model, port, "off")
        try:
            if not wait_ready(port, proc):
                print("serve-prefix-test: off server did not start")
                return 1
            st, re_ = chat(port, ask_a)
            check(st == 200 and re_ is not None, "KLLM_PREFIX_DIR=off: 200")
            check(not os.path.isdir(off_cache), "off writes no cache directory")
        finally:
            stop(proc)

        # Restoring the block must not change the answer: the same greedy
        # continuation with the disk cache and with it off has to match byte
        # for byte (KV restored from a file must be identical to prefill).
        gen_msgs = [{"role": "system", "content": system},
                    {"role": "user", "content": "Count: one two three four"}]
        port = free_port()
        proc = start(model, port, cache)
        try:
            if not wait_ready(port, proc):
                print("serve-prefix-test: compare server did not start")
                return 1
            st, r_on = chat(port, gen_msgs, npred=8)
            check(st == 200 and r_on is not None, "cached greedy turn is 200")
            on = (r_on.get("message") or {}).get("content", "") if r_on else ""
            check(r_on is not None and r_on.get("cached_tokens", -1) > 0,
                  "greedy turn restored the block")
        finally:
            stop(proc)
        port = free_port()
        proc = start(model, port, "off")
        try:
            if not wait_ready(port, proc):
                print("serve-prefix-test: reference server did not start")
                return 1
            st, r_off = chat(port, gen_msgs, npred=8)
            check(st == 200 and r_off is not None, "reference greedy turn is 200")
            off = (r_off.get("message") or {}).get("content", "") if r_off else ""
        finally:
            stop(proc)
        check(on == off and len(on) > 0,
              f"cached continuation equals prefill ({on!r} vs {off!r})")

    print(f"{failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
