#!/usr/bin/env python3
"""Q4_K / Q6_K SoA-8 (row-interleaved) PTX kernel generator for Kepler (sm_30).

    gen_k_soa.py <fmt> <mode> <out.ptx> [sm] [B]

fmt : q4k | q6k
mode:
  b1   : single-token GEMV, R=8 W=4
  smem : shared-x batched GEMV, R=2 W=32 (B tokens)
  tile : 64x64 tiled prefill GEMM

Both formats use the Q4_0 SoA-8 row grouping (8 rows per group, 4 row pairs,
256-column chunks) and keep the exact byte size of the row-major GPU upload:

Q4_K, per (row group, 256-col chunk, row pair):
  q  [lane][rr]       u32 : lane = (br<<2)|g, nibble-packed 16B/32 values
  sm [br][rr]         u32 : scale_fp16 | (mn_fp16 << 16) per 32-value block

Q6_K, per (row group, 256-col chunk, row pair):
  q  [lane][rr][2]    u32 : 8 signed bytes for row rr
  s  [grp][rr]        u16 : fp16 scale per 16 values (grp = lane>>1)

Requires K % 256 == 0 and Mp % 8 == 0 (checked in gpu_upload()).
"""
import hashlib
import os
import sys

from arch import ptx_version

FMT  = sys.argv[1]
MODE = sys.argv[2]
OUT  = sys.argv[3]
SM   = sys.argv[4] if len(sys.argv) > 4 else os.environ.get("KLLM_SM", "30")
B_ARG = int(sys.argv[5]) if len(sys.argv) > 5 else 1

if FMT not in ("q4k", "q6k"):
    sys.exit(f"gen_k_soa: unsupported fmt {FMT}")


def prologue(e, title):
    e(f".version {ptx_version(SM)}")
    e(f".target sm_{SM}")
    e(".address_size 64\n")
    e(f"// kepler-llm {title}")
    e(f"// gen_sha={hashlib.sha256(open(__file__, 'rb').read()).hexdigest()[:16]}")


Q4K_NIB = [
    # (mask, magic, sub-float) for nibbles at bit offsets 0,4,8,12
    (0x0000000f, 0x4b000000, "0f4b000000"),
    (0x000000f0, 0x49000000, "0f49000000"),
    (0x00000f00, 0x47000000, "0f47000000"),
    (0x0000f000, 0x45000000, "0f45000000"),
]


def q4k_unpack_u32(eb, qw, xlo, xhi, dot_lo, dot_hi, first=False):
    """Exact unsigned 0..15 nibble unpack into dot = sum(nib * x).

    xlo[0..3] pairs with low nibbles of bytes 0..3; xhi[0..3] with the high
    nibbles (values +16). Uses pure LOP magic-bias unpacking (zero I2F).
    """
    eb(f"    shr.u32 %r44, {qw}, 16;")
    for b in range(4):
        src = qw if b < 2 else "%r44"
        shift = (b & 1) * 8
        lo_mask, lo_magic, lo_sub = Q4K_NIB[(b & 1) * 2]
        hi_mask, hi_magic, hi_sub = Q4K_NIB[(b & 1) * 2 + 1]
        eb(f"    and.b32 %r40, {src}, 0x{lo_mask:08x}; or.b32 %r40, %r40, 0x{lo_magic:08x};")
        eb("    mov.b32 %f32, %r40;")
        eb(f"    sub.f32 %f32, %f32, {lo_sub};")
        eb(f"    and.b32 %r41, {src}, 0x{hi_mask:08x}; or.b32 %r41, %r41, 0x{hi_magic:08x};")
        eb("    mov.b32 %f33, %r41;")
        eb(f"    sub.f32 %f33, %f33, {hi_sub};")
        if b == 0 and first:
            eb(f"    mul.f32 {dot_lo}, %f32, {xlo[b]};")
            eb(f"    mul.f32 {dot_hi}, %f33, {xhi[b]};")
        else:
            eb(f"    fma.rn.f32 {dot_lo}, %f32, {xlo[b]}, {dot_lo};")
            eb(f"    fma.rn.f32 {dot_hi}, %f33, {xhi[b]}, {dot_hi};")
    eb(f"    add.f32 {dot_lo}, {dot_lo}, {dot_hi};")


def q6k_unpack_u32(eb, qw, xbase, dot_lo, dot_hi, first=False, hi=True):
    """Exact signed i8 unpack into dot (4 values per u32)."""
    eb(f"    xor.b32 %r40, {qw}, 0x80808080;")
    eb("    shr.u32 %r41, %r40, 16;")
    for half in range(2):
        src = "%r40" if half == 0 else "%r41"
        lo_x = xbase[2 * half]
        hi_x = xbase[2 * half + 1]
        eb(f"    and.b32 %r42, {src}, 0x000000ff; and.b32 %r43, {src}, 0x0000ff00;")
        eb("    or.b32 %r42, %r42, 0x4b000000; or.b32 %r43, %r43, 0x47000000;")
        eb("    mov.b32 %f32, %r42; mov.b32 %f33, %r43;")
        eb("    sub.f32 %f32, %f32, 0f4b000080; sub.f32 %f33, %f33, 0f47008000;")
        if first and half == 0:
            eb(f"    mul.f32 {dot_lo}, %f32, {lo_x};")
            eb(f"    mul.f32 {dot_hi}, %f33, {hi_x};")
        else:
            eb(f"    fma.rn.f32 {dot_lo}, %f32, {lo_x}, {dot_lo};")
            eb(f"    fma.rn.f32 {dot_hi}, %f33, {hi_x}, {dot_hi};")
    if hi:
        eb(f"    add.f32 {dot_lo}, {dot_lo}, {dot_hi};")


