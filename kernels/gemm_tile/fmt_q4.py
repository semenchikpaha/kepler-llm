"""Q4_0 stage: 16 packed bytes per 32 weights and one fp16 scale per chunk
(no minimum).  Byte i holds value i in the low nibble and value i+16 in the
high nibble; values are stored biased by 8, so the dequantised value is
scale * (nibble - 8).

Unlike Q4_K/Q5_K, the scale array is a plain fp16 list, one entry per
32-value chunk; gpu_upload does not pack it with a min term.
"""

from .ptx import decode_half

NAME = "q4"
HAS_MIN = False


def emit_stage(e):
    # q_ptr + (row*nb + chunk)*16 + group*4
    e("    shl.b32 %r30, %r11, 4;")
    e("    shl.b32 %r31, %r9, 2;")
    e("    add.u32 %r30, %r30, %r31;")
    e("    cvt.u64.u32 %rd5, %r30;")
    e("    add.s64 %rd5, %rd1, %rd5;")
    e("    ld.global.u32 %r31, [%rd5];")
    # scale: fp16 at s_ptr + (row*nb + chunk)*2
    e("    shl.b32 %r32, %r11, 1;")
    e("    cvt.u64.u32 %rd6, %r32;")
    e("    add.s64 %rd6, %rd2, %rd6;")
    e("    ld.global.u16 %r34, [%rd6];")
    _tmp = {"r0": "%r50", "r1": "%r51", "r2": "%r52", "r3": "%r53",
            "r5": "%r54", "t0": "%f30", "t1": "%f31"}
    decode_half(e, "%r34", "%f24", _tmp)
    e("    shl.b32 %r36, %r9, 4;")          # group*16 bytes = group*4 floats
    e("    add.u32 %r36, %r22, %r36;")      # this thread's shared row base
    for i in range(4):
        if i == 0:
            e("    mov.u32 %r35, %r31;")
        else:
            e(f"    shr.u32 %r35, %r31, {8 * i};")
        e("    and.b32 %r35, %r35, 0xf;")
        e("    add.s32 %r35, %r35, -8;")
        e("    cvt.rn.f32.s32 %f26, %r35;")
        e("    mul.f32 %f26, %f26, %f24;")
        e(f"    st.shared.f32 [%r36+{i * 4}], %f26;")
    for i in range(4):
        e(f"    shr.u32 %r35, %r31, {8 * i + 4};")
        e("    and.b32 %r35, %r35, 0xf;")
        e("    add.s32 %r35, %r35, -8;")
        e("    cvt.rn.f32.s32 %f28, %r35;")
        e("    mul.f32 %f28, %f28, %f24;")
        e(f"    st.shared.f32 [%r36+{64 + i * 4}], %f28;")
