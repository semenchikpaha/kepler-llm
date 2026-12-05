#!/usr/bin/env python3
"""Batched GEMV: one weight pass serves B tokens.

Why this exists
---------------
Every format in this engine processes roughly the same number of *weights per
second* (16-20 G/s) no matter how the body is written: f32 scales, the
magic-number int->float trick, unroll depth and cache hints all moved the
single-token kernel by 0%. The wire is only 59% busy, so the limit is the
per-weight work itself, not bytes and not issue slots in isolation. The one
structural lever left is to stop paying that per-weight cost once per token:
with B tokens the weight load and the nibble/scale decode happen once and only
the FMA is repeated.

Layout is identical to gen_gemv.py (same internal tensor repack), so a batched
kernel can be dropped in for any tensor that a single-token kernel handles:

    x[B][K] floats, y[B][M] floats, same s/mn/q pointers.

Usage: gen_gemv_b.py <fmt> <R> <W> <out.ptx> <sm> <B>
"""
import hashlib
import os
import sys
from arch import ptx_version

FMT = sys.argv[1]
R   = int(sys.argv[2])
W   = int(sys.argv[3])
OUT = sys.argv[4]
SM  = sys.argv[5] if len(sys.argv) > 5 else os.environ.get("KLLM_SM", "30")
B   = int(sys.argv[6]) if len(sys.argv) > 6 else 2
assert B >= 2, "single-token kernels live in gen_gemv.py"

CFG = {
    #        has_min signed nib   unroll
    "q4":  dict(has_min=False, signed=False, nib=True,  unroll=2),
    "q4k": dict(has_min=True,  signed=False, nib=True,  unroll=1),
    "q5k": dict(has_min=True,  signed=False, nib=False, unroll=3),
    "q6k": dict(has_min=False, signed=True,  nib=False, unroll=4),
    "q8":  dict(has_min=False, signed=True,  nib=False, unroll=4),
}[FMT]

HASMIN = CFG["has_min"]
SIGNED = CFG["signed"]
NIB    = CFG["nib"]
UNROLL = int(os.environ.get("KLLM_UNROLL", str(CFG["unroll"])))
QMOD   = os.environ.get("KLLM_QMOD", "lu" if FMT == "q4k" else "")
QMOD   = ("." + QMOD) if QMOD else ""

# scale record bytes in the GPU copy (fp16 pair packed into one u32, or one fp16)
SSC = 4 if HASMIN else 2
# values per lane per chunk: nibbles pack 2 per byte, i8/u8 one per byte
NVL  = 8 if NIB else 4          # floats of x per token per chunk
VAL  = 32 * NVL                 # values per row per chunk (warp-wide)
NB   = 8 if (NIB or FMT == "q6k") else 4   # scale records consumed per chunk

L = []
e = L.append

_lh = [0]


def decode_half(src, fdst):
    """fp16 bit pattern in a u32 register -> f32 (see gen_gemv.py)."""
    _lh[0] += 1
    sub, done = f"LSUB{_lh[0]}", f"LDONE{_lh[0]}"
    e(f"    and.b32 %r54, {src}, 0x7fff;")
    e("    setp.lt.u32 %p6, %r54, 0x400;")
    e(f"    @%p6 bra {sub};")
    e("    add.s32 %r57, %r54, 0x1c000;")
    e("    shl.b32 %r57, %r57, 13;")
    e(f"    and.b32 %r59, {src}, 0x8000;")
    e("    shl.b32 %r59, %r59, 16;")
    e("    or.b32 %r57, %r57, %r59;")
    e(f"    mov.b32 {fdst}, %r57;")
    e(f"    bra {done};")
    e(f"{sub}:")
    e(f"    and.b32 %r56, {src}, 0x3ff;")
    e(f"    and.b32 %r55, {src}, 0x8000;")
    e("    cvt.rn.f32.u32 %f127, %r56;")
    e("    mul.f32 %f127, %f127, 0f33800000;")
    e("    setp.ne.u32 %p7, %r55, 0;")
    e("    neg.f32 %f125, %f127;")
    e("    @%p7 mov.f32 %f127, %f125;")
    e(f"    mov.f32 {fdst}, %f127;")
    e(f"{done}:")


def to_float(ireg, freg, bias=0):
    """int -> float off the conversion pipe (see gen_gemv.py)."""
    e(f"    or.b32 {freg}, {ireg}, 0x4B000000;")
    e(f"    sub.f32 {freg}, {freg}, 0f{0x4B000000 + bias:08X};")


