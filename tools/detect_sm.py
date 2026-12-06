#!/usr/bin/env python3
"""Print the CUDA compute capability of one device as an sm_ number.

Used by the Makefile so the PTX generators target the local GPU instead of a
hard-coded sm_30.  No CUDA toolkit is needed: we talk to libcuda through
ctypes, exactly like the runtime does.  KLLM_DEVICE selects the index, so on
a multi-GPU host the build can target the card the engine will drive.  Any
failure (no driver, no such device, unexpected ABI) falls back to 30, the
oldest supported Kepler target.

    tools/detect_sm.py            -> e.g. 30, 35, 52, 61, 75, 86
    KLLM_DEVICE=1 tools/detect_sm.py
    KLLM_SM=52 make kernels       # explicit override still wins
"""
import ctypes
import ctypes.util
import os
import sys

FALLBACK = 30
ATTR_MAJOR = 75   # CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR
ATTR_MINOR = 76   # CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MINOR


def detect():
    name = ctypes.util.find_library("cuda") or "libcuda.so.1"
    try:
        cu = ctypes.CDLL(name)
    except OSError:
        return FALLBACK
    try:
        if cu.cuInit(0) != 0:
            return FALLBACK
        try:
            index = int(os.environ.get("KLLM_DEVICE", "0"))
        except ValueError:
            index = 0
        if index < 0:
            index = 0
        dev = ctypes.c_int(0)
        if cu.cuDeviceGet(ctypes.byref(dev), index) != 0:
            return FALLBACK
        major = ctypes.c_int(0)
        minor = ctypes.c_int(0)
        if cu.cuDeviceGetAttribute(ctypes.byref(major), ATTR_MAJOR, dev) != 0:
            return FALLBACK
        if cu.cuDeviceGetAttribute(ctypes.byref(minor), ATTR_MINOR, dev) != 0:
            return FALLBACK
        return major.value * 10 + minor.value
    except Exception:
        return FALLBACK


if __name__ == "__main__":
    # An explicit environment value is authoritative even for the probe.
    env = os.environ.get("KLLM_SM")
    if env:
        try:
            print(int(env))
            sys.exit(0)
        except ValueError:
            pass
    print(detect())