def gen_b1_q4k(out):
    R, W = 8, 4
    L = []
    e = L.append
    prologue(e, f"gemv_q4k_soa8  R={R} W={W}")
    e(".visible .entry gemv(")
    e("    .param .u64 s_ptr, .param .u64 mn_ptr, .param .u64 q_ptr,")
    e("    .param .u64 x_ptr, .param .u64 y_ptr, .param .u32 m, .param .u32 k")
    e(")\n{")
    e("    .reg .u32 %r<64>; .reg .u64 %rd<32>; .reg .f32 %f<128>; .reg .b16 %h<8>; .reg .pred %p<8>;")
    e("    mov.u32 %r1, %ctaid.x; mov.u32 %r2, %tid.x; shr.u32 %r3, %r2, 5;")
    e(f"    mad.lo.u32 %r8, %r1, {W}, %r3;")
    e(f"    mul.lo.u32 %r4, %r8, {R};")
    e("    ld.param.u32 %r5, [m]; ld.param.u32 %r7, [k];")
    e("    setp.ge.u32 %p1, %r4, %r5; @%p1 bra DONE;")
    e("    and.b32 %r6, %r2, 31;")
    e("    shr.u32 %r11, %r6, 2; and.b32 %r10, %r6, 3; shr.u32 %r9, %r7, 8;")
    e("    mul.wide.u32 %rd30, %r9, 1024; mul.wide.u32 %rd31, %r9, 256;")
    e("    ld.param.u64 %rd8, [q_ptr]; cvt.u64.u32 %rd9, %r8; mul.lo.s64 %rd9, %rd9, %rd30;")
    e("    mul.wide.u32 %rd10, %r6, 8; add.s64 %rd8, %rd8, %rd9; add.s64 %rd8, %rd8, %rd10;")
    e("    ld.param.u64 %rd12, [s_ptr]; cvt.u64.u32 %rd13, %r8; mul.lo.s64 %rd13, %rd13, %rd31;")
    e("    mul.wide.u32 %rd15, %r11, 8; add.s64 %rd12, %rd12, %rd13; add.s64 %rd12, %rd12, %rd15;")
    e("    ld.param.u64 %rd20, [x_ptr]; mul.wide.u32 %rd21, %r11, 128; mul.wide.u32 %rd22, %r10, 16;")
    e("    add.s64 %rd20, %rd20, %rd21; add.s64 %rd20, %rd20, %rd22;")
    for r in range(R):
        e(f"    mov.f32 %f{r}, 0f00000000;")

    BODY = []
    eb = BODY.append
    eb("    ld.global.v4.f32 {%f16,%f17,%f18,%f19}, [%rd20];")
    eb("    ld.global.v4.f32 {%f20,%f21,%f22,%f23}, [%rd20+64];")
    eb("    add.f32 %f24, %f16, %f17; add.f32 %f25, %f18, %f19; add.f32 %f24, %f24, %f25;")
    eb("    add.f32 %f25, %f20, %f21; add.f32 %f26, %f22, %f23; add.f32 %f25, %f25, %f26; add.f32 %f24, %f24, %f25;")
    for p in range(4):
        eb(f"    ld.global.v2.u32 {{%r16,%r17}}, [%rd8+{p * 256}];")
        eb(f"    ld.global.v2.u32 {{%r18,%r19}}, [%rd12+{p * 64}];")
        for rr in range(2):
            qw = f"%r{16 + rr}"
            sw = f"%r{18 + rr}"
            row = p * 2 + rr
            eb(f"    mov.b32 {{%h0,%h1}}, {sw};")
            eb("    cvt.f32.f16 %f30, %h0; cvt.f32.f16 %f31, %h1;")
            q4k_unpack_u32(eb, qw, ["%f16", "%f17", "%f18", "%f19"],
                           ["%f20", "%f21", "%f22", "%f23"], "%f36", "%f37", first=True)
            eb(f"    fma.rn.f32 %f{row}, %f30, %f36, %f{row};")
            eb(f"    fma.rn.f32 %f{row}, %f31, %f24, %f{row};")
    eb("    add.s64 %rd8, %rd8, 1024; add.s64 %rd12, %rd12, 256;")
    eb("    add.s64 %rd20, %rd20, 1024; add.u32 %r9, %r9, -1;")

    e("LOOP:\n    setp.ne.u32 %p2, %r9, 0; @!%p2 bra REDUCE;")
    for u in range(2):
        if u:
            e("    setp.eq.u32 %p3, %r9, 0; @%p3 bra REDUCE;")
        L.extend(BODY)
    e("    bra LOOP;\nREDUCE:")
    for r in range(R):
        for off in (16, 8, 4, 2, 1):
            e(f"    mov.b32 %r50, %f{r}; shfl.sync.down.b32 %r51, %r50, {off}, 0x1f, 0xffffffff; mov.b32 %f100, %r51; add.f32 %f{r}, %f{r}, %f100;")
    e("    setp.ne.u32 %p4, %r6, 0; @%p4 bra DONE;")
    e("    ld.param.u64 %rd24, [y_ptr]; mul.wide.u32 %rd25, %r5, 4;")
    for r in range(R):
        e(f"    add.u32 %r52, %r4, {r}; setp.ge.u32 %p5, %r52, %r5; @%p5 bra SKIP{r};")
        e("    mul.wide.u32 %rd26, %r52, 4; add.s64 %rd27, %rd24, %rd26;")
        e(f"    st.global.f32 [%rd27], %f{r};\nSKIP{r}:")
    e("DONE:\n    ret;\n}")
    open(out, "w").write("\n".join(L) + "\n")


