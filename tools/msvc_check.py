#!/usr/bin/env python3
"""Syntax-check the portable tree with MSVC (cl.exe).

Run from a Visual Studio developer command prompt (or any shell where the
MSVC environment variables are set). The list mirrors `make mingw-check`:
all `src/*.c`, every `tools/*.c` except the POSIX-only helper sources, and
all `tests/test_*.c`. Windows-specific force includes match the MinGW build.
"""
import glob
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SKIP_TOOLS = {"tools_call.c", "ref_dump.c"}


def makefile_version():
    try:
        with open(os.path.join(ROOT, "Makefile"), encoding="utf-8") as f:
            m = re.search(r"^LIB_VERSION\s*:=\s*(\S+)", f.read(), re.M)
        if m:
            return m.group(1)
    except OSError:
        pass
    return "0.6.0"


def sources():
    out = sorted(glob.glob(os.path.join(ROOT, "src", "*.c")))
    out += [p for p in sorted(glob.glob(os.path.join(ROOT, "tools", "*.c")))
            if os.path.basename(p) not in SKIP_TOOLS]
    out += sorted(glob.glob(os.path.join(ROOT, "tests", "test_*.c")))
    return out


def main():
    cl = shutil.which("cl") or shutil.which("cl.exe")
    if not cl:
        print("msvc-check: cl.exe not found (run inside a VS developer prompt)",
              file=sys.stderr)
        return 2
    files = sources()
    if not files:
        print("msvc-check: no sources found", file=sys.stderr)
        return 2
    inc = os.path.join(ROOT, "include")
    flags = [
        "/nologo", "/std:c11", "/W3", "/Zs",
        "/I" + inc,
        "/I" + os.path.join(ROOT, "tools"),
        "/I" + os.path.join(ROOT, "src"),
        "/I" + os.path.join(ROOT, "tests"),
        "/FI" + os.path.join(inc, "kl_compat.h"),
        "/FI" + os.path.join(inc, "kl_win_paths.h"),
        "/DKL_WIN_NO_MAIN_RENAME",
        "/D_WIN32_WINNT=0x0A00",
        "/DKEPLER_VERSION=\"" + makefile_version() + "\"",
    ]
    failed = []
    for path in files:
        rel = os.path.relpath(path, ROOT)
        r = subprocess.run([cl] + flags + [path], cwd=ROOT,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           text=True, errors="replace")
        if r.returncode != 0:
            failed.append(rel)
            print("FAIL " + rel)
            sys.stdout.write(r.stdout)
    if failed:
        print(f"msvc-check: FAILED ({len(failed)} of {len(files)} files)")
        return 1
    print(f"msvc-check: {len(files)} files OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
