#!/usr/bin/env python3
"""F32 GEMV generator for Kepler (sm_30).

    gen_gemv_f32.py <R> <W> <out.ptx> [sm]

The dense fp32 layout has no scales or packed nibbles, so the kernel is a
plain dot product: one warp owns R rows, each lane reads four consecutive
floats per row (v4), multiplies them into an accumulator and strides by 128
floats. Rows are reduced with a warp shuffle and stored by lane 0.

Same entry point and argument order as gen_gemv.py:
    gemv(s_ptr, mn_ptr, q_ptr, x_ptr, y_ptr, m, k)
s_ptr/mn_ptr are unused (0 may be passed).

K must be a multiple of 128 (all Qwen3.5 hidden/ffn sizes are).
"""
import hashlib
import os
import sys
from arch import ptx_version

if len(sys.argv) < 4:
    sys.exit("usage: gen_gemv_f32.py <R> <W> <out.ptx> [sm]")

R  = int(sys.argv[1])
W  = int(sys.argv[2])
OUT = sys.argv[3]
SM = sys.argv[4] if len(sys.argv) > 4 else os.environ.get("KLLM_SM", "30")
UNROLL = int(os.environ.get("KLLM_UNROLL", "2"))

L = []
e = L.append

e(f".version {ptx_version(SM)}")
e(f".target sm_{SM}")
e(".address_size 64")
e("")
e(f"// kepler-llm gemv  fmt=f32  R={R}  W={W}")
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
e("    setp.ge.u32 %p1, %r4, %r5;")
e("    @%p1 bra DONE;")
e("    and.b32 %r6, %r2, 31;")
e("    shr.u32 %r9, %r7, 7;")            # k / 128 iterations
e("")
e("    // lane byte offset and the shared input pointer")
e("    mul.wide.u32 %rd10, %r6, 16;")
e("    ld.param.u64 %rd12, [x_ptr];")
e("    add.s64 %rd12, %rd12, %rd10;")
e("    // weight row stride, and the first row of this warp")
e("    mul.wide.u32 %rd30, %r7, 4;")
e("    ld.param.u64 %rd8, [q_ptr];")
e("    cvt.u64.u32 %rd9, %r4;")
e("    mul.lo.s64 %rd9, %rd9, %rd30;")
e("    add.s64 %rd8, %rd8, %rd9;")
e("    add.s64 %rd8, %rd8, %rd10;")
e("")
for r in range(R):
    if r == 0:
        e("    mov.b64 %rd64, %rd8;")
    else:
        e(f"    mul.lo.s64 %rd29, %rd30, {r};")
        e(f"    add.s64 %rd{64 + r}, %rd8, %rd29;")
    e(f"    mov.f32 %f{24 + r}, 0f00000000;")
e("")

# One iteration: load x once, then R rows of four floats.
BODY = []
b = BODY.append
b("    ld.global.v4.f32 {%f16,%f17,%f18,%f19}, [%rd12];")
for r in range(R):
    acc = f"%f{24 + r}"
    b(f"    ld.global.v4.f32 {{%f20,%f21,%f22,%f23}}, [%rd{64 + r}];")
    b(f"    fma.rn.f32 {acc}, %f20, %f16, {acc};")
    b(f"    fma.rn.f32 {acc}, %f21, %f17, {acc};")
    b(f"    fma.rn.f32 {acc}, %f22, %f18, {acc};")
    b(f"    fma.rn.f32 {acc}, %f23, %f19, {acc};")

ADV = []
a = ADV.append
a("    add.s64 %rd12, %rd12, 512;")
for r in range(R):
    a(f"    add.s64 %rd{64 + r}, %rd{64 + r}, 512;")
a("    add.u32 %r9, %r9, -1;")

e("LOOP:")
e("    setp.ne.u32 %p2, %r9, 0;")
e("    @!%p2 bra REDUCE;")
for u in range(UNROLL):
    if u:
        e("    setp.eq.u32 %p3, %r9, 0;")
        e("    @%p3 bra REDUCE;")
    L.extend(BODY)
    L.extend(ADV)
e("    bra LOOP;")
e("")
e("REDUCE:")
for r in range(R):
    acc = f"%f{24 + r}"
    for off in (16, 8, 4, 2, 1):
        e(f"    mov.b32 %r50, {acc};")
        e(f"    shfl.sync.down.b32 %r51, %r50, {off}, 0x1f, 0xffffffff;")
        e("    mov.b32 %f100, %r51;")
        e(f"    add.f32 {acc}, {acc}, %f100;")
e("    setp.ne.u32 %p4, %r6, 0;")
e("    @%p4 bra DONE;")
for r in range(R):
    e(f"    add.u32 %r52, %r4, {r};")
    e("    setp.ge.u32 %p5, %r52, %r5;")
    e(f"    @%p5 bra SKIP{r};")
    e("    ld.param.u64 %rd60, [y_ptr];")
    e("    mul.wide.u32 %rd61, %r52, 4;")
    e("    add.s64 %rd60, %rd60, %rd61;")
    e(f"    st.global.f32 [%rd60], %f{24 + r};")
    e(f"SKIP{r}:")
e("DONE:")
e("    ret;")
e("}")

with open(OUT, "w") as fh:
    fh.write("\n".join(L) + "\n")
print(f"wrote {OUT}  fmt=f32 R={R} W={W} sm_{SM}")
