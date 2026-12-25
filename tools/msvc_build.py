#!/usr/bin/env python3
"""Build the production Windows binaries with MSVC (cl.exe + link.exe).

Mirrors `make mingw-build`: the same sources, objects and system libraries,
but compiled natively with cl.exe. Run from a Visual Studio developer prompt
(or rely on the CI step that calls vcvars64.bat first).
"""
import concurrent.futures
import glob
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "msvc")
OBJ = os.path.join(OUT, "obj")


def version():
    try:
        with open(os.path.join(ROOT, "Makefile"), encoding="utf-8") as f:
            m = re.search(r"^LIB_VERSION\s*:=\s*(\S+)", f.read(), re.M)
        if m:
            return m.group(1)
    except OSError:
        pass
    return "0.5.0"


def makefile_sources():
    """Read the simple source-list variables from the Makefile."""
    with open(os.path.join(ROOT, "Makefile"), encoding="utf-8") as f:
        text = f.read()
    text = re.sub(r"\\\r?\n", " ", text)
    raw = {}
    for line in text.splitlines():
        m = re.match(r"^([A-Z][A-Z0-9_]*)\s*:?=\s*(.*)$", line)
        if m:
            raw[m.group(1)] = m.group(2).strip()

    def expand(value, depth=0):
        if depth > 20:
            return value
        def sub(m):
            name = m.group(1)
            body = raw.get(name, "")
            body = expand(body, depth + 1)
            if m.group(2):
                op = m.group(2)
                fm = re.match(r"\.([A-Za-z0-9_]+)=\.([A-Za-z0-9_]+)$", op)
                if fm:
                    old, new = "." + fm.group(1), "." + fm.group(2)
                    return " ".join(t[:-len(old)] + new if t.endswith(old) else t
                                    for t in body.split())
            return body
        return re.sub(r"\$\(([A-Z0-9_]+)(?::([^)]*))?\)", sub, value)

    def words(name):
        out = []
        for tok in expand("$(" + name + ")").split():
            if tok.endswith(".o"):
                tok = tok[:-2] + ".c"
            out.append(tok)
        return out

    return words


def build_specs(words):
    core = words("SRC_CORE")
    model = words("SRC_MODEL")
    kepler_extra = (words("DEBUG_OBJ") + words("SESSIONS_OBJ") +
                    words("MEMORY_CLI_OBJ") + words("SCHEDULE_CLI_OBJ") +
                    words("PLANNER_SERVE_OBJ") + words("QUEUE_CLI_OBJ") +
                    words("CHATD_CLI_OBJ") +
                    ["tools/schedule_speak.c", "src/agent_memory.c",
                     "src/agent_schedule.c", "src/agent_queue.c",
                     "src/agent_planner.c", "src/agent_web.c",
                     "src/agent_interrupt.c", "src/agent_desktop_dir.c",
                     "tools/chat_engine.c", "src/audio_output.c",
                     "src/vision.c", "src/vision_image.c", "src/vision_gpu.c",
                     "src/vision_gemma4.c", "src/vision_gemma4_gpu.c"] +
                    words("CHATCFG_OBJ") + words("TOOLPOLICY_OBJ") +
                    words("SESSIONLOG_OBJ") + words("VISIONFIND_OBJ"))
    chat_extra = (words("LINEEDIT_OBJ") + words("AGENT_OBJ") +
                  words("TOOLPOLICY_OBJ") + words("CHATCFG_OBJ") +
                  words("CHATUI_OBJ") + words("MCP_OBJ") +
                  words("SESSIONLOG_OBJ") + words("UPDATE_OBJ") +
                  words("VISIONFIND_OBJ") +
                  ["src/tool_guard.c", "src/session_tabs.c",
                   "src/audio_capture.c", "src/audio_output.c"] +
                  words("REMOTE_OBJ"))

    def dedupe(paths):
        return list(dict.fromkeys(paths))

    specs = {
        "kepler": dedupe(["tools/kepler.c", "tools/kepler_runs.c",
                          "tools/kepler_pull.c", "tools/kepler_voice.c"] +
                         kepler_extra + core),
        "chat": dedupe(words("MINGW_CHAT_SRCS") + model + core + chat_extra),
        "serve": dedupe(words("MINGW_SERVE_SRCS") + model + core +
                        words("VISIONFIND_OBJ")),
        "engine": dedupe(["tools/engine.c"] + core),
        "engine_worker": dedupe(["tools/engine_worker.c",
                                 "src/engine_worker.c"] + model + core),
    }
    for name, srcs in specs.items():
        missing = [s for s in srcs if not os.path.isfile(os.path.join(ROOT, s))]
        if missing:
            raise SystemExit(f"msvc-build: missing sources for {name}: {missing}")
    return specs