# Register plan for B>=2. Everything the body keeps live is allocated above the
# single-token workspace (f24/f25/f48..f56/f100/f125..f127) and sized from B*R,
# so there are no name collisions and no hand-picked constants to keep in sync.
# Acccumulators are 4 per (row, token) while B*R <= 8. Bigger tiles (B=4, R=4)
# would need 260 registers, so they fold the four ILP chains into two pairs;
# that costs a little ILP but keeps the whole map under 256 floats.
# q4k needs only two accumulator chains: four cost a spill at B=2,R=4.
# q5k is the opposite: four chains keep its 8-value body fed.
NACC = int(os.environ.get("KLLM_NACC",
                          "2" if (FMT == "q4k" and B * R <= 8) else
                          ("4" if B * R <= 8 else "2")))
_XB  = 128
_XSB = _XB + 8 * B
_ACB = _XSB + B
_RDB = _ACB + NACC * R * B
_RMB = _RDB + R * B
assert _RMB + R * B <= 256, f"register plan needs {_RMB + R*B} floats"

X  = lambda b, j: f"%f{_XB + 8 * b + j}"
XS = lambda b: f"%f{_XSB + b}"
AC = lambda r, b, k: f"%f{_ACB + (r * B + b) * NACC + k}"
RD = lambda r, b: f"%f{_RDB + r * B + b}"
RM = lambda r, b: f"%f{_RMB + r * B + b}"
XP = lambda b: f"%rd{40 + b}"
YP = lambda b: f"%rd{100 + b}"

e(f".version {ptx_version(SM)}")
e(f".target sm_{SM}")
e(".address_size 64")
e("")
e(f"// kepler-llm gemv_batched  fmt={FMT}  B={B}  R={R}  W={W}")
e(f"// gen_sha={hashlib.sha256(open(__file__,'rb').read()).hexdigest()[:16]}")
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
e("    .reg .u64 %rd<128>;")
e("    .reg .f32 %f<256>;")
e("    .reg .pred %p<8>;")
e("")

# ---- grid / row selection ------------------------------------------------
e("    mov.u32 %r1, %ctaid.x;")
e("    mov.u32 %r2, %tid.x;")
e("    shr.u32 %r3, %r2, 5;")
e(f"    mad.lo.u32 %r4, %r1, {W}, %r3;")
e(f"    mul.lo.u32 %r4, %r4, {R};")
e("    ld.param.u32 %r5, [m];")
e("    ld.param.u32 %r7, [k];")
e("    setp.ge.u32 %p1, %r4, %r5;")
e("    @%p1 bra DONE;")
e("    and.b32 %r6, %r2, 31;")
e("")

# ---- lane decomposition --------------------------------------------------
if NIB:
    e("    shr.u32 %r11, %r6, 2;")     # block 0..7 inside the chunk
    e("    and.b32 %r10, %r6, 3;")     # which u32 of that block
    e("    shr.u32 %r9, %r7, 8;")      # k/256 chunks
elif FMT == "q6k":
    e("    shr.u32 %r11, %r6, 2;")     # group 0..7
    e("    and.b32 %r10, %r6, 3;")
    e("    shr.u32 %r9, %r7, 7;")
else:
    e("    shr.u32 %r11, %r6, 3;")     # block 0..3
    e("    and.b32 %r10, %r6, 7;")
    e("    shr.u32 %r9, %r7, 7;")
e("")

# ---- strides -------------------------------------------------------------
if NIB:
    e("    shr.u32 %r22, %r7, 5;")
    e("    mul.wide.u32 %rd30, %r22, 16;")     # q row stride
    e(f"    mul.wide.u32 %rd31, %r22, {SSC};")  # scale row stride
    e("    mul.wide.u32 %rd10, %r11, 16;")
    e("    mul.wide.u32 %rd11, %r10, 4;")
else:
    e("    mul.wide.u32 %rd30, %r7, 1;")       # q row stride = k bytes
    if FMT == "q6k":
        e("    shr.u32 %r22, %r7, 4;")
    else:
        e("    shr.u32 %r22, %r7, 5;")
    e(f"    mul.wide.u32 %rd31, %r22, {SSC};")
    if FMT == "q6k":
        e("    mul.wide.u32 %rd10, %r11, 16;")
    else:
        e("    mul.wide.u32 %rd10, %r11, 32;")
    e("    mul.wide.u32 %rd11, %r10, 4;")

# ---- base pointers -------------------------------------------------------
e("")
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

# x: one pointer per token, each already offset to this lane's slice
e("    ld.param.u64 %rd20, [x_ptr];")
if NIB:
    e("    mul.wide.u32 %rd21, %r11, 128;")   # block * 32 floats
