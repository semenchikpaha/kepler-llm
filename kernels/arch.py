"""PTX target helpers shared by every kernel generator.

The generators were written for Kepler and emit `.version 6.0`.  Newer
architecture features (e.g. `cp.async` on sm_80) need a newer PTX ISA, so the
version is derived from the same SM the Makefile already probes.  sm_30 keeps
6.0, which is what driver 470 accepts here; newer cards get the ISA their
instruction set expects.  Keeping this in one place stops the generators from
drifting apart.
"""


def ptx_version(sm):
    try:
        m = int(sm)
    except (TypeError, ValueError):
        return "6.0"
    if m >= 80:
        return "7.0"
    if m >= 75:
        return "6.3"
    if m >= 70:
        return "6.1"
    return "6.0"
