#!/usr/bin/env python3
"""Long-run chat soak: many turns, bounded memory.

The agent path is meant to survive a session left open for days. The history
is folded by compaction and the transcript store is capped, so after the model
is loaded the resident set and the open file descriptors should stay flat.

This drives the plain (piped) REPL, which is the same chat loop without the
full-screen renderer. Compaction, history, the runtime state and tool plumbing
are all exercised; the UI store has its own C test (tests/test_chat_ui).

    python3 tests/test_chat_soak.py /path/model.gguf [turns]

Needs a model, so it is a local check, not CI.
"""
import json
import os
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_TURNS = 80
WARMUP_FRAC = 0.25
MAX_GROWTH_KB = 128 * 1024       # 128 MB after warmup
MAX_VRAM_MB = 64                 # device total, MB after warmup (GPU runs only)
MAX_FD_GROWTH = 8
failures = 0


def check(cond, what):
    global failures
    print(f"{what:<62} {'OK' if cond else 'FAIL'}", flush=True)
    if not cond:
        failures += 1


def gpu_used_mb():
    """GPU memory in use, in MB, or None when there is no NVIDIA device.

    Per-process numbers are [N/A] on older drivers, so this is the device
    total: run the soak on an otherwise idle GPU. A per-compaction VRAM leak
    would still show up as a rising total.
    """
    try:
        r = subprocess.run(
            ["nvidia-smi", "--query-gpu=memory.used",
             "--format=csv,noheader,nounits"],
            capture_output=True, text=True, timeout=3)
    except (OSError, subprocess.SubprocessError):
        return None
    if r.returncode != 0:
        return None
    vals = []
    for line in r.stdout.splitlines():
        try:
            vals.append(int(line.strip()))
        except ValueError:
            pass
    return max(vals) if vals else None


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


def main():
    model = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("KLLM_MODEL")
    turns = int(sys.argv[2]) if len(sys.argv) > 2 else DEFAULT_TURNS
    ctx = int(os.environ.get("SOAK_CTX", "256"))
    if not model or not os.path.exists(model):
        print("chat-soak: no KLLM_MODEL, skipped")
        return 0

    prompts = [f"Name one object, number {i}." for i in range(turns)]
    lines = "\n".join(prompts) + "\n/exit\n"

    with tempfile.TemporaryDirectory(prefix="kepler-soak-") as td:
        conf = os.path.join(td, "chat.conf")
        with open(conf, "w", encoding="utf-8") as f:
            f.write(f"ctx {ctx}\n"
                    "compact on\n"
                    "compact_pct 50\n"
                    "n_predict 4\n"
                    "temp 0\n"
                    "think off\n"
                    "stats off\n")
        logs = os.path.join(td, "logs")
        env = dict(os.environ)
        env["KLLM_CHAT_CONFIG"] = conf
        env["KLLM_CHAT_SYS_CONFIG"] = os.path.join(td, "missing.conf")
        env["KLLM_CHAT_LOG_DIR"] = logs
        try:
            proc = subprocess.Popen(
                [os.path.join(ROOT, "tools", "chat"), "--repl", "-m", model],
                stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT, text=True, cwd=ROOT, env=env)
        except OSError as e:
            print(f"chat-soak: cannot start chat: {e}")
            return 1

        chunks = []

        def drain():
            for line in proc.stdout:
                chunks.append(line)

        reader = threading.Thread(target=drain, daemon=True)
        reader.start()

        t0 = time.time()
        samples = []
        try:
            proc.stdin.write(lines)
            proc.stdin.flush()
            proc.stdin.close()
        except OSError:
            pass

        deadline = t0 + 1800
        vram = []
        next_vram = 0.0
        while proc.poll() is None:
            now = time.time() - t0
            rss = status(proc.pid, "VmRSS")
            fds = fd_count(proc.pid)
            if rss is not None:
                samples.append((now, rss, fds))
            if now >= next_vram:
                mb = gpu_used_mb()
                if mb is not None:
                    vram.append((now, mb))
                next_vram = now + 1.0
            if time.time() > deadline:
                proc.kill()
                print("chat-soak: timed out")
                break
            time.sleep(0.05)

        rc = proc.wait()
        reader.join(timeout=5)
        out = "".join(chunks)

        # The journal keeps every message, so its size is the one place that
        # may grow with the number of turns (on disk, not in RAM).
        journal = []
        try:
            journal = [f for f in os.listdir(logs) if f.endswith(".jsonl")]
        except OSError:
            pass
        journal_lines = 0
        marker_lines = 0
        if journal:
            with open(os.path.join(logs, journal[0]), encoding="utf-8") as f:
                for raw in f:
                    if not raw.strip():
                        continue
                    try:
                        role = json.loads(raw).get("role")
                    except ValueError:
                        role = None
                    if role in ("compact", "reset"):
                        marker_lines += 1
                    else:
                        journal_lines += 1

    elapsed = time.time() - t0
    folded = out.count("[context compacted:")
    skipped = out.count("[context compaction did not fit")
    check(rc == 0, f"exit code 0 (got {rc})")
    check("context full" not in out, "no context-full failure")
    check(folded >= 3, f"compaction fired repeatedly (got {folded})")
    # With a very small ctx the kept window can itself exceed the trigger, so a
    # rebuild is sometimes refused until the live state grows. That is safe as
    # long as compaction still wins often enough to keep the window open.
    check(skipped <= folded, f"skips do not dominate (got {skipped} skipped)")
    check(bool(journal), "the session journal was created")
    check(journal_lines == 2 * turns,
          f"the journal keeps every message (got {journal_lines}, want {2 * turns})")
    check(marker_lines >= folded,
          f"compaction boundaries are marked (got {marker_lines}, folded {folded})")

    if len(samples) < 20:
        check(False, f"enough samples (got {len(samples)})")
    else:
        # Drop the final half-second: /exit frees the model and the sampler
        # would otherwise record the teardown as a huge "drop".
        body = [s for s in samples if s[0] <= elapsed - 0.5]
        warm = elapsed * WARMUP_FRAC
        late = [s for s in body if s[0] >= warm]
        if len(late) < 10:
            late = body[-10:]
        base_rss = late[0][1]
        peak_rss = max(s[1] for s in late)
        end_rss = late[-1][1]
        check(peak_rss - base_rss < MAX_GROWTH_KB,
              f"RSS bounded after warmup "
              f"(base {base_rss} kB, peak {peak_rss} kB, +{peak_rss - base_rss} kB)")
        check(end_rss - base_rss < MAX_GROWTH_KB,
              f"RSS flat before exit "
              f"(end {end_rss} kB, +{end_rss - base_rss} kB)")
        fds = [s[2] for s in late if s[2] is not None]
        if fds:
            check(max(fds) - min(fds) <= MAX_FD_GROWTH,
                  f"fd count bounded (min {min(fds)}, max {max(fds)})")
        # RSS does not see VRAM. Compaction resets the runtime, so a per-refold
        # GPU leak would show up here and nowhere else.
        gpu = [s for s in vram if s[1] > 0 and s[0] <= elapsed - 0.5]
        if gpu:
            warmv = [s for s in gpu if s[0] >= warm] or gpu
            base_v = warmv[0][1]
            peak_v = max(s[1] for s in warmv)
            check(peak_v - base_v < MAX_VRAM_MB,
                  f"GPU memory bounded after warmup "
                  f"(base {base_v} MB, peak {peak_v} MB, +{peak_v - base_v} MB)")

    print(f"{turns} turns, ctx {ctx}, {elapsed:.1f} s, {folded} compaction(s)")
    print(f"{failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
