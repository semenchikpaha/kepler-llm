#!/usr/bin/env python3
"""ctypes smoke test for libkepler.

Loads the shared library, checks the exported identity and Runtime symbols,
and (when KLLM_MODEL is set) builds and frees a Runtime through the public C
API. This is the "can another process actually use the library" check that a
plain `make` cannot cover.

Run: make smoke
     KLLM_MODEL=$HOME/models/Qwen3.5-0.8B-MTP-Q4_K_M.gguf make smoke
"""
import ctypes
import os
import sys


def main() -> int:
    so = sys.argv[1] if len(sys.argv) > 1 else "lib/libkepler.so"
    if not os.path.isfile(so):
        sys.exit(f"smoke: no such library: {so}")
    lib = ctypes.CDLL(os.path.abspath(so))

    lib.kepler_version.restype = ctypes.c_char_p
    lib.kepler_api_version.restype = ctypes.c_int
    version = lib.kepler_version().decode()
    api = lib.kepler_api_version()
    print(f"libkepler {version} (API {api}) at {so}")
    if api != 0:
        sys.exit(f"smoke: unexpected API version {api}")

    need = [
        "rt_new", "rt_free", "rt_model_load", "rt_model_free",
        "rt_session_new", "rt_session_free",
        "rt_encode", "rt_prefill", "rt_sample",
        "rt_reset", "rt_snapshot", "rt_restore", "rt_embed",
        "sp_defaults", "sp_sample",
    ]
    missing = [name for name in need if not hasattr(lib, name)]
    if missing:
        sys.exit("smoke: missing symbols: " + ", ".join(missing))
    print(f"smoke: {len(need)} symbols exported")

    model = os.environ.get("KLLM_MODEL")
    if model:
        lib.rt_new.restype = ctypes.c_void_p
        lib.rt_new.argtypes = [ctypes.c_char_p, ctypes.c_int]
        lib.rt_free.argtypes = [ctypes.c_void_p]
        lib.rt_n_vocab.restype = ctypes.c_int
        lib.rt_n_vocab.argtypes = [ctypes.c_void_p]

        rt = lib.rt_new(model.encode(), 512)
        if not rt:
            sys.exit(f"smoke: rt_new({model}) returned NULL")
        print(f"smoke: loaded {model}: vocab={lib.rt_n_vocab(rt)}")
        lib.rt_free(rt)
    else:
        print("smoke: KLLM_MODEL unset, skipped model load")

    print("smoke: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
