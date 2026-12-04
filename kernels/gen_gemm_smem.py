#!/usr/bin/env python3
"""Shared-memory batched GEMV for q4k / q5k / q6k.

The register-batched kernel keeps B x-values and R*B accumulators per lane.
This card's driver caps every kernel at 63 registers, so B>3 only adds spills.
Here x lives in shared memory: the B*VAL values of the current K-chunk are
staged once per block, and each FMA reads its operand with ld.shared.  Only
the accumulators still scale with B, which is what lets B=4..8 fit.

The tile is stored as [j][b][lane] so that, for fixed j and b, the 32 lanes
read 32 consecutive floats: conflict-free scalar loads.

Usage: gen_gemm_smem.py <fmt> <R> <W> <out.ptx> <sm> <B>
"""
import hashlib
import os
import sys

FMT = sys.argv[1]
R = int(sys.argv[2])
W = int(sys.argv[3])
OUT = sys.argv[4]
SM = sys.argv[5] if len(sys.argv) > 5 else os.environ.get("KLLM_SM", "30")
B = int(sys.argv[6]) if len(sys.argv) > 6 else 6

if FMT == "q4k":
    NIB, SGN, HM, SSC = True, False, True, 4
elif FMT == "q5k":
    NIB, SGN, HM, SSC = False, False, True, 4
elif FMT == "q6k":
    NIB, SGN, HM, SSC = False, True, False, 2
else:
    sys.exit("gen_gemm_smem: unsupported format " + FMT)

VAL = 256 if NIB else 128
SHT = 8 if NIB else 7
NVL = 8 if NIB else 4
NB = 8 if (NIB or FMT == "q6k") else 4
BLOCKDIM = W * 32
SMEM = NVL * B * 32 * 4
if NIB:
    GS, GMASK, GLPG = 5, 31, 4      # special two-half mapping below
elif FMT == "q5k":
    GS, GMASK, GLPG = 5, 31, 8
else:
    GS, GMASK, GLPG = 4, 15, 4

ACC = lambda r, b: f"%f{0 + r * B + b}"
RD = lambda r, b: f"%f{32 + r * B + b}"
XS = lambda b: f"%f{64 + b}"
FSC, FMN = "%f110", "%f111"
T0, T1 = "%f120", "%f121"
TX = "%f122"
TW0, TW1 = "%f125", "%f126"

L = []
e = L.append
_lh = [0]


def decode_half(fdst):
    """fp16 in %r53 -> f32 in fdst; clobbers r54..r59, T0/T1."""
    _lh[0] += 1
    sub, done = f"LSUB{_lh[0]}", f"LDONE{_lh[0]}"
    e("    and.b32 %r54, %r53, 0x7fff;")
    e("    setp.lt.u32 %p6, %r54, 0x400;")
    e(f"    @%p6 bra {sub};")
    e("    add.s32 %r57, %r54, 0x1c000;")
    e("    shl.b32 %r57, %r57, 13;")
    e("    and.b32 %r59, %r53, 0x8000;")
    e("    shl.b32 %r59, %r59, 16;")
    e("    or.b32 %r57, %r57, %r59;")
    e(f"    mov.b32 {fdst}, %r57;")
    e(f"    bra {done};")
    e(f"{sub}:")
    e("    and.b32 %r56, %r54, 0x3ff;")
    e(f"    cvt.rn.f32.u32 {T0}, %r56;")
    e(f"    mul.f32 {T0}, {T0}, 0f33800000;")
    e("    and.b32 %r55, %r53, 0x8000;")
    e("    setp.ne.u32 %p7, %r55, 0;")
    e(f"    neg.f32 {T1}, {T0};")
    e(f"    @%p7 mov.f32 {T0}, {T1};")
    e(f"    mov.f32 {fdst}, {T0};")
    e(f"{done}:")


e(".version 6.0")
e(f".target sm_{SM}")
e(".address_size 64")
e("")
e(f"// kepler-llm gemm_smem  fmt={FMT}  B={B}  R={R}  W={W}")
e(f"// gen_sha={hashlib.sha256(open(__file__,'rb').read()).hexdigest()[:16]}")
e(f".shared .align 4 .b8 xs[{SMEM}];")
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