def gen_b1_q6k(out):
    R, W = 8, 4
    L = []
    e = L.append
    prologue(e, f"gemv_q6k_soa8  R={R} W={W}")
    e(".visible .entry gemv(")
    e("    .param .u64 s_ptr, .param .u64 mn_ptr, .param .u64 q_ptr,")
    e("    .param .u64 x_ptr, .param .u64 y_ptr, .param .u32 m, .param .u32 k")
    e(")\n{")
    e("    .reg .u32 %r<64>; .reg .u64 %rd<32>; .reg .f32 %f<128>; .reg .b16 %h<8>; .reg .pred %p<8>;")
    e("    mov.u32 %r1, %ctaid.x; mov.u32 %r2, %tid.x; shr.u32 %r3, %r2, 5;")
    e(f"    mad.lo.u32 %r8, %r1, {W}, %r3;")
    e(f"    mul.lo.u32 %r4, %r8, {R};")
    e("    ld.param.u32 %r5, [m]; ld.param.u32 %r7, [k];")
    e("    setp.ge.u32 %p1, %r4, %r5; @%p1 bra DONE;")
    e("    and.b32 %r6, %r2, 31; shr.u32 %r11, %r6, 1;")   # scale group 0..15
    e("    shr.u32 %r9, %r7, 8;")                         # nc = K/256
    e("    mul.wide.u32 %rd30, %r9, 2048; mul.wide.u32 %rd31, %r9, 256;")
    e("    ld.param.u64 %rd8, [q_ptr]; cvt.u64.u32 %rd9, %r8; mul.lo.s64 %rd9, %rd9, %rd30;")
    e("    mul.wide.u32 %rd10, %r6, 16; add.s64 %rd8, %rd8, %rd9; add.s64 %rd8, %rd8, %rd10;")
    e("    ld.param.u64 %rd12, [s_ptr]; cvt.u64.u32 %rd13, %r8; mul.lo.s64 %rd13, %rd13, %rd31;")
    e("    mul.wide.u32 %rd15, %r11, 4; add.s64 %rd12, %rd12, %rd13; add.s64 %rd12, %rd12, %rd15;")
    e("    ld.param.u64 %rd20, [x_ptr]; mul.wide.u32 %rd21, %r6, 32;")
    e("    add.s64 %rd20, %rd20, %rd21;")
    for r in range(R):
        e(f"    mov.f32 %f{r}, 0f00000000;")

    BODY = []
    eb = BODY.append
    eb("    ld.global.v4.f32 {%f16,%f17,%f18,%f19}, [%rd20];")
    eb("    ld.global.v4.f32 {%f20,%f21,%f22,%f23}, [%rd20+16];")
    for p in range(4):
        eb(f"    ld.global.v4.u32 {{%r16,%r17,%r18,%r19}}, [%rd8+{p * 512}];")
        eb(f"    ld.global.u32 %r24, [%rd12+{p * 64}];")
        eb("    mov.b32 {%h0,%h1}, %r24; cvt.f32.f16 %f30, %h0; cvt.f32.f16 %f31, %h1;")
        for rr in range(2):
            row = p * 2 + rr
            w0 = f"%r{16 + rr * 2}"
            w1 = f"%r{17 + rr * 2}"
            sc = "%f30" if rr == 0 else "%f31"
            q6k_unpack_u32(eb, w0, ["%f16", "%f17", "%f18", "%f19"], "%f36", "%f37", first=True, hi=False)
            q6k_unpack_u32(eb, w1, ["%f20", "%f21", "%f22", "%f23"], "%f36", "%f37", first=False, hi=True)
            eb(f"    fma.rn.f32 %f{row}, {sc}, %f36, %f{row};")
    eb("    add.s64 %rd8, %rd8, 2048; add.s64 %rd12, %rd12, 256;")
    eb("    add.s64 %rd20, %rd20, 1024; add.u32 %r9, %r9, -1;")

    e("LOOP:\n    setp.ne.u32 %p2, %r9, 0; @!%p2 bra REDUCE;")
    for u in range(2):
        if u:
            e("    setp.eq.u32 %p3, %r9, 0; @%p3 bra REDUCE;")
        L.extend(BODY)
    e("    bra LOOP;\nREDUCE:")
    for r in range(R):
        for off in (16, 8, 4, 2, 1):
            e(f"    mov.b32 %r50, %f{r}; shfl.sync.down.b32 %r51, %r50, {off}, 0x1f, 0xffffffff; mov.b32 %f100, %r51; add.f32 %f{r}, %f{r}, %f100;")
    e("    setp.ne.u32 %p4, %r6, 0; @%p4 bra DONE;")
    e("    ld.param.u64 %rd24, [y_ptr]; mul.wide.u32 %rd25, %r5, 4;")
    for r in range(R):
        e(f"    add.u32 %r52, %r4, {r}; setp.ge.u32 %p5, %r52, %r5; @%p5 bra SKIP{r};")
        e("    mul.wide.u32 %rd26, %r52, 4; add.s64 %rd27, %rd24, %rd26;")
        e(f"    st.global.f32 [%rd27], %f{r};\nSKIP{r}:")
    e("DONE:\n    ret;\n}")
    open(out, "w").write("\n".join(L) + "\n")


