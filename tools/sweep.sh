#!/bin/sh
# sweep.sh — generate -> stamp-check -> lint -> correctness matrix -> benchmark.
# Acceptance gate: no throughput number is trusted unless every (fmt,R,W)
# combination was freshly generated, JIT-assembled and matched the CPU reference.
set -e
cd "$(dirname "$0")/.."

COMBOS="${COMBOS:-2:4 4:4}"
MODEL="${MODEL:-$HOME/models/Qwen3.5-0.8B-MTP-Q4_K_M.gguf}"
MODEL_Q4="${MODEL_Q4:-$HOME/models/qwen3-0.6b-q4_0p.gguf}"
export COMBOS

echo "== 1. generate kernels (wiping stale artifacts first)"
rm -f kernels/*.ptx
make -s kernels CONFIGS="$COMBOS"

echo "== 2. stamp check (every PTX must come from the current generator)"
SHA=$(sha256sum kernels/gen_gemv.py | cut -c1-16)
for f in kernels/gemv_*.ptx; do
    grep -q "gen_sha=$SHA" "$f" || { echo "  STALE $f (generator sha mismatch)"; exit 1; }
done
SHA_OPS=$(sha256sum kernels/gen_ops.py | cut -c1-16)
grep -q "gen_sha=$SHA_OPS" kernels/ops.ptx || { echo "  STALE kernels/ops.ptx"; exit 1; }
echo "  all kernels stamped (gemv=$SHA ops=$SHA_OPS)"

echo "== 3. lint every emitted PTX (driver JIT must accept it)"
make -s tools/lint_ptx
./tools/lint_ptx kernels

echo "== 4. correctness matrix (CPU reference, every fmt x R x W)"
make -s tests/test_matrix
./tests/test_matrix "$MODEL" "$MODEL_Q4"