e("    mov.u32 %r1, %ctaid.x;")
e("    mov.u32 %r2, %tid.x;")
e("    shr.u32 %r3, %r2, 5;")
e(f"    mad.lo.u32 %r4, %r1, {W}, %r3;")
e(f"    mul.lo.u32 %r4, %r4, {R};")
e("    ld.param.u32 %r5, [m];")
e("    ld.param.u32 %r7, [k];")
e(f"    shr.u32 %r9, %r7, {SHT};")
e("    and.b32 %r6, %r2, 31;")
e("")

if NIB:
    e("    shr.u32 %r11, %r6, 2;")
    e("    and.b32 %r10, %r6, 3;")
elif FMT == "q5k":
    e("    shr.u32 %r11, %r6, 3;")
    e("    and.b32 %r10, %r6, 7;")
else:
    e("    shr.u32 %r11, %r6, 2;")
    e("    and.b32 %r10, %r6, 3;")
e("")

# weight row/scale strides and the lane's offset inside the packed row
if NIB:
    e("    shr.u32 %r22, %r7, 5;")
    e("    mul.wide.u32 %rd30, %r22, 16;")
    e(f"    mul.wide.u32 %rd31, %r22, {SSC};")
    e("    mul.wide.u32 %rd10, %r11, 16;")
    e("    mul.wide.u32 %rd11, %r10, 4;")
elif FMT == "q5k":
    e("    mul.wide.u32 %rd30, %r7, 1;")
    e("    shr.u32 %r22, %r7, 5;")
    e(f"    mul.wide.u32 %rd31, %r22, {SSC};")
    e("    mul.wide.u32 %rd10, %r11, 32;")
    e("    mul.wide.u32 %rd11, %r10, 4;")
else:  # q6k
    e("    mul.wide.u32 %rd30, %r7, 1;")
    e("    shr.u32 %r22, %r7, 4;")
    e(f"    mul.wide.u32 %rd31, %r22, {SSC};")
    e("    mul.wide.u32 %rd10, %r11, 16;")
    e("    mul.wide.u32 %rd11, %r10, 4;")

e("    ld.param.u64 %rd8, [q_ptr];")
e("    cvt.u64.u32 %rd9, %r4;")
e("    mul.lo.s64 %rd9, %rd9, %rd30;")
e("    add.s64 %rd8, %rd8, %rd9;")
e("    add.s64 %rd8, %rd8, %rd10;")
e("    add.s64 %rd8, %rd8, %rd11;")
e("    ld.param.u64 %rd12, [s_ptr];")
e("    cvt.u64.u32 %rd13, %r4;")
e("    mul.lo.s64 %rd13, %rd13, %rd31;")
e("    add.s64 %rd12, %rd12, %rd13;")
e(f"    mul.wide.u32 %rd15, %r11, {SSC};")
e("    add.s64 %rd12, %rd12, %rd15;")

for r in range(R):
    if r == 0:
        e("    mov.b64 %rd16, %rd8;")
        e("    mov.b64 %rd20, %rd12;")
    else:
        e(f"    mul.lo.s64 %rd29, %rd30, {r};")
        e(f"    add.s64 %rd{16 + r}, %rd8, %rd29;")
        e(f"    mul.lo.s64 %rd29, %rd31, {r};")
        e(f"    add.s64 %rd{20 + r}, %rd12, %rd29;")

e("    ld.param.u64 %rd40, [x_ptr];")
e("    mov.u32 %r20, xs;")
e("    mov.u32 %r45, 0;")
for r in range(R):
    for b in range(B):
        e(f"    mov.f32 {RD(r, b)}, 0f00000000;")