def gen_smem_q4k(out, B):
    """Shared-memory batched GEMV for B=2..8 on Q4_K SoA-8: R=2 W=32."""
    R, W = 2, 32
    VAL, NVL, BLOCKDIM = 256, 8, W * 32
    SMEM = NVL * B * 32 * 4
    RD = lambda r, b: f"%f{16 + r * B + b}"
    ACC0 = lambda b: f"%f{0 + b}"
    ACC1 = lambda b: f"%f{64 + b}"
    SX = lambda b: f"%f{48 + b}"
    L = []
    e = L.append
    prologue(e, f"gemm_smem_q4k_soa8  B={B} R={R} W={W}")
    e(f".shared .align 4 .b8 xs[{SMEM}];")
    e(".visible .entry gemv(")
    e("    .param .u64 s_ptr, .param .u64 mn_ptr, .param .u64 q_ptr,")
    e("    .param .u64 x_ptr, .param .u64 y_ptr, .param .u32 m, .param .u32 k")
    e(")\n{")
    e("    .reg .u32 %r<64>; .reg .u64 %rd<32>; .reg .f32 %f<128>; .reg .b16 %h<8>; .reg .pred %p<8>;")
    e("    mov.u32 %r1, %ctaid.x; mov.u32 %r2, %tid.x; shr.u32 %r3, %r2, 5;")
    e(f"    mad.lo.u32 %r8, %r1, {W}, %r3;")
    e(f"    mul.lo.u32 %r4, %r8, {R};")
    e("    ld.param.u32 %r5, [m]; ld.param.u32 %r7, [k];")
    e("    shr.u32 %r9, %r7, 8; and.b32 %r6, %r2, 31; shr.u32 %r11, %r6, 2;")
    e("    shr.u32 %r14, %r5, 1; add.s32 %r14, %r14, -1; min.u32 %r15, %r8, %r14;")
    e("    shr.u32 %r16, %r15, 2; and.b32 %r17, %r15, 3;")
    e("    mul.wide.u32 %rd30, %r9, 1024; mul.wide.u32 %rd31, %r9, 256;")
    e("    ld.param.u64 %rd8, [q_ptr]; cvt.u64.u32 %rd9, %r16; mul.lo.s64 %rd9, %rd9, %rd30;")
    e("    mul.wide.u32 %rd10, %r17, 256; mul.wide.u32 %rd11, %r6, 8;")
    e("    add.s64 %rd8, %rd8, %rd9; add.s64 %rd8, %rd8, %rd10; add.s64 %rd8, %rd8, %rd11;")
    e("    ld.param.u64 %rd14, [s_ptr]; cvt.u64.u32 %rd15, %r16; mul.lo.s64 %rd15, %rd15, %rd31;")
    e("    mul.wide.u32 %rd16, %r17, 64; mul.wide.u32 %rd17, %r11, 8;")
    e("    add.s64 %rd14, %rd14, %rd15; add.s64 %rd14, %rd14, %rd16; add.s64 %rd14, %rd14, %rd17;")
    e("    ld.param.u64 %rd20, [x_ptr]; mov.u32 %r20, xs; mov.u32 %r45, 0;")
    for r in range(R):
        for b in range(B):
            e(f"    mov.f32 {RD(r, b)}, 0f00000000;")

    e("\nCHUNK:")
    e("    bar.sync 0;")
    e(f"    mov.u32 %r30, %r2; mov.u32 %r46, {B * VAL};")
    e("STLOOP:")
    e("    setp.ge.u32 %p1, %r30, %r46; @%p1 bra STDONE;")
    e("    shr.u32 %r31, %r30, 8; and.b32 %r32, %r30, 255;")
    e("    shr.u32 %r33, %r32, 5; and.b32 %r34, %r32, 31;")
    e("    setp.lt.u32 %p2, %r34, 16; shr.u32 %r35, %r34, 2; and.b32 %r36, %r34, 3;")
    e("    @%p2 bra ST_HAVE;")
    e("    sub.u32 %r37, %r34, 16; shr.u32 %r35, %r37, 2; and.b32 %r36, %r37, 3; add.u32 %r36, %r36, 4;")
    e("ST_HAVE:")
    e("    shl.b32 %r38, %r33, 2; add.u32 %r38, %r38, %r35;")
    e(f"    mul.lo.u32 %r39, %r36, {B}; add.u32 %r39, %r39, %r31; shl.b32 %r39, %r39, 5;")
    e("    add.u32 %r39, %r39, %r38; shl.b32 %r39, %r39, 2; add.u32 %r39, %r39, %r20;")
    e("    mul.lo.u32 %r40, %r31, %r7; add.u32 %r40, %r40, %r45; add.u32 %r40, %r40, %r32;")
    e("    shl.b32 %r40, %r40, 2; cvt.u64.u32 %rd21, %r40; add.s64 %rd22, %rd20, %rd21;")
    e("    ld.global.f32 %f127, [%rd22]; st.shared.f32 [%r39], %f127;")
    e(f"    add.u32 %r30, %r30, {BLOCKDIM}; bra STLOOP;")
    e("STDONE:")
    e("    ld.global.v2.u32 {%r22,%r23}, [%rd8];")
    e("    ld.global.v2.u32 {%r26,%r27}, [%rd14];")
    e("    bar.sync 0;")
    e("    mad.lo.u32 %r39, %r6, 4, %r20;")
    e("    mov.b32 {%h0,%h1}, %r26; cvt.f32.f16 %f108, %h0; cvt.f32.f16 %f109, %h1;")
    e("    mov.b32 {%h0,%h1}, %r27; cvt.f32.f16 %f110, %h0; cvt.f32.f16 %f111, %h1;")
    for b in range(B):
        e(f"    ld.shared.f32 %f127, [%r39+{b * 128}]; mov.f32 {SX(b)}, %f127;")
        for c in range(1, 8):
            e(f"    ld.shared.f32 %f127, [%r39+{(c * B + b) * 128}]; add.f32 {SX(b)}, {SX(b)}, %f127;")
    for b4 in range(4):
        e(f"    bfe.u32 %r42, %r22, {8 * b4}, 4; cvt.rn.f32.u32 %f125, %r42;")
        e(f"    bfe.u32 %r42, %r22, {8 * b4 + 4}, 4; cvt.rn.f32.u32 %f126, %r42;")
        e(f"    bfe.u32 %r42, %r23, {8 * b4}, 4; cvt.rn.f32.u32 %f124, %r42;")
        e(f"    bfe.u32 %r42, %r23, {8 * b4 + 4}, 4; cvt.rn.f32.u32 %f123, %r42;")
        for b in range(B):
            e(f"    ld.shared.f32 %f127, [%r39+{(b4 * B + b) * 128}];")
            if b4 == 0:
                e(f"    mul.f32 {ACC0(b)}, %f125, %f127; mul.f32 {ACC1(b)}, %f124, %f127;")
            else:
                e(f"    fma.rn.f32 {ACC0(b)}, %f125, %f127, {ACC0(b)}; fma.rn.f32 {ACC1(b)}, %f124, %f127, {ACC1(b)};")
            e(f"    ld.shared.f32 %f127, [%r39+{((4 + b4) * B + b) * 128}];")
            e(f"    fma.rn.f32 {ACC0(b)}, %f126, %f127, {ACC0(b)}; fma.rn.f32 {ACC1(b)}, %f123, %f127, {ACC1(b)};")
    for b in range(B):
        e(f"    fma.rn.f32 {RD(0, b)}, %f108, {ACC0(b)}, {RD(0, b)}; fma.rn.f32 {RD(0, b)}, %f109, {SX(b)}, {RD(0, b)};")
        e(f"    fma.rn.f32 {RD(1, b)}, %f110, {ACC1(b)}, {RD(1, b)}; fma.rn.f32 {RD(1, b)}, %f111, {SX(b)}, {RD(1, b)};")
    e("    add.s64 %rd8, %rd8, 1024; add.s64 %rd14, %rd14, 256;")
    e("    add.u32 %r45, %r45, 256; add.u32 %r9, %r9, -1;")
    e("    setp.ne.u32 %p3, %r9, 0; @%p3 bra CHUNK;")
    e("    bar.sync 0;\n")
    for r in range(R):
        for b in range(B):
            for off in (16, 8, 4, 2, 1):
                e(f"    mov.b32 %r50, {RD(r, b)}; shfl.sync.down.b32 %r51, %r50, {off}, 0x1f, 0xffffffff; mov.b32 %f127, %r51; add.f32 {RD(r, b)}, {RD(r, b)}, %f127;")
    e("    setp.ne.u32 %p4, %r6, 0; @%p4 bra DONE;")
    e("    ld.param.u64 %rd24, [y_ptr]; mul.wide.u32 %rd25, %r5, 4;")
    for r in range(R):
        e(f"    add.u32 %r52, %r4, {r}; setp.ge.u32 %p5, %r52, %r5; @%p5 bra SKIP{r};")
        e("    mul.wide.u32 %rd26, %r52, 4;")
        for b in range(B):
            e(f"    mul.lo.s64 %rd27, %rd25, {b}; add.s64 %rd27, %rd27, %rd26; add.s64 %rd27, %rd27, %rd24;")
            e(f"    st.global.f32 [%rd27], {RD(r, b)};")
        e(f"SKIP{r}:")
    e("DONE:\n    ret;\n}")
    open(out, "w").write("\n".join(L) + "\n")


