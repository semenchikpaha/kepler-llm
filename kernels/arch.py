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
    # From the PTX ISA release notes: sm_80 needs 7.0, sm_86 7.1, sm_87 7.4,
    # sm_89/sm_90 7.8, sm_100/101 8.6, sm_120 8.7, sm_103/sm_121 8.8.
    if m >= 121:
        return "8.8"
    if m >= 120:
        return "8.7"
    if m >= 103:
        return "8.8"
    if m >= 100:
        return "8.6"
    if m >= 89:
        return "7.8"
    if m >= 87:
        return "7.4"
    if m >= 86:
        return "7.1"
    if m >= 80:
        return "7.0"
    if m >= 75:
        return "6.3"
    if m >= 70:
        return "6.1"
    return "6.0"
