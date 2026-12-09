"""Tiled GEMM for quantized weights.

One block computes a BM x BN output tile: BN tokens against BM weight rows.
Both operands live in shared memory.  Weights are dequantised once per K stage
into shared and reused by all BN columns; the activation tile is loaded once
and reused by all BM rows.  Each thread owns a TM x TN micro-tile, so one FMA
costs 0.5 shared loads instead of one.

Geometry is fixed here; the weight encoding is delegated to a format module
(fmt_q4k.py, fmt_q5k.py, fmt_q6k.py).  A format module only has to emit the
stage that turns its packed rows into 8 floats in shared memory.
"""

import hashlib
import os
import sys

from .ptx import Emitter

# `arch.py` lives one directory up; gen_gemm_tile.py puts it on sys.path, but
# keep the import working when the package is imported from elsewhere.
try:
    from arch import ptx_version
except ImportError:  # pragma: no cover
    sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    from arch import ptx_version

BM = 64          # weight rows per block
BN = 64          # tokens per block
BK = 32          # K values per stage (one 32-value quant chunk)
TM = 4           # rows per thread
TN = 4           # columns per thread
THREADS = 256
# Strides are padded by 2 (not 1) so that two adjacent floats are 8-byte
# aligned: the compute loop then loads two K values with one ld.shared.v2.
WPAD = BK + 2    # even stride, also avoids a fixed bank pattern
XPAD = BN + 2

SMEM_W = BM * WPAD * 4
SMEM_X = BK * XPAD * 4


def emit(fmt, out_path, sm):
    e = Emitter()
    e(f".version {ptx_version(sm)}")
    e(f".target sm_{sm}")
    e(".address_size 64")
    e("")
    e(f"// kepler-llm gemm_tile  fmt={fmt.NAME}  {BM}x{BN}x{BK}")
    e(f"// gen_sha={hashlib.sha256(open(__file__, 'rb').read()).hexdigest()[:16]}")
    e(f".shared .align 16 .b8 xs[{SMEM_W + SMEM_X}];")
    e(".visible .entry gemv(")
    e("    .param .u64 s_ptr,")
    e("    .param .u64 mn_ptr,")
    e("    .param .u64 q_ptr,")
    e("    .param .u64 x_ptr,")
    e("    .param .u64 y_ptr,")
    e("    .param .u32 m,")
    e("    .param .u32 k")
    e(")")
    e("{")
    e("    .reg .u32 %r<64>;")
    e("    .reg .u64 %rd<64>;")
    e("    .reg .f32 %f<128>;")
    e("    .reg .pred %p<8>;")
    e("")
    # thread / block coordinates
    e("    mov.u32 %r0, %ctaid.x;")
    e("    mov.u32 %r1, %tid.x;")
    e("    shr.u32 %r2, %r1, 4;")             # ti: 0..15
    e("    and.b32 %r3, %r1, 15;")            # tj: 0..15
    e("    shl.b32 %r2, %r2, 2;")             # ti*TM
    e(f"    mad.lo.u32 %r4, %r0, {BM}, %r2;")  # row_base = block*BM + ti*TM
    e(f"    mul.lo.u32 %r5, %r3, {TN};")      # col_base
    e("    ld.param.u32 %r6, [m];")
    e("    ld.param.u32 %r7, [k];")
    e("    add.s32 %r24, %r6, -1;")           # clamp limit
    # dequant role: absolute row, local row, 8-weight group
    e("    shr.u32 %r12, %r1, 2;")            # row_local 0..63
    e("    and.b32 %r9, %r1, 3;")             # group 0..3
    e(f"    mad.lo.u32 %r8, %r0, {BM}, %r12;")
    e("    min.u32 %r8, %r8, %r24;")          # keep loads in range
    e("    shr.u32 %r10, %r7, 5;")            # nb = K/32
    e("")
    e("    ld.param.u64 %rd1, [q_ptr];")
    e("    ld.param.u64 %rd2, [s_ptr];")
    e("    ld.param.u64 %rd7, [mn_ptr];")
    e("    ld.param.u64 %rd3, [x_ptr];")
    e("    ld.param.u64 %rd4, [y_ptr];")
    e("    mov.u32 %r20, xs;")
    e(f"    add.u32 %r21, %r20, {SMEM_W};")
    e(f"    mul.lo.u32 %r23, %r12, {WPAD};")
    e("    mad.lo.u32 %r22, %r12, " + str(WPAD * 4) + ", %r20;")
    # shared holds the block's local rows; %r2 is ti*TM (local), while %r4 is
    # the absolute output row used only by the store phase.
    e("    mad.lo.u32 %r40, %r2, " + str(WPAD * 4) + ", %r20;")
    e("    shl.b32 %r23, %r5, 2;")
    e("    add.u32 %r41, %r21, %r23;")             # x tile base for this thread's cols
    e("")
    for i in range(TM):
        for j in range(TN):
            e(f"    mov.f32 %f{i * TN + j}, 0f00000000;")
    e("")
    e("    mov.u32 %r14, 0;")                 # k0
    e("    shr.u32 %r13, %r7, 5;")           # stages
    e("STAGE:")
    e("    bar.sync 0;")
    e("    shr.u32 %r11, %r14, 5;")          # chunk
    e("    mad.lo.u32 %r11, %r8, %r10, %r11;")  # scale index = row*nb + chunk
    fmt.emit_stage(e)
    _emit_x_load(e)
    e("    bar.sync 0;")
    _emit_compute(e)
    e(f"    add.u32 %r14, %r14, {BK};")
    e("    add.s32 %r13, %r13, -1;")
    e("    setp.ne.u32 %p3, %r13, 0;")
    e("    @%p3 bra STAGE;")
    e("    bar.sync 0;")
    _emit_store(e)
    e("    ret;")
    e("}")
    open(out_path, "w").write(e.text())
    return out_path


