#!/usr/bin/env python3
"""Smoke-test production MinGW executables, optionally through Wine.

The C suite covers the libraries and the combined test binary; this script
exercises the built production programs (kepler.exe, chat.exe, serve.exe and
engine_worker.exe) end to end without a model or a GPU. It is run by the
windows-mingw CI job under Wine and can also be used locally with any Wine
loader.
"""
import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def norm_path(path):
    return (path or "").replace("\\", "/").rstrip("/").lower()


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--wine", metavar="LOADER",
                    default=os.environ.get("WINE", ""),
                    help="Wine loader to prepend to .exe arguments")
    ap.add_argument("--build-dir", default=os.path.join("build", "mingw"),
                    help="directory containing the cross-built .exe files")
    ap.add_argument("--timeout", type=int, default=60,
                    help="timeout per executable invocation in seconds")
    args = ap.parse_args()

    failures = 0

    def check(ok, what):
        nonlocal failures
        print(f"{what:<64} {'OK' if ok else 'FAIL'}")
        if not ok:
            failures += 1

    def run_exe(name, exe_args, env_extra=None):
        exe = os.path.join(args.build_dir, name + ".exe")
        if not os.path.isfile(os.path.join(ROOT, exe)):
            return 127, f"missing {exe}"
        cmd = ([args.wine] if args.wine else []) + [exe] + list(exe_args)
        env = os.environ.copy()
        if args.wine:
            env.setdefault("WINEDEBUG", "-all")
            env.setdefault("WINEDLLOVERRIDES", "mscoree,mshtml=")
        if env_extra:
            env.update(env_extra)
        try:
            proc = subprocess.run(
                cmd, cwd=ROOT, env=env, stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT, text=True, errors="replace",
                timeout=args.timeout,
            )
            return proc.returncode, proc.stdout
        except subprocess.TimeoutExpired:
            return 124, f"TIMEOUT after {args.timeout}s\n"
        except OSError as exc:
            return 127, f"failed to start: {exc}\n"

    rc, out = run_exe("kepler", ["--help"])
    check(rc == 0 and "usage: kepler <command>" in out,
          "kepler --help prints usage")

    rc, out = run_exe("kepler", ["doctor"])
    check(rc == 0 and "kepler doctor" in out and "host:" in out and
          "ram:" in out and "gpu:" in out and "model:" in out,
          "kepler doctor reports host diagnostics")

    rc, out = run_exe("kepler", ["config", "path"])
    cfg_path = out.strip().splitlines()[-1] if out.strip() else ""
    check(rc == 0 and cfg_path.lower().endswith("kepler.conf") and
          "appdata" in cfg_path.lower() and "kepler" in cfg_path.lower(),
          "kepler config path uses the Windows config directory")

    rc, out = run_exe("kepler", ["debug", "paths", "--json"])
    paths = None
    if rc == 0:
        try:
            paths = json.loads(out.strip().splitlines()[-1])
        except (ValueError, IndexError):
            paths = None
    expected_keys = {"data", "cache", "config", "state", "models", "runs",
                     "sessions", "chat_config", "mcp_config", "kepler_config"}
    check(isinstance(paths, dict) and expected_keys.issubset(paths),
          "kepler debug paths --json returns all path rows")
    if isinstance(paths, dict):
        data = norm_path(paths.get("data"))
        config = norm_path(paths.get("config"))
        check("appdata" in data and data.endswith("/kepler") and
              "appdata" in config and config.endswith("/kepler"),
              "debug paths data/config use native AppData roots")
        check(norm_path(paths.get("runs")).startswith(data + "/") and
              norm_path(paths.get("sessions")).startswith(data + "/"),
              "debug paths runs/sessions live under the data directory")
        check(norm_path(paths.get("chat_config")).startswith(config + "/") and
              norm_path(paths.get("mcp_config")).startswith(config + "/") and
              norm_path(paths.get("kepler_config")).startswith(config + "/"),
              "debug paths config files live under the config directory")
        for cmd, tail in (("memory", "memory/memory.jsonl"),
                          ("schedule", "schedule/schedule.jsonl"),
                          ("queue", "queue/queue.jsonl")):
            rc, out = run_exe("kepler", [cmd, "path"])
            val = norm_path(out.strip().splitlines()[-1] if out.strip() else "")
            check(rc == 0 and val.startswith(data + "/") and
                  val.endswith("/" + tail),
                  f"kepler {cmd} path lives under the native data directory")

    rc, out = run_exe("kepler", ["voice", "status"])
    check(rc == 0 and "ASR" in out and "TTS" in out and "VAD" in out,
          "kepler voice status reports native voice packages")

    rc, out = run_exe("kepler", ["debug", "agents", "--json"])
    agents = None
    if rc == 0:
        try:
            agents = json.loads(out.strip().splitlines()[-1])
        except (ValueError, IndexError):
            agents = None
    ids = set()
    if isinstance(agents, dict) and isinstance(agents.get("agents"), list):
        ids = {a.get("id") for a in agents["agents"] if isinstance(a, dict)}
    check({"chat", "agent", "plan"}.issubset(ids),
          "kepler debug agents --json lists built-in agents")

    rc, out = run_exe("kepler", ["sessions", "list", "--json"])
    sessions = None
    if rc == 0:
        try:
            sessions = json.loads(out.strip().splitlines()[-1])
        except (ValueError, IndexError):
            sessions = None
    check(rc == 0 and isinstance(sessions, list),
          "kepler sessions list --json returns a JSON list")

    rc, out = run_exe("kepler", ["memory", "list", "--json"])
    memory = None
    if rc == 0:
        try:
            memory = json.loads(out.strip().splitlines()[-1])
        except (ValueError, IndexError):
            memory = None
    check(isinstance(memory, dict) and
          memory.get("format") == "kepler-memory" and
          isinstance(memory.get("entries"), list),
          "kepler memory list --json returns the memory store")

    # Exercise atomic config writes in a temporary directory under the build
    # tree. A relative path resolves identically in a host Wine prefix and in
    # the Linux bind-mounted CI/local containers, where /work is the repo root.
    build_root = os.path.join(ROOT, "build")
    os.makedirs(build_root, exist_ok=True)
    tmp = tempfile.mkdtemp(prefix="wine-smoke-", dir=build_root)
    rel = os.path.relpath(tmp, ROOT).replace(os.sep, "/")
    cfg_env = {"KEPLER_CONFIG": rel + "/kepler.conf"}
    conf_host = os.path.join(tmp, "kepler.conf")
    try:
        rc, out = run_exe("kepler", ["config", "init"], cfg_env)
        check(rc == 0 and os.path.isfile(conf_host) and
              "wrote " in out, "kepler config init writes kepler.conf")

        rc, out = run_exe("kepler", ["config", "set", "model.ctx", "4096"],
                          cfg_env)
        rc2, show = run_exe("kepler", ["config", "show"], cfg_env)
        body = ""
        if os.path.isfile(conf_host):
            with open(conf_host, encoding="utf-8", errors="replace") as f:
                body = f.read()
        check(rc == 0 and rc2 == 0 and "model.ctx = 4096" in out and
              "ctx = 4096" in show and "ctx = 4096" in body,
              "kepler config set/show persist a value")

        nested_win = rel.replace("/", "\\") + "\\nested\\kepler.conf"
        nested_host = os.path.join(tmp, "nested", "kepler.conf")
        rc, out = run_exe("kepler", ["config", "init"],
                          {"KEPLER_CONFIG": nested_win})
        check(rc == 0 and os.path.isfile(nested_host) and "wrote " in out,
              "kepler config init creates parents for a backslash path")

        planner_out = rel + "/planner.html"
        planner_host = os.path.join(tmp, "planner.html")
        rc, out = run_exe(
            "kepler", ["planner", "--month", "2026-12", "--out", planner_out],
            {"KEPLER_SCHEDULE_DIR": rel + "/schedule",
             "KEPLER_QUEUE_DIR": rel + "/queue"})
        html = ""
        if os.path.isfile(planner_host):
            with open(planner_host, encoding="utf-8", errors="replace") as f:
                html = f.read()
        check(rc == 0 and "planner: " in out and
              "<!DOCTYPE html>" in html and "2026" in html,
              "kepler planner writes an HTML dashboard")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    rc, out = run_exe("chat", ["--help"])
    check(rc == 0 and "usage:" in out and "--model PATH" in out,
          "chat --help prints usage")

    rc, out = run_exe("serve", ["--help"])
    check(rc == 0 and "OpenAI/Ollama-compatible" in out and
          "--model PATH" in out, "serve --help prints usage")

    rc, out = run_exe("engine_worker", [])
    check(rc == 2 and "usage:" in out and "--listen" in out,
          "engine_worker without arguments explains its usage")

    print(f"\nwin smoke: {failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