else:
    if FMT == "q6k":
        e("    mul.wide.u32 %rd21, %r11, 64;")  # group * 16 floats
    else:
        e("    mul.wide.u32 %rd21, %r11, 128;")
e("    mul.wide.u32 %rd22, %r10, 16;")       # u32 index * 4 floats
e("    add.s64 %rd20, %rd20, %rd21;")
e("    add.s64 %rd20, %rd20, %rd22;")
e("    mul.wide.u32 %rd23, %r7, 4;")         # k floats -> bytes per token
for b in range(B):
    if b == 0:
        e(f"    mov.b64 {XP(b)}, %rd20;")
    else:
        e(f"    mul.lo.s64 %rd24, %rd23, {b};")
        e(f"    add.s64 {XP(b)}, %rd20, %rd24;")

# y: one pointer per token
e("    ld.param.u64 %rd25, [y_ptr];")
e("    mul.wide.u32 %rd26, %r5, 4;")         # m floats -> bytes per token
for b in range(B):
    if b == 0:
        e(f"    mov.b64 {YP(b)}, %rd25;")
    else:
        e(f"    mul.lo.s64 %rd27, %rd26, {b};")
        e(f"    add.s64 {YP(b)}, %rd25, %rd27;")

# ---- per-row pointers ----------------------------------------------------
e("    // per-row pointers: q -> rd64+, scale record -> rd80+")
for r in range(R):
    if r == 0:
        e("    mov.b64 %rd64, %rd8;")
        e("    mov.b64 %rd80, %rd12;")
    else:
        e(f"    mul.lo.s64 %rd29, %rd30, {r};")
        e(f"    add.s64 %rd{64 + r}, %rd8, %rd29;")
        e(f"    mul.lo.s64 %rd29, %rd31, {r};")
        e(f"    add.s64 %rd{80 + r}, %rd12, %rd29;")

for r in range(R):
    for b in range(B):
        e(f"    mov.f32 {RD(r, b)}, 0f00000000;")
        if HASMIN:
            e(f"    mov.f32 {RM(r, b)}, 0f00000000;")

# ---- body ----------------------------------------------------------------
BODY = []
e = BODY.append