def gen_smem_q6k(out, B):
    """Shared-memory batched GEMV for B=2..8 on Q6_K SoA-8: R=2 W=32."""
    R, W = 2, 32
    BLOCKDIM = W * 32
    SMEM = B * 256 * 4
    RD = lambda r, b: f"%f{16 + r * B + b}"
    ACC0 = lambda b: f"%f{0 + b}"
    ACC1 = lambda b: f"%f{64 + b}"
    L = []
    e = L.append
    prologue(e, f"gemm_smem_q6k_soa8  B={B} R={R} W={W}")
    e(f".shared .align 4 .b8 xs[{SMEM}];")
    e(".visible .entry gemv(")
    e("    .param .u64 s_ptr, .param .u64 mn_ptr, .param .u64 q_ptr,")
    e("    .param .u64 x_ptr, .param .u64 y_ptr, .param .u32 m, .param .u32 k")
    e(")\n{")
    e("    .reg .u32 %r<64>; .reg .u64 %rd<32>; .reg .f32 %f<128>; .reg .b16 %h<8>; .reg .pred %p<8>;")
    e("    mov.u32 %r1, %ctaid.x; mov.u32 %r2, %tid.x; shr.u32 %r3, %r2, 5;")
    e(f"    mad.lo.u32 %r8, %r1, {W}, %r3;")
    e(f"    mul.lo.u32 %r4, %r8, {R};")
    e("    ld.param.u32 %r5, [m]; ld.param.u32 %r7, [k];")
    e("    shr.u32 %r9, %r7, 8; and.b32 %r6, %r2, 31; shr.u32 %r11, %r6, 1;")
    e("    shr.u32 %r14, %r5, 1; add.s32 %r14, %r14, -1; min.u32 %r15, %r8, %r14;")
    e("    shr.u32 %r16, %r15, 2; and.b32 %r17, %r15, 3;")
    e("    mul.wide.u32 %rd30, %r9, 2048; mul.wide.u32 %rd31, %r9, 256;")
    e("    ld.param.u64 %rd8, [q_ptr]; cvt.u64.u32 %rd9, %r16; mul.lo.s64 %rd9, %rd9, %rd30;")
    e("    mul.wide.u32 %rd10, %r17, 512; mul.wide.u32 %rd11, %r6, 16;")
    e("    add.s64 %rd8, %rd8, %rd9; add.s64 %rd8, %rd8, %rd10; add.s64 %rd8, %rd8, %rd11;")
    e("    ld.param.u64 %rd14, [s_ptr]; cvt.u64.u32 %rd15, %r16; mul.lo.s64 %rd15, %rd15, %rd31;")
    e("    mul.wide.u32 %rd16, %r17, 64; mul.wide.u32 %rd17, %r11, 4;")
    e("    add.s64 %rd14, %rd14, %rd15; add.s64 %rd14, %rd14, %rd16; add.s64 %rd14, %rd14, %rd17;")
    e("    ld.param.u64 %rd20, [x_ptr]; mov.u32 %r20, xs; mov.u32 %r45, 0;")
    for r in range(R):
        for b in range(B):
            e(f"    mov.f32 {RD(r, b)}, 0f00000000;")

    e("\nCHUNK:")
    e("    bar.sync 0;")
    e(f"    mov.u32 %r30, %r2; mov.u32 %r46, {B * 256};")
    e("STLOOP:")
    e("    setp.ge.u32 %p1, %r30, %r46; @%p1 bra STDONE;")
    e("    shr.u32 %r31, %r30, 8; and.b32 %r32, %r30, 255;")
    e("    shr.u32 %r38, %r32, 3; and.b32 %r33, %r32, 7;")
    e("    shl.b32 %r39, %r33, 5; shl.b32 %r34, %r31, 8; add.u32 %r39, %r39, %r34;")
    e("    add.u32 %r39, %r39, %r38; shl.b32 %r39, %r39, 2; add.u32 %r39, %r39, %r20;")
    e("    mul.lo.u32 %r40, %r31, %r7; add.u32 %r40, %r40, %r45; add.u32 %r40, %r40, %r32;")
    e("    shl.b32 %r40, %r40, 2; cvt.u64.u32 %rd21, %r40; add.s64 %rd22, %rd20, %rd21;")
    e("    ld.global.f32 %f127, [%rd22]; st.shared.f32 [%r39], %f127;")
    e(f"    add.u32 %r30, %r30, {BLOCKDIM}; bra STLOOP;")
    e("STDONE:")
    e("    ld.global.v4.u32 {%r22,%r23,%r24,%r25}, [%rd8];")
    e("    ld.global.u32 %r26, [%rd14];")
    e("    bar.sync 0;")
    e("    mad.lo.u32 %r39, %r6, 4, %r20;")
    e("    mov.b32 {%h0,%h1}, %r26; cvt.f32.f16 %f108, %h0; cvt.f32.f16 %f109, %h1;")
    for k in range(8):
        pos = (k % 4) * 8
        # row0 words are r22 (bytes 0..3) and r23 (bytes 4..7)
        src0 = "%r22" if k < 4 else "%r23"
        src1 = "%r24" if k < 4 else "%r25"
        e(f"    bfe.s32 %r42, {src0}, {pos}, 8; cvt.rn.f32.s32 %f{112 + k}, %r42;")
        e(f"    bfe.s32 %r42, {src1}, {pos}, 8; cvt.rn.f32.s32 %f{100 + k}, %r42;")
    for b in range(B):
        for i in range(8):
            e(f"    ld.shared.f32 %f127, [%r39+{(b * 8 + i) * 128}];")
            if i == 0:
                e(f"    mul.f32 {ACC0(b)}, %f{112 + i}, %f127; mul.f32 {ACC1(b)}, %f{100 + i}, %f127;")
            else:
                e(f"    fma.rn.f32 {ACC0(b)}, %f{112 + i}, %f127, {ACC0(b)}; fma.rn.f32 {ACC1(b)}, %f{100 + i}, %f127, {ACC1(b)};")
    for b in range(B):
        e(f"    fma.rn.f32 {RD(0, b)}, %f108, {ACC0(b)}, {RD(0, b)};")
        e(f"    fma.rn.f32 {RD(1, b)}, %f109, {ACC1(b)}, {RD(1, b)};")
    e("    add.s64 %rd8, %rd8, 2048; add.s64 %rd14, %rd14, 256;")
    e("    add.u32 %r45, %r45, 256; add.u32 %r9, %r9, -1;")
    e("    setp.ne.u32 %p3, %r9, 0; @%p3 bra CHUNK;")
    e("    bar.sync 0;\n")
    for r in range(R):
        for b in range(B):
            for off in (16, 8, 4, 2, 1):
                e(f"    mov.b32 %r50, {RD(r, b)}; shfl.sync.down.b32 %r51, %r50, {off}, 0x1f, 0xffffffff; mov.b32 %f127, %r51; add.f32 {RD(r, b)}, {RD(r, b)}, %f127;")
    e("    setp.ne.u32 %p4, %r6, 0; @%p4 bra DONE;")
    e("    ld.param.u64 %rd24, [y_ptr]; mul.wide.u32 %rd25, %r5, 4;")
    for r in range(R):
        e(f"    add.u32 %r52, %r4, {r}; setp.ge.u32 %p5, %r52, %r5; @%p5 bra SKIP{r};")
        e("    mul.wide.u32 %rd26, %r52, 4;")
        for b in range(B):
            e(f"    mul.lo.s64 %rd27, %rd25, {b}; add.s64 %rd27, %rd27, %rd26; add.s64 %rd27, %rd27, %rd24;")
            e(f"    st.global.f32 [%rd27], {RD(r, b)};")
        e(f"SKIP{r}:")
    e("DONE:\n    ret;\n}")
    open(out, "w").write("\n".join(L) + "\n")


