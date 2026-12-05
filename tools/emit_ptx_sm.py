"""emit_ptx_sm — (re)generate the full PTX kernel set for any target sm_.

    python3 tools/emit_ptx_sm.py OUTDIR SM [SM ...]

`make kernels` only emits for the local card (plus its default configs). This
tool mirrors the same generator calls for other architectures, e.g.

    python3 tools/emit_ptx_sm.py /tmp/ptx 30 61 63 75 80 89 120

and runs `tools/lint_ptx` over each result, so you learn about a generator that
is not portable to a given ISA before running on that hardware. No GPU of that
architecture is needed: the check is a syntax/instruction scan. Files land in
OUTDIR/sm_<SM>/.

Exit code is non-zero on any lint failure or if a target emits a different
number of kernels than the first one.
"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
K = os.path.join(ROOT, "kernels")
PY = sys.executable

# The same lists the Makefile uses (keep in sync with its defaults).
FMTS = ["q4", "q4k", "q5k", "q6k", "q8"]
CONFIGS = ["1:2", "1:4", "2:2", "2:4", "4:2", "4:4", "4:8", "8:2", "8:4"]
BCONFIGS = ["1:2", "1:4", "2:2", "2:4", "4:2", "4:4", "4:8"]
B4CONFIGS = ["1:2", "1:4", "2:2", "2:4", "4:2", "4:4", "4:8"]
SMB = [3, 4, 5, 6, 7, 8]
SMRW = ["2:32"]
SMFMTS = ["q4k", "q5k", "q6k"]
TILEFMTS = ["q4k", "q5k", "q6k"]


def run(cmd):
    r = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
    if r.returncode:
        raise SystemExit(f"failed: {' '.join(cmd)}\n{r.stderr.strip()[:800]}")


def emit(out, sm):
    os.makedirs(out, exist_ok=True)
    j = lambda *p: os.path.join(out, *p)
    run([PY, os.path.join(K, "gen_ops.py"), j("ops.ptx"), sm])
    for c in CONFIGS:
        r, w = c.split(":")
        for f in FMTS:
            run([PY, os.path.join(K, "gen_gemv.py"), f, r, w,
                 j(f"gemv_{f}_R{r}W{w}.ptx"), sm])
        run([PY, os.path.join(K, "gen_gemv_f32.py"), r, w,
             j(f"gemv_f32_R{r}W{w}.ptx"), sm])
    for c, bs, tag in ((BCONFIGS, 2, "2"), (B4CONFIGS, 4, "4")):
        for rw in c:
            r, w = rw.split(":")
            for f in FMTS:
                run([PY, os.path.join(K, "gen_gemv_b.py"), f, r, w,
                     j(f"gemv_b{tag}_{f}_R{r}W{w}.ptx"), sm, str(bs)])
    for b in SMB:
        for rw in SMRW:
            r, w = rw.split(":")
            for f in SMFMTS:
                run([PY, os.path.join(K, "gen_gemm_smem.py"), f, r, w,
                     j(f"gemv_b{b}_{f}_R{r}W{w}.ptx"), sm, str(b)])
    for f in TILEFMTS:
        run([PY, os.path.join(K, "gen_gemm_tile.py"), f,
             j(f"gemm_tile_{f}.ptx"), sm])


def count(path):
    return sum(1 for ln in open(path) if ln.startswith(".visible .entry"))


def main(argv):
    if len(argv) < 3:
        print("usage: python3 tools/emit_ptx_sm.py OUTDIR SM [SM ...]")
        return 2
    out = os.path.abspath(argv[1])
    bad = 0
    ref = None
    for sm in argv[2:]:
        d = os.path.join(out, f"sm_{sm}")
        emit(d, sm)
        files = sorted(f for f in os.listdir(d) if f.endswith(".ptx"))
        n = sum(count(os.path.join(d, f)) for f in files)
        ver = open(os.path.join(d, "ops.ptx")).readline().strip()
        r = subprocess.run([os.path.join(ROOT, "tools", "lint_ptx"), d],
                           cwd=ROOT, capture_output=True, text=True)
        fails = [ln for ln in (r.stdout + r.stderr).splitlines()
                 if "FAIL" in ln or "failure" in ln.lower()]
        print(f"sm_{sm:>3}: {len(files)} files, {n} kernels, {ver}, "
              f"lint {'OK' if r.returncode == 0 else 'FAIL'}")
        for ln in fails[:10]:
            print("   " + ln.strip())
        if r.returncode:
            bad += 1
        if ref is None:
            ref = n
        elif n != ref:
            print(f"   kernel count {n} differs from the first target ({ref})")
            bad += 1
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