def _emit_x_load(e):
    """Load BK x BN activations into xt, transposed to [k][col].

    BK*BN/THREADS is 8 for every tile we emit.  The old loop did one
    ld.global followed by its dependent st.shared per iteration, so a stage
    paid eight global-memory latencies in series while the FMA body is much
    shorter.  Issue all eight loads into registers first, then store them:
    one latency instead of eight.
    """
    n = BK * BN // THREADS
    e("    shr.u32 %r27, %r1, 5;")            # col0 = tid / 32
    e("    and.b32 %r28, %r1, 31;")           # kk   = tid % 32 (constant per thread)
    e("    mad.lo.u32 %r29, %r27, %r7, %r14;")  # col0*K + k0
    e("    add.u32 %r29, %r29, %r28;")
    e("    shl.b32 %r29, %r29, 2;")
    e("    cvt.u64.u32 %rd5, %r29;")
    e("    add.s64 %rd5, %rd3, %rd5;")
    e("    mul.wide.u32 %rd6, %r7, 32;")      # 8 columns * K * 4 bytes
    for i in range(n):
        e(f"    ld.global.f32 %f{40 + i}, [%rd5];")
        if i + 1 < n:
            e("    add.s64 %rd5, %rd5, %rd6;")
    e(f"    mad.lo.u32 %r29, %r28, {XPAD}, %r27;")  # shared [k][col]
    e("    shl.b32 %r29, %r29, 2;")
    e("    add.u32 %r29, %r21, %r29;")
    for i in range(n):
        e(f"    st.shared.f32 [%r29+{i * 32}], %f{40 + i};")


def _emit_compute(e):
    """TM x TN micro-tile, two K steps at a time.

    A v2 shared load fetches two adjacent K values for one weight row, and a
    second v2 fetches two adjacent columns for one K value.  Eight loads feed
    32 FMAs, half the shared instructions of the scalar version.  Strides are
    even (WPAD/XPAD = BK/BN + 2) so every v2 address is 8-byte aligned.
    """
    for kb in range(0, BK, 2):
        # weights: %f16..%f23 = w[row i][k = kb + kk]
        for i in range(TM):
            e(f"    ld.shared.v2.f32 {{%f{16 + i * 2}, %f{17 + i * 2}}}, "
              f"[%r40+{i * WPAD * 4 + kb * 4}];")
        # activations: %f24..%f31 = x[k = kb + kk][col j]
        for p in range(TN // 2):
            j = p * 2
            e(f"    ld.shared.v2.f32 {{%f{24 + p * 2}, %f{25 + p * 2}}}, "
              f"[%r41+{kb * XPAD * 4 + j * 4}];")
            e(f"    ld.shared.v2.f32 {{%f{28 + p * 2}, %f{29 + p * 2}}}, "
              f"[%r41+{(kb + 1) * XPAD * 4 + j * 4}];")
        for kk in range(2):
            for i in range(TM):
                for j in range(TN):
                    p, c = j // 2, j % 2
                    acc = i * TN + j
                    e(f"    fma.rn.f32 %f{acc}, %f{16 + i * 2 + kk}, "
                      f"%f{24 + kk * 4 + p * 2 + c}, %f{acc};")


def _emit_store(e):
    for i in range(TM):
        e(f"    add.u32 %r30, %r4, {i};")
        e("    setp.ge.u32 %p2, %r30, %r6;")
        for j in range(TN):
            e(f"    add.u32 %r31, %r5, {j};")
            e("    mad.lo.u32 %r32, %r31, %r6, %r30;")
            e("    shl.b32 %r32, %r32, 2;")
            e("    cvt.u64.u32 %rd6, %r32;")
            e("    add.s64 %rd6, %rd4, %rd6;")
            e(f"    @!%p2 st.global.f32 [%rd6], %f{i * TN + j};")
