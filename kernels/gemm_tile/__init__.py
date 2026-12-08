"""Tiled prefill kernels: geometry in kernel.py, weight encodings in fmt_*.py."""

from . import fmt_q4, fmt_q4k, fmt_q5k, fmt_q6k
from .kernel import emit

FORMATS = {
    "q4": fmt_q4,
    "q4k": fmt_q4k,
    "q5k": fmt_q5k,
    "q6k": fmt_q6k,
}
