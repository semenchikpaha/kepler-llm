"""Q6_K stage: one signed byte per weight and an fp16 scale per 16 values.

A thread owns values 8g..8g+7 of the current 32-value chunk, so groups 0..1
use the chunk's first scale and groups 2..3 its second.
"""

from .ptx import decode_half

NAME = "q6k"
HAS_MIN = False


def emit_stage(e):
    # q_ptr + (row*nb32 + chunk)*32 + group*8
    e("    shl.b32 %r30, %r11, 5;")
    e("    shl.b32 %r31, %r9, 3;")
    e("    add.u32 %r30, %r30, %r31;")
    e("    cvt.u64.u32 %rd5, %r30;")
    e("    add.s64 %rd5, %rd1, %rd5;")
    e("    ld.global.v2.u32 {%r38, %r39}, [%rd5];")
    # scale index = row*(2*nb32) + chunk*2 + (group >= 2)
    e("    mul.lo.u32 %r32, %r8, %r10;")
    e("    shl.b32 %r32, %r32, 1;")
    e("    shr.u32 %r33, %r14, 5;")
    e("    shl.b32 %r33, %r33, 1;")
    e("    add.u32 %r32, %r32, %r33;")
    e("    shr.u32 %r33, %r9, 1;")
    e("    add.u32 %r32, %r32, %r33;")
    e("    shl.b32 %r32, %r32, 1;")
    e("    cvt.u64.u32 %rd6, %r32;")
    e("    add.s64 %rd6, %rd2, %rd6;")
    e("    ld.global.u16 %r34, [%rd6];")
    _tmp = {"r0": "%r50", "r1": "%r51", "r2": "%r52", "r3": "%r53",
            "r5": "%r54", "t0": "%f30", "t1": "%f31"}
    decode_half(e, "%r34", "%f24", _tmp)
    e("    shl.b32 %r36, %r9, 5;")           # group*8 floats = group*32 bytes
    e("    add.u32 %r36, %r22, %r36;")
    for i in range(8):
        src = "%r38" if i < 4 else "%r39"
        sh = 8 * (i % 4)
        if sh:
            e(f"    shr.u32 %r35, {src}, {sh};")
        else:
            e(f"    mov.u32 %r35, {src};")
        e("    shl.b32 %r35, %r35, 24;")
        e("    shr.s32 %r35, %r35, 24;")
        e("    cvt.rn.f32.s32 %f26, %r35;")
        e("    mul.f32 %f26, %f26, %f24;")
        e(f"    st.shared.f32 [%r36+{i * 4}], %f26;")
