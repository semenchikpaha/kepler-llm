#!/usr/bin/env python3
"""Smoke-test production MinGW executables, optionally through Wine.

The C suite covers the libraries and the combined test binary; this script
exercises the built production programs (kepler.exe, chat.exe, serve.exe,
engine.exe and engine_worker.exe) end to end without a model or a GPU. It is run by the
windows-mingw CI job under Wine and can also be used locally with any Wine
loader.
"""
import argparse
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from tiny_model import write_tiny_qwen35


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
    ap.add_argument("--serve-bind", default="127.0.0.1",
                    help="bind address passed to serve.exe (default: 127.0.0.1)")
    ap.add_argument("--serve-connect", default=None,
                    help="address used to query serve.exe (default: loopback "
                         "unless --serve-bind is 0.0.0.0; useful for a "
                         "containerized Wine where loopback is not shared)")
    args = ap.parse_args()

    failures = 0

    def check(ok, what):
        nonlocal failures
        print(f"{what:<64} {'OK' if ok else 'FAIL'}")
        if not ok:
            failures += 1

    def make_env(env_extra=None):
        env = os.environ.copy()
        if args.wine:
            env.setdefault("WINEDEBUG", "-all")
            env.setdefault("WINEDLLOVERRIDES", "mscoree,mshtml=")
            # Wine decodes Unix argv/environment into UTF-16 using the Unix
            # locale, so the Unicode-path checks below need a UTF-8 locale.
            env["LANG"] = "C.UTF-8"
            env["LC_ALL"] = "C.UTF-8"
        if env_extra:
            env.update(env_extra)
        return env

    def run_exe(name, exe_args, env_extra=None):
        exe = os.path.join(args.build_dir, name + ".exe")
        if not os.path.isfile(os.path.join(ROOT, exe)):
            return 127, f"missing {exe}"
        cmd = ([args.wine] if args.wine else []) + [exe] + list(exe_args)
        env = make_env(env_extra)
        try:
            proc = subprocess.run(
                cmd, cwd=ROOT, env=env, stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT, text=True, encoding="utf-8",
                errors="replace", timeout=args.timeout,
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

        space_conf = os.path.join(tmp, "space dir", "my conf.conf")
        rc, out = run_exe("kepler", ["config", "init"],
                          {"KEPLER_CONFIG": rel + "/space dir/my conf.conf"})
        check(rc == 0 and os.path.isfile(space_conf) and "wrote " in out,
              "kepler config init handles spaces in paths")

        cyr_rel_conf = rel + "/кириллица папка/мой конф.conf"
        cyr_conf = os.path.join(tmp, "кириллица папка", "мой конф.conf")
        cyr_env = {"KEPLER_CONFIG": cyr_rel_conf}
        rc, out = run_exe("kepler", ["config", "init"], cyr_env)
        check(rc == 0 and os.path.isfile(cyr_conf) and "wrote " in out and
              "кириллица папка" in out,
              "kepler config init handles Cyrillic paths")
        rc_set, out_set = run_exe(
            "kepler", ["config", "set", "model.ctx", "4096"], cyr_env)
        rc_show, show = run_exe("kepler", ["config", "show"], cyr_env)
        body = ""
        if os.path.isfile(cyr_conf):
            with open(cyr_conf, encoding="utf-8", errors="replace") as f:
                body = f.read()
        check(rc_set == 0 and rc_show == 0 and
              "model.ctx = 4096" in out_set and "ctx = 4096" in show and
              "ctx = 4096" in body,
              "kepler config set/show persist Cyrillic config paths")

        models_dir = os.path.join(tmp, "models")
        tiny_host = os.path.join(models_dir, "tiny-qwen35.gguf")
        rel_tiny = rel + "/models/tiny-qwen35.gguf"
        write_tiny_qwen35(tiny_host)
        cyr_models_dir = os.path.join(tmp, "модели")
        tiny_cyr_host = os.path.join(cyr_models_dir, "крошка.gguf")
        rel_tiny_cyr = rel + "/модели/крошка.gguf"
        write_tiny_qwen35(tiny_cyr_host)

        rc, out = run_exe("kepler", ["doctor", rel_tiny_cyr])
        check(rc == 0 and "qwen35" in out and "model:" in out and
              "CPU" in out,
              "kepler doctor reads a Cyrillic model path on CPU")

        rc, out = run_exe("kepler", ["doctor", rel_tiny])
        check(rc == 0 and "qwen35" in out and "model:" in out and
              "CPU" in out,
              "kepler doctor reads the synthetic model on CPU")

        models_env = {"KEPLER_CONFIG": rel + "/models.conf"}
        run_exe("kepler", ["config", "init"], models_env)
        rc_set, out_set = run_exe(
            "kepler", ["config", "set", "model.dir", rel + "/models"],
            models_env)
        rc, out = run_exe("kepler", ["models", "--json"], models_env)
        models = None
        if rc == 0:
            try:
                models = json.loads(out.strip().splitlines()[-1])
            except (ValueError, IndexError):
                models = None
        listed = []
        if isinstance(models, dict) and isinstance(models.get("models"), list):
            listed = [m for m in models["models"] if isinstance(m, dict)]
        hit = [m for m in listed if m.get("name") == "tiny-qwen35"]
        check(rc == 0 and rc_set == 0 and len(hit) == 1 and
              hit[0].get("arch") == "qwen35" and
              hit[0].get("supported") is True,
              "kepler models --json scans and plans the synthetic model")

        cyr_models_env = {"KEPLER_CONFIG": rel + "/cyr-models.conf"}
        rc_init, _ = run_exe("kepler", ["config", "init"], cyr_models_env)
        rc_dir, _ = run_exe(
            "kepler", ["config", "set", "model.dir", rel + "/модели"],
            cyr_models_env)
        rc, out = run_exe("kepler", ["models", "--json"], cyr_models_env)
        cyr_models = None
        if rc == 0:
            try:
                cyr_models = json.loads(out.strip().splitlines()[-1])
            except (ValueError, IndexError):
                cyr_models = None
        cyr_listed = []
        if isinstance(cyr_models, dict) and \
                isinstance(cyr_models.get("models"), list):
            cyr_listed = [m for m in cyr_models["models"]
                          if isinstance(m, dict)]
        cyr_hit = [m for m in cyr_listed if m.get("name") == "крошка"]
        check(rc_init == 0 and rc_dir == 0 and rc == 0 and
              len(cyr_hit) == 1 and cyr_hit[0].get("arch") == "qwen35",
              "kepler models --json scans a Cyrillic model directory")

        rc, out = run_exe(
            "chat", ["--model", rel_tiny_cyr, "-p", "hi", "-q", "--raw",
                     "--n-gpu-layers", "0", "--ctx", "256", "-n", "1",
                     "--format", "json"],
            {"KLLM_CPU": "1", "KLLM_CHAT_PREFIX": "0"})
        chat_json = None
        if out.strip():
            try:
                chat_json = json.loads(out.strip().splitlines()[-1])
            except (ValueError, IndexError):
                chat_json = None
        check(isinstance(chat_json, dict) and chat_json.get("exit_code") == 0 and
              not chat_json.get("error") and
              isinstance(chat_json.get("answer"), str) and
              chat_json.get("gtok", 0) >= 1,
              "chat.exe generates a token on CPU from the synthetic model")

        # Production serve.exe on CPU: bind a loopback ephemeral port, wait
        # for /api/version, then generate one token through /api/generate.
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
            probe.bind(("127.0.0.1", 0))
            port = probe.getsockname()[1]
        connect_host = args.serve_connect
        if not connect_host:
            connect_host = ("127.0.0.1" if args.serve_bind in ("0.0.0.0", "::")
                            else args.serve_bind)
        serve_exe = os.path.join(args.build_dir, "serve.exe")
        serve_log_path = os.path.join(tmp, "serve.log")
        serve_version_ok = False
        serve_generate_ok = False
        serve_proc = None
        serve_log_f = open(serve_log_path, "wb")
        opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
        try:
            if os.path.isfile(os.path.join(ROOT, serve_exe)):
                serve_cmd = (([args.wine] if args.wine else []) + [serve_exe] +
                             ["--model", rel_tiny_cyr, "--host",
                              args.serve_bind, "--port", str(port),
                              "--ctx", "256"])
                serve_env = make_env({
                    "KLLM_CPU": "1",
                    "KLLM_PREFIX_DIR": "off",
                    "KEPLER_CONFIG": rel + "/кириллица папка/serve.conf",
                })
                serve_proc = subprocess.Popen(
                    serve_cmd, cwd=ROOT, env=serve_env,
                    stdout=serve_log_f, stderr=subprocess.STDOUT)
                version_data = None
                deadline = time.time() + 20
                while time.time() < deadline and serve_proc.poll() is None:
                    try:
                        with opener.open(
                                f"http://{connect_host}:{port}/api/version",
                                timeout=1) as resp:
                            version_data = json.loads(
                                resp.read().decode("utf-8", "replace"))
                        break
                    except Exception:
                        time.sleep(0.1)
                serve_version_ok = (isinstance(version_data, dict) and
                                    "version" in version_data)
                if serve_version_ok:
                    req = urllib.request.Request(
                        f"http://{connect_host}:{port}/api/generate",
                        data=json.dumps({
                            "model": "tiny-qwen35",
                            "prompt": "hi",
                            "stream": False,
                            "options": {"num_predict": 1},
                        }).encode("utf-8"),
                        headers={"Content-Type": "application/json"},
                        method="POST")
                    try:
                        with opener.open(req, timeout=15) as resp:
                            generated = json.loads(
                                resp.read().decode("utf-8", "replace"))
                        serve_generate_ok = (
                            isinstance(generated, dict) and
                            generated.get("done") is True and
                            generated.get("eval_count", 0) >= 1 and
                            isinstance(generated.get("response"), str))
                    except Exception:
                        serve_generate_ok = False
        finally:
            if serve_proc is not None and serve_proc.poll() is None:
                serve_proc.terminate()
                try:
                    serve_proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    serve_proc.kill()
                    serve_proc.wait(timeout=5)
            if args.wine and serve_proc is not None:
                # A wrapper such as docker exec may leave the Wine child alive
                # after the loader process is terminated.
                try:
                    subprocess.run(
                        ([args.wine] + ["taskkill", "/F", "/IM", "serve.exe"]),
                        cwd=ROOT, env=make_env(), stdout=subprocess.DEVNULL,
                        stderr=subprocess.DEVNULL, timeout=15)
                except Exception:
                    pass
            serve_log_f.close()
        check(serve_version_ok,
              "serve.exe answers /api/version on CPU")
        check(serve_generate_ok,
              "serve.exe completes /api/generate on CPU")
        if not (serve_version_ok and serve_generate_ok):
            try:
                with open(serve_log_path, encoding="utf-8",
                          errors="replace") as f:
                    print(f.read()[-2000:])
            except OSError:
                pass
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    rc, out = run_exe("chat", ["--help"])
    check(rc == 0 and "usage:" in out and "--model PATH" in out,
          "chat --help prints usage")

    rc, out = run_exe("serve", ["--help"])
    check(rc == 0 and "OpenAI/Ollama-compatible" in out and
          "--model PATH" in out, "serve --help prints usage")

    rc, out = run_exe("engine", ["--help"])
    check(rc == 0 and "usage: engine" in out and "--port N" in out,
          "engine --help prints usage")

    rc, out = run_exe("engine_worker", [])
    check(rc == 2 and "usage:" in out and "--listen" in out,
          "engine_worker without arguments explains its usage")

    print(f"\nwin smoke: {failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
