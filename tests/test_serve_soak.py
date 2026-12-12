#!/usr/bin/env python3
"""Long-run serve soak: many requests, bounded memory.

`tools/serve` is meant to stay up as a service. Requests are handled one at a
time on a single session, so after the model is loaded the resident set and
the open file descriptors should stay flat across many generations.

    python3 tests/test_serve_soak.py /path/model.gguf [requests]

Local only (loads a model). Needs a free port; the server is started and
stopped by this script.
"""
import json
import os
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_REQUESTS = 120
MAX_GROWTH_KB = 128 * 1024
MAX_FD_GROWTH = 4
failures = 0


def check(cond, what):
    global failures
    print(f"{what:<62} {'OK' if cond else 'FAIL'}", flush=True)
    if not cond:
        failures += 1


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def status(pid, field):
    try:
        with open(f"/proc/{pid}/status", encoding="ascii") as f:
            for line in f:
                if line.startswith(field + ":"):
                    return int(line.split()[1])
    except OSError:
        pass
    return None


def fd_count(pid):
    try:
        return len(os.listdir(f"/proc/{pid}/fd"))
    except OSError:
        return None


def post(port, path, payload, timeout=120):
    data = json.dumps(payload).encode()
    req = urllib.request.Request(
        f"http://127.0.0.1:{port}{path}", data=data,
        headers={"Content-Type": "application/json"}, method="POST")
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return r.status, r.read()


def wait_ready(port, proc, deadline):
    while time.time() < deadline:
        if proc.poll() is not None:
            return False
        try:
            with urllib.request.urlopen(
                    f"http://127.0.0.1:{port}/api/tags", timeout=2) as r:
                if r.status == 200:
                    return True
        except (urllib.error.URLError, OSError):
            pass
        time.sleep(0.2)
    return False


def main():
    model = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("KLLM_MODEL")
    count = int(sys.argv[2]) if len(sys.argv) > 2 else DEFAULT_REQUESTS
    if not model or not os.path.exists(model):
        print("serve-soak: no KLLM_MODEL, skipped")
        return 0

    port = free_port()
    env = dict(os.environ, KLLM_PREFIX_DIR="off")
    err = tempfile.NamedTemporaryFile(
        prefix="kepler-serve-soak-", suffix=".log", delete=False, mode="w+")
    proc = subprocess.Popen(
        [os.path.join(ROOT, "tools", "serve"), "--model", model,
         "--port", str(port), "--ctx", "256"],
        stdout=subprocess.DEVNULL, stderr=err,
        cwd=ROOT, env=env, text=True)
    try:
        if not wait_ready(port, proc, time.time() + 180):
            if proc.poll() is not None:
                err.flush()
                err.seek(0)
                print(f"serve-soak: server did not become ready\n{err.read()[-600:]}")
            else:
                print("serve-soak: server did not become ready in time")
            return 1

        samples = []
        bad = 0
        t0 = time.time()
        for i in range(count):
            try:
                st, body = post(port, "/api/generate", {
                    "model": "soak", "prompt": f"hello {i}",
                    "stream": False,
                    "options": {"num_predict": 1, "temperature": 0},
                })
                if st != 200 or b"response" not in body:
                    bad += 1
            except (urllib.error.URLError, OSError):
                bad += 1
            rss = status(proc.pid, "VmRSS")
            if rss is not None:
                samples.append((rss, fd_count(proc.pid)))

        elapsed = time.time() - t0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
        err.close()
        try:
            os.unlink(err.name)
        except OSError:
            pass

    check(bad == 0, f"every request answered (got {bad} bad)")
    if len(samples) < 10:
        check(False, f"enough samples (got {len(samples)})")
    else:
        # Warm up on the first tenth: the first requests still fault in pages.
        skip = max(1, len(samples) // 10)
        late = samples[skip:]
        base = late[0][0]
        peak = max(s[0] for s in late)
        end = late[-1][0]
        check(peak - base < MAX_GROWTH_KB,
              f"RSS bounded after warmup (base {base} kB, peak {peak} kB, "
              f"+{peak - base} kB)")
        check(end - base < MAX_GROWTH_KB,
              f"RSS flat at the end (end {end} kB, +{end - base} kB)")
        fds = [s[1] for s in late if s[1] is not None]
        if fds:
            check(max(fds) - min(fds) <= MAX_FD_GROWTH,
                  f"fd count bounded (min {min(fds)}, max {max(fds)})")

    print(f"{count} requests, {elapsed:.1f} s")
    print(f"{failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