def gen_tile_q4k(out):
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from gemm_tile import kernel as kmod
    from gemm_tile.ptx import decode_half

    class FmtQ4KSoA8:
        NAME = "q4k_soa8"
        HAS_MIN = True

        @staticmethod
        def emit_global(e):
            e("    shr.u32 %r30, %r10, 3;")          # nc
            e("    shr.u32 %r32, %r8, 3;")           # rg
            e("    shr.u32 %r33, %r14, 8;")          # c
            e("    mad.lo.u32 %r30, %r32, %r30, %r33;")
            e("    shr.u32 %r32, %r8, 1; and.b32 %r32, %r32, 3;")  # pair
            e("    shl.b32 %r30, %r30, 2; or.b32 %r30, %r30, %r32;")  # idx_pair
            e("    shr.u32 %r33, %r14, 5; and.b32 %r33, %r33, 7;")  # br
            e("    shl.b32 %r32, %r33, 2; or.b32 %r32, %r32, %r9;")  # lane
            e("    and.b32 %r35, %r8, 1;")           # rr
            # q off = idx_pair*256 + lane*8 + rr*4
            e("    cvt.u64.u32 %rd5, %r30; shl.b64 %rd5, %rd5, 8;")
            e("    shl.b32 %r32, %r32, 3; shl.b32 %r34, %r35, 2;")
            e("    add.u32 %r32, %r32, %r34; cvt.u64.u32 %rd6, %r32;")
            e("    add.s64 %rd5, %rd5, %rd6; add.s64 %rd5, %rd1, %rd5;")
            e("    ld.global.u32 %r31, [%rd5];")
            # sm off = idx_pair*64 + br*8 + rr*4
            e("    cvt.u64.u32 %rd6, %r30; shl.b64 %rd6, %rd6, 6;")
            e("    shl.b32 %r33, %r33, 3; shl.b32 %r35, %r35, 2;")
            e("    add.u32 %r33, %r33, %r35; cvt.u64.u32 %rd5, %r33;")
            e("    add.s64 %rd6, %rd6, %rd5; add.s64 %rd6, %rd2, %rd6;")
            e("    ld.global.u32 %r33, [%rd6];")

        @staticmethod
        def _decode(e):
            e("    and.b32 %r34, %r33, 0xffff;")
            decode_half(e, "%r34", "%f52", {"h": "%h0"})
            e("    shr.u32 %r34, %r33, 16;")
            decode_half(e, "%r34", "%f53", {"h": "%h1"})

        @staticmethod
        def emit_store_lo(e):
            FmtQ4KSoA8._decode(e)
            for i in range(4):
                if i == 0:
                    e("    and.b32 %r35, %r31, 0xf;")
                else:
                    e(f"    shr.u32 %r35, %r31, {8 * i};")
                    e("    and.b32 %r35, %r35, 0xf;")
                e("    or.b32 %r35, %r35, 0x4b000000;")
                e(f"    mov.b32 %f{40 + i}, %r35;")
                e(f"    sub.f32 %f{40 + i}, %f{40 + i}, 0f4b000000;")
                e(f"    fma.rn.f32 %f{40 + i}, %f{40 + i}, %f52, %f53;")
            e("    st.shared.v4.f32 [%r36], {%f40, %f41, %f42, %f43};")

        @staticmethod
        def emit_store_hi(e):
            for i in range(4):
                e(f"    shr.u32 %r35, %r31, {8 * i + 4};")
                e("    and.b32 %r35, %r35, 0xf;")
                e("    or.b32 %r35, %r35, 0x4b000000;")
                e(f"    mov.b32 %f{40 + i}, %r35;")
                e(f"    sub.f32 %f{40 + i}, %f{40 + i}, 0f4b000000;")
                e(f"    fma.rn.f32 %f{40 + i}, %f{40 + i}, %f52, %f53;")
            e("    st.shared.v4.f32 [%r36], {%f40, %f41, %f42, %f43};")

    kmod.emit(FmtQ4KSoA8, out, SM)


