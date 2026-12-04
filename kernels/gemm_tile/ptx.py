"""Small PTX emitter shared by the tiled-GEMM generators.

Keeping the register/label bookkeeping here means each format module only
describes how its weights are stored, not how PTX is spelled.
"""


class Emitter:
    def __init__(self):
        self.lines = []
        self._lh = 0

    def __call__(self, line):
        self.lines.append(line)

    def label(self, stem):
        self._lh += 1
        return f"{stem}{self._lh}"

    def text(self):
        return "\n".join(self.lines) + "\n"


def decode_half(e, src_reg, dst_reg, tmp):
    """fp16 in `src_reg` -> f32 in `dst_reg`.

    `tmp` is a dict of scratch registers with keys t0, t1, r0..r5.  This is the
    same bit-exact conversion the scalar GEMV uses, so tile and row kernels
    agree on the dequantised value.
    """
    sub, done = e.label("LSUB"), e.label("LDONE")
    e(f"    and.b32 {tmp['r0']}, {src_reg}, 0x7fff;")
    e(f"    setp.lt.u32 %p6, {tmp['r0']}, 0x400;")
    e(f"    @%p6 bra {sub};")
    e(f"    add.s32 {tmp['r3']}, {tmp['r0']}, 0x1c000;")
    e(f"    shl.b32 {tmp['r3']}, {tmp['r3']}, 13;")
    e(f"    and.b32 {tmp['r5']}, {src_reg}, 0x8000;")
    e(f"    shl.b32 {tmp['r5']}, {tmp['r5']}, 16;")
    e(f"    or.b32 {tmp['r3']}, {tmp['r3']}, {tmp['r5']};")
    e(f"    mov.b32 {dst_reg}, {tmp['r3']};")
    e(f"    bra {done};")
    e(f"{sub}:")
    e(f"    and.b32 {tmp['r2']}, {tmp['r0']}, 0x3ff;")
    e(f"    cvt.rn.f32.u32 {tmp['t0']}, {tmp['r2']};")
    e(f"    mul.f32 {tmp['t0']}, {tmp['t0']}, 0f33800000;")
    e(f"    and.b32 {tmp['r1']}, {src_reg}, 0x8000;")
    e(f"    setp.ne.u32 %p7, {tmp['r1']}, 0;")
    e(f"    neg.f32 {tmp['t1']}, {tmp['t0']};")
    e(f"    @%p7 mov.f32 {tmp['t0']}, {tmp['t1']};")
    e(f"    mov.f32 {dst_reg}, {tmp['t0']};")
    e(f"{done}:")