e("")
e("CHUNK:")
e("    bar.sync 0;")
e("    mov.u32 %r30, %r2;")
e(f"    mov.u32 %r46, {B * VAL};")
e("STLOOP:")
e("    setp.ge.u32 %p1, %r30, %r46;")
e("    @%p1 bra STDONE;")
# b = idx / VAL, i = idx % VAL (VAL is a power of two)
e(f"    shr.u32 %r31, %r30, {VAL.bit_length() - 1};")
e(f"    and.b32 %r32, %r30, {VAL - 1};")
e("    shr.u32 %r33, %r32, 5;")
e("    and.b32 %r34, %r32, 31;")
if NIB:
    e("    setp.lt.u32 %p2, %r34, 16;")
    e("    shr.u32 %r35, %r34, 2;")
    e("    and.b32 %r36, %r34, 3;")
    e("    @%p2 bra ST_HAVE;")
    e("    sub.u32 %r37, %r34, 16;")
    e("    shr.u32 %r35, %r37, 2;")
    e("    and.b32 %r36, %r37, 3;")
    e("    add.u32 %r36, %r36, 4;")
    e("ST_HAVE:")
    e("    shl.b32 %r38, %r33, 2;")
    e("    add.u32 %r38, %r38, %r35;")
else:
    e(f"    shr.u32 %r33, %r32, {GS};")
    e(f"    and.b32 %r34, %r32, {GMASK};")
    e("    shr.u32 %r35, %r34, 2;")
    e("    and.b32 %r36, %r34, 3;")
    e(f"    mad.lo.u32 %r38, %r33, {GLPG}, %r35;")
e(f"    mul.lo.u32 %r39, %r36, {B};")
e("    add.u32 %r39, %r39, %r31;")
e("    shl.b32 %r39, %r39, 5;")
e("    add.u32 %r39, %r39, %r38;")
e("    shl.b32 %r39, %r39, 2;")
e("    add.u32 %r39, %r39, %r20;")
e("    mul.lo.u32 %r40, %r31, %r7;")
e("    add.u32 %r40, %r40, %r45;")
e("    add.u32 %r40, %r40, %r32;")
e("    shl.b32 %r40, %r40, 2;")
e("    cvt.u64.u32 %rd41, %r40;")
e("    add.s64 %rd42, %rd40, %rd41;")
e("    ld.global.f32 %f127, [%rd42];")
e("    st.shared.f32 [%r39], %f127;")
e(f"    add.u32 %r30, %r30, {BLOCKDIM};")
e("    bra STLOOP;")
e("STDONE:")
e("    bar.sync 0;")

# sum(x) over this lane's slice, per token
for b in range(B):
    e(f"    mov.f32 {XS(b)}, 0f00000000;")
    for j in range(NVL):
        e(f"    mul.lo.u32 %r39, {j * B + b}, 32;")
        e("    add.u32 %r39, %r39, %r6;")
        e("    shl.b32 %r39, %r39, 2;")
        e("    add.u32 %r39, %r39, %r20;")
        e("    ld.shared.f32 %f127, [%r39];")
        e(f"    add.f32 {XS(b)}, {XS(b)}, %f127;")

