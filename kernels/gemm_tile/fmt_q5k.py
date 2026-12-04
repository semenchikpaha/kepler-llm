"""Q5_K stage: one u8 per weight (0..31), 32 bytes per 32-value chunk, and a
packed (scale,min) u32 per chunk.  A thread owns values
8g..8g+7.
"""

from .ptx import decode_half

NAME = "q5k"
HAS_MIN = True


def emit_stage(e):
    # q_ptr + (row*nb + chunk)*32 + group*8   (== row*K + chunk*32 + 8g)
    e("    shl.b32 %r30, %r11, 5;")
    e("    shl.b32 %r31, %r9, 3;")           # group*8
    e("    add.u32 %r30, %r30, %r31;")
    e("    cvt.u64.u32 %rd5, %r30;")
    e("    add.s64 %rd5, %rd1, %rd5;")
    e("    ld.global.v2.u32 {%r38, %r39}, [%rd5];")
    # gpu_upload packs (scale, min) into one u32 per 32-value chunk
    e("    shl.b32 %r32, %r11, 2;")
    e("    cvt.u64.u32 %rd6, %r32;")
    e("    add.s64 %rd6, %rd2, %rd6;")
    e("    ld.global.u32 %r33, [%rd6];")
    e("    and.b32 %r34, %r33, 0xffff;")
    _tmp = {"r0": "%r50", "r1": "%r51", "r2": "%r52", "r3": "%r53",
            "r5": "%r54", "t0": "%f30", "t1": "%f31"}
    decode_half(e, "%r34", "%f24", _tmp)
    e("    shr.u32 %r34, %r33, 16;")
    decode_half(e, "%r34", "%f25", _tmp)
    e("    shl.b32 %r36, %r9, 5;")           # group*8 floats = group*32 bytes
    e("    add.u32 %r36, %r22, %r36;")
    for i in range(8):
        src = "%r38" if i < 4 else "%r39"
        sh = 8 * (i % 4)
        if sh:
            e(f"    shr.u32 %r35, {src}, {sh};")
        else:
            e(f"    mov.u32 %r35, {src};")
        e("    and.b32 %r35, %r35, 0xff;")
        e("    cvt.rn.f32.u32 %f26, %r35;")
        e("    fma.rn.f32 %f26, %f26, %f24, %f25;")
        e(f"    st.shared.f32 [%r36+{i * 4}], %f26;")