def gen_tile_q6k(out):
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from gemm_tile import kernel as kmod
    from gemm_tile.ptx import decode_half

    class FmtQ6KSoA8:
        NAME = "q6k_soa8"
        HAS_MIN = False

        @staticmethod
        def emit_global(e):
            e("    shr.u32 %r30, %r10, 3;")          # nc
            e("    shr.u32 %r32, %r8, 3;")           # rg
            e("    shr.u32 %r33, %r14, 8;")          # c
            e("    mad.lo.u32 %r30, %r32, %r30, %r33;")
            e("    shr.u32 %r32, %r8, 1; and.b32 %r32, %r32, 3;")
            e("    shl.b32 %r30, %r30, 2; or.b32 %r30, %r30, %r32;")  # idx_pair
            e("    shr.u32 %r33, %r14, 5; and.b32 %r33, %r33, 7;")  # br
            e("    shl.b32 %r32, %r33, 2; or.b32 %r32, %r32, %r9;")  # lane
            e("    and.b32 %r35, %r8, 1;")           # rr
            # q off = idx_pair*512 + lane*16 + rr*8
            e("    shl.b32 %r33, %r32, 4; shl.b32 %r34, %r35, 3;")
            e("    add.u32 %r33, %r33, %r34;")
            e("    cvt.u64.u32 %rd5, %r30; shl.b64 %rd5, %rd5, 9;")
            e("    cvt.u64.u32 %rd6, %r33; add.s64 %rd5, %rd5, %rd6; add.s64 %rd5, %rd1, %rd5;")
            e("    ld.global.v2.u32 {%r38,%r39}, [%rd5];")
            # scale off = idx_pair*64 + grp*4 + rr*2, grp = lane>>1
            e("    shr.u32 %r37, %r32, 1; shl.b32 %r37, %r37, 2;")
            e("    shl.b32 %r35, %r35, 1; add.u32 %r37, %r37, %r35;")
            e("    cvt.u64.u32 %rd6, %r30; shl.b64 %rd6, %rd6, 6;")
            e("    cvt.u64.u32 %rd5, %r37; add.s64 %rd6, %rd6, %rd5; add.s64 %rd6, %rd2, %rd6;")
            e("    ld.global.u16 %r34, [%rd6];")
            # smem write base for Q6_K: group within BK_S=16 half
            e("    and.b32 %r36, %r9, 1; shl.b32 %r36, %r36, 5; add.u32 %r36, %r22, %r36;")

        @staticmethod
        def _unpack(e, pred):
            decode_half(e, "%r34", "%f52", {"h": "%h0"})
            for half_off, src in [(0, "%r38"), (16, "%r39")]:
                for i in range(4):
                    sh = 8 * i
                    if sh:
                        e(f"    shr.u32 %r35, {src}, {sh};")
                        e("    and.b32 %r35, %r35, 0xff;")
                    else:
                        e(f"    and.b32 %r35, {src}, 0xff;")
                    e("    xor.b32 %r35, %r35, 0x80;")
                    e("    or.b32 %r35, %r35, 0x4b000000;")
                    e(f"    mov.b32 %f{40 + i}, %r35;")
                    e(f"    sub.f32 %f{40 + i}, %f{40 + i}, 0f4b000000;")
                    e(f"    sub.f32 %f{40 + i}, %f{40 + i}, 0f43000000;")
                    e(f"    mul.f32 %f{40 + i}, %f{40 + i}, %f52;")
                e(f"    @{pred} st.shared.v4.f32 [%r36+{half_off}], {{%f40, %f41, %f42, %f43}};")

        @staticmethod
        def emit_store_lo(e):
            FmtQ6KSoA8._unpack(e, "%p5")

        @staticmethod
        def emit_store_hi(e):
            FmtQ6KSoA8._unpack(e, "%p6")

    kmod.emit(FmtQ6KSoA8, out, SM)


if __name__ == "__main__":
    if MODE == "b1":
        (gen_b1_q4k if FMT == "q4k" else gen_b1_q6k)(OUT)
    elif MODE == "smem":
        (gen_smem_q4k if FMT == "q4k" else gen_smem_q6k)(OUT, B_ARG)
    elif MODE == "tile":
        (gen_tile_q4k if FMT == "q4k" else gen_tile_q6k)(OUT)
    else:
        sys.exit(f"gen_k_soa: unsupported mode {MODE}")
    print(f"wrote {OUT}  fmt={FMT} mode={MODE} sm_{SM} B={B_ARG}")