def obj_path(src):
    return os.path.join(OBJ, os.path.splitext(src)[0] + ".obj")


def find_tool(name):
    exe = shutil.which(name) or shutil.which(name + ".exe")
    if not exe:
        print(f"msvc-build: {name} not found (run inside a VS developer prompt)",
              file=sys.stderr)
        sys.exit(2)
    return exe


def main():
    cl = find_tool("cl")
    link = find_tool("link")
    specs = build_specs(makefile_sources())
    inc = os.path.join(ROOT, "include")
    base_flags = [
        "/nologo", "/std:c11", "/O2", "/W3", "/c",
        "/I" + inc,
        "/I" + os.path.join(ROOT, "tools"),
        "/I" + os.path.join(ROOT, "src"),
        "/I" + os.path.join(ROOT, "tests"),
        "/FI" + os.path.join(inc, "kl_compat.h"),
        "/FI" + os.path.join(inc, "kl_win_paths.h"),
        "/D_WIN32_WINNT=0x0A00",
        '/DKEPLER_VERSION="' + version() + '"',
    ]
    win_main = "tools/win_main.c"
    win_main_obj = os.path.join(OBJ, "win_main.obj")
    all_srcs = list(dict.fromkeys(
        [s for srcs in specs.values() for s in srcs] + [win_main]))

    os.makedirs(OBJ, exist_ok=True)

    def compile_one(src):
        obj = win_main_obj if src == win_main else obj_path(src)
        os.makedirs(os.path.dirname(obj), exist_ok=True)
        cmd = [cl] + base_flags + ["/Fo" + obj]
        if src == win_main:
            cmd.append("/DKL_WIN_NO_MAIN_RENAME")
        cmd.append(os.path.join(ROOT, src))
        r = subprocess.run(cmd, cwd=ROOT, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True,
                           errors="replace")
        return src, r.returncode, r.stdout

    failed = []
    workers = min(len(all_srcs), os.cpu_count() or 4)
    with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as ex:
        for src, rc, out in ex.map(compile_one, all_srcs):
            if rc != 0:
                failed.append(src)
                print("FAIL " + src)
                sys.stdout.write(out)
    if failed:
        print(f"msvc-build: compile FAILED ({len(failed)} files)")
        return 1
    print(f"msvc-build: compiled {len(all_srcs)} sources")

    libs = ["ws2_32.lib", "shell32.lib", "user32.lib", "psapi.lib",
            "userenv.lib", "advapi32.lib", "ole32.lib", "uuid.lib",
            "winmm.lib"]
    for name, srcs in specs.items():
        exe = os.path.join(OUT, name + ".exe")
        objs = [win_main_obj] + [obj_path(s) for s in srcs]
        cmd = [link, "/nologo", "/OUT:" + exe] + objs + libs
        r = subprocess.run(cmd, cwd=ROOT, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True,
                           errors="replace")
        if r.returncode != 0:
            print(f"FAIL link {name}.exe")
            sys.stdout.write(r.stdout)
            return 1
        print(f"msvc-build: {name}.exe OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