for r in range(R):
    qw = "%r12"
    e(f"    // row {r}")
    e(f"    ld.global.u32 {qw}, [%rd{16 + r}];")
    if HM:
        e(f"    ld.global.u32 %r53, [%rd{20 + r}];")
        decode_half(FSC)
        e("    shr.u32 %r53, %r53, 16;")
        decode_half(FMN)
    else:
        e(f"    ld.global.u16 %r53, [%rd{20 + r}];")
        decode_half(FSC)
    for b in range(B):
        e(f"    mov.f32 {ACC(r, b)}, 0f00000000;")
    for b4 in range(4):
        if b4 == 0:
            e(f"    and.b32 %r41, {qw}, 0xff;")
        elif b4 == 3:
            e(f"    shr.u32 %r41, {qw}, 24;")
        else:
            e(f"    shr.u32 %r41, {qw}, {8 * b4};")
            e("    and.b32 %r41, %r41, 0xff;")
        if NIB:
            e("    and.b32 %r42, %r41, 0xf;")
            e("    shr.u32 %r43, %r41, 4;")
            e(f"    cvt.rn.f32.s32 {TW0}, %r42;")
            e(f"    cvt.rn.f32.s32 {TW1}, %r43;")
            for b in range(B):
                e(f"    mul.lo.u32 %r39, {b4 * B + b}, 32;")
                e("    add.u32 %r39, %r39, %r6;")
                e("    shl.b32 %r39, %r39, 2;")
                e("    add.u32 %r39, %r39, %r20;")
                e("    ld.shared.f32 %f127, [%r39];")
                e(f"    fma.rn.f32 {ACC(r, b)}, {TW0}, %f127, {ACC(r, b)};")
                e(f"    mul.lo.u32 %r39, {(4 + b4) * B + b}, 32;")
                e("    add.u32 %r39, %r39, %r6;")
                e("    shl.b32 %r39, %r39, 2;")
                e("    add.u32 %r39, %r39, %r20;")
                e("    ld.shared.f32 %f127, [%r39];")
                e(f"    fma.rn.f32 {ACC(r, b)}, {TW1}, %f127, {ACC(r, b)};")
        else:
            if SGN:
                e("    shl.b32 %r41, %r41, 24;")
                e("    shr.s32 %r41, %r41, 24;")
            e(f"    cvt.rn.f32.s32 {TW0}, %r41;")
            for b in range(B):
                e(f"    mul.lo.u32 %r39, {b4 * B + b}, 32;")
                e("    add.u32 %r39, %r39, %r6;")
                e("    shl.b32 %r39, %r39, 2;")
                e("    add.u32 %r39, %r39, %r20;")
                e("    ld.shared.f32 %f127, [%r39];")
                e(f"    fma.rn.f32 {ACC(r, b)}, {TW0}, %f127, {ACC(r, b)};")
    for b in range(B):
        e(f"    fma.rn.f32 {RD(r, b)}, {FSC}, {ACC(r, b)}, {RD(r, b)};")
        if HM:
            e(f"    fma.rn.f32 {RD(r, b)}, {FMN}, {XS(b)}, {RD(r, b)};")

for r in range(R):
    e(f"    add.s64 %rd{16 + r}, %rd{16 + r}, 128;")
    e(f"    add.s64 %rd{20 + r}, %rd{20 + r}, {NB * SSC};")
e(f"    add.u32 %r45, %r45, {VAL};")
e("    add.u32 %r9, %r9, -1;")
e("    setp.ne.u32 %p3, %r9, 0;")
e("    @%p3 bra CHUNK;")
e("    bar.sync 0;")
e("")

for r in range(R):
    for b in range(B):
        for off in (16, 8, 4, 2, 1):
            e(f"    mov.b32 %r50, {RD(r, b)};")
            e(f"    shfl.sync.down.b32 %r51, %r50, {off}, 0x1f, 0xffffffff;")
            e("    mov.b32 %f127, %r51;")
            e(f"    add.f32 {RD(r, b)}, {RD(r, b)}, %f127;")
e("    setp.ne.u32 %p4, %r6, 0;")
e("    @%p4 bra DONE;")
e("    ld.param.u64 %rd43, [y_ptr];")
e("    mul.wide.u32 %rd44, %r5, 4;")
for r in range(R):
    e(f"    add.u32 %r52, %r4, {r};")
    e("    setp.ge.u32 %p5, %r52, %r5;")
    e(f"    @%p5 bra SKIP{r};")
    e("    mul.wide.u32 %rd45, %r52, 4;")
    for b in range(B):
        e(f"    mul.lo.s64 %rd46, %rd44, {b};")
        e("    add.s64 %rd46, %rd46, %rd45;")
        e("    add.s64 %rd46, %rd46, %rd43;")
        e(f"    st.global.f32 [%rd46], {RD(r, b)};")
    e(f"SKIP{r}:")
e("DONE:")
e("    ret;")
e("}")

text = "\n".join(L) + "\n"
with open(OUT, "w") as f:
    f.write(text)
print(f"wrote {OUT} ({len(L)} lines, {FMT} B={B} R={R} W={W})")