# x loads: per token, NVL/4 v4 loads (offset 64 B for the second half)
for b in range(B):
    for q in range(NVL // 4):
        regs = ",".join(X(b, 4 * q + j) for j in range(4))
        if q == 0:
            e(f"    ld.global.v4.f32 {{{regs}}}, [{XP(b)}];")
        else:
            e(f"    ld.global.v4.f32 {{{regs}}}, [{XP(b)}+64];")
if HASMIN:
    for b in range(B):
        e(f"    add.f32 {XS(b)}, {X(b,0)}, {X(b,1)};")
        if NVL == 8:
            e(f"    add.f32 %f126, {X(b,2)}, {X(b,3)};")
            e(f"    add.f32 {XS(b)}, {XS(b)}, %f126;")
            e(f"    add.f32 %f126, {X(b,4)}, {X(b,5)};")
            e(f"    add.f32 {XS(b)}, {XS(b)}, %f126;")
            e(f"    add.f32 %f126, {X(b,6)}, {X(b,7)};")
            e(f"    add.f32 {XS(b)}, {XS(b)}, %f126;")
        else:
            e(f"    add.f32 %f126, {X(b,2)}, {X(b,3)};")
            e(f"    add.f32 {XS(b)}, {XS(b)}, %f126;")

for r in range(R):
    qw = f"%r{12 + r}"
    e(f"    // row {r}")
    e(f"    ld.global{QMOD}.u32 {qw}, [%rd{64 + r}];")
    if HASMIN:
        e(f"    ld.global.u32 %r43, [%rd{80 + r}];")
        decode_half("%r43", f"%f{48 + r}")
        e("    shr.u32 %r43, %r43, 16;")
        decode_half("%r43", f"%f{56 + r}")
        sc, mn = f"%f{48 + r}", f"%f{56 + r}"
    else:
        e(f"    ld.global.u16 %r53, [%rd{80 + r}];")
        decode_half("%r53", f"%f{48 + r}")
        sc, mn = f"%f{48 + r}", None
    for b in range(B):
        n = NACC if NIB else 1
        for k in range(n):
            e(f"    mov.f32 {AC(r, b, k)}, 0f00000000;")
    for b4 in range(4):
        if b4 == 0:
            e(f"    and.b32 %r40, {qw}, 0xff;")
        elif b4 == 3:
            e(f"    shr.u32 %r40, {qw}, 24;")
        else:
            e(f"    shr.u32 %r40, {qw}, {8 * b4};")
            e("    and.b32 %r40, %r40, 0xff;")
        if NIB:
            e("    and.b32 %r41, %r40, 0xf;")
            e("    shr.u32 %r42, %r40, 4;")
            if FMT == "q4":
                e("    sub.s32 %r41, %r41, 8;")
                e("    sub.s32 %r42, %r42, 8;")
            e("    cvt.rn.f32.s32 %f24, %r41;")
            e("    cvt.rn.f32.s32 %f25, %r42;")
            kk = b4 % NACC
            for b in range(B):
                e(f"    fma.rn.f32 {AC(r,b,kk)}, %f24, {X(b,b4)}, {AC(r,b,kk)};")
                e(f"    fma.rn.f32 {AC(r,b,kk)}, %f25, {X(b,4+b4)}, {AC(r,b,kk)};")
        else:
            if SIGNED:
                e("    shl.b32 %r40, %r40, 24;")
                e("    shr.s32 %r40, %r40, 24;")
            e("    cvt.rn.f32.s32 %f24, %r40;")
            for b in range(B):
                e(f"    fma.rn.f32 {AC(r,b,0)}, %f24, {X(b,b4)}, {AC(r,b,0)};")
    for b in range(B):
        if NIB and NACC == 4:
            e(f"    add.f32 %f126, {AC(r,b,0)}, {AC(r,b,1)};")
            e(f"    add.f32 %f125, {AC(r,b,2)}, {AC(r,b,3)};")
            e(f"    add.f32 %f126, %f126, %f125;")
            acc = "%f126"
        elif NIB:
            e(f"    add.f32 %f126, {AC(r,b,0)}, {AC(r,b,1)};")
            acc = "%f126"
        else:
            acc = AC(r, b, 0)
        e(f"    fma.rn.f32 {RD(r,b)}, {sc}, {acc}, {RD(r,b)};")
        if HASMIN:
            e(f"    fma.rn.f32 {RM(r,b)}, {mn}, {XS(b)}, {RM(r,b)};")

# ---- advance -------------------------------------------------------------
ADV = []
e = ADV.append
for r in range(R):
    e(f"    add.s64 %rd{64 + r}, %rd{64 + r}, 128;")
    e(f"    add.s64 %rd{80 + r}, %rd{80 + r}, {NB * SSC};")
for b in range(B):
    e(f"    add.s64 {XP(b)}, {XP(b)}, {VAL * 4};")
e("    add.u32 %r9, %r9, -1;")
e = L.append
e("")
e("LOOP:")
e("    setp.ne.u32 %p2, %r9, 0;")
e("    @!%p2 bra REDUCE;")
for u in range(UNROLL):
    if u == 0:
        L.extend(BODY)
    else:
        e("    setp.eq.u32 %p3, %r9, 0;")
        e("    @%p3 bra REDUCE;")
        renamed = []
        for line in BODY:
            for tag in ("LSUB", "LDONE"):
                line = line.replace(tag, f"{tag}_{u}")
            renamed.append(line)
        L.extend(renamed)
    L.extend(ADV)
e("    bra LOOP;")
e("")

# ---- reduce + store ------------------------------------------------------
e("REDUCE:")
for r in range(R):
    for b in range(B):
        if HASMIN:
            e(f"    add.f32 {RD(r,b)}, {RD(r,b)}, {RM(r,b)};")
        for off in (16, 8, 4, 2, 1):
            e(f"    mov.b32 %r50, {RD(r,b)};")
            e(f"    shfl.sync.down.b32 %r51, %r50, {off}, 0x1f, 0xffffffff;")
            e("    mov.b32 %f100, %r51;")
            e(f"    add.f32 {RD(r,b)}, {RD(r,b)}, %f100;")
e("    setp.ne.u32 %p4, %r6, 0;")
e("    @%p4 bra DONE;")
for r in range(R):
    e(f"    add.u32 %r52, %r4, {r};")
    e("    setp.ge.u32 %p5, %r52, %r5;")
    e(f"    @%p5 bra SKIP{r};")
    e("    mul.wide.u32 %rd61, %r52, 4;")
    for b in range(B):
        e(f"    add.s64 %rd60, {YP(b)}, %rd61;")
        e(f"    st.global.f32 [%rd60], {RD(r,b)};")
    e(f"SKIP{r}:")
e("DONE:")
e("    ret;")
e("}")

text = "\n".join(L) + "\n"
with open(OUT, "w") as f:
    f.write(text)
print(f"wrote {OUT} ({len(L)} lines, B={B} {FMT} R={R} W={W})")
