#!/usr/bin/env python3
"""Generate a tiled prefill GEMM kernel.

    gen_gemm_tile.py <fmt> <out.ptx> [sm]

Decode (B=1) keeps using the row GEMV from gen_gemv.py; this generator only
serves the batched path, so the two can evolve independently.
"""

import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from gemm_tile import FORMATS, emit


def main():
    if len(sys.argv) < 3:
        sys.exit("usage: gen_gemm_tile.py <fmt> <out.ptx> [sm] [--list]")
    if sys.argv[1] == "--list":
        print(" ".join(sorted(FORMATS)))
        return
    fmt = sys.argv[1]
    if fmt not in FORMATS:
        sys.exit(f"unknown format {fmt}; have {', '.join(sorted(FORMATS))}")
    out = sys.argv[2]
    sm = sys.argv[3] if len(sys.argv) > 3 else os.environ.get("KLLM_SM", "30")
    print(emit(FORMATS[fmt], out, sm))


if __name__ == "__main__":
    main()
