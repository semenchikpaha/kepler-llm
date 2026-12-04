"""Q4_K stage: 16 packed bytes per 32 weights, with a separate fp16 scale and
fp16 negated min per 32-value chunk (two arrays, not interleaved).  Byte i holds
value i in the low nibble and value i+16 in the high nibble, so a thread that
owns bytes 4g..4g+3 writes values 4g..4g+3 and 4g+16..4g+19.
"""

from .ptx import decode_half

NAME = "q4k"
HAS_MIN = True


def emit_stage(e):
    # q_ptr + (row*nb + chunk)*16 + group*4
    e("    shl.b32 %r30, %r11, 4;")
    e("    shl.b32 %r31, %r9, 2;")
    e("    add.u32 %r30, %r30, %r31;")
    e("    cvt.u64.u32 %rd5, %r30;")
    e("    add.s64 %rd5, %rd1, %rd5;")
    e("    ld.global.u32 %r31, [%rd5];")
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
    # value = scale*nibble + min
    e("    shl.b32 %r36, %r9, 4;")          # group*16 bytes = group*4 floats
    e("    add.u32 %r36, %r22, %r36;")      # this thread's shared row base
    for i in range(4):
        if i == 0:
            e("    mov.u32 %r35, %r31;")
        else:
            e(f"    shr.u32 %r35, %r31, {8 * i};")
        e("    and.b32 %r35, %r35, 0xf;")
        e("    cvt.rn.f32.u32 %f26, %r35;")
        e("    fma.rn.f32 %f26, %f26, %f24, %f25;")
        e(f"    st.shared.f32 [%r36+{i * 4}], %f26;")
    for i in range(4):
        e(f"    shr.u32 %r35, %r31, {8 * i + 4};")
        e("    and.b32 %r35, %r35, 0xf;")
        e("    cvt.rn.f32.u32 %f28, %r35;")
        e("    fma.rn.f32 %f28, %f28, %f24, %f25;")
        e(f"    st.shared.f32 [%r36+{64 + i * 4}], %f28;")
