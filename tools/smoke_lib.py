#!/usr/bin/env python3
"""ctypes smoke test for libkepler.

Loads the shared library, checks the exported identity and public symbols, and
(when KLLM_MODEL is set) loads one model, opens two sessions on it through the
typed kl_* API, and frees everything. This is the "can another process
actually use the library" check that a plain `make` cannot cover.

Run: make smoke
     KLLM_MODEL=$HOME/models/Qwen3.5-0.8B-MTP-Q4_K_M.gguf make smoke
"""
import ctypes
import os
import sys


class KlModelOpts(ctypes.Structure):
    _fields_ = [("struct_size", ctypes.c_size_t),
                ("use_gpu", ctypes.c_int),
                ("n_gpu_layers", ctypes.c_int),
                ("n_ctx", ctypes.c_int)]


class KlSessionOpts(ctypes.Structure):
    _fields_ = [("struct_size", ctypes.c_size_t),
                ("n_ctx", ctypes.c_int),
                ("n_threads", ctypes.c_int),
                ("kv_k", ctypes.c_int),
                ("kv_v", ctypes.c_int)]


class KlError(ctypes.Structure):
    _fields_ = [("code", ctypes.c_int), ("msg", ctypes.c_char * 256)]


class KlDeviceInfo(ctypes.Structure):
    _fields_ = [("index", ctypes.c_int), ("sm", ctypes.c_int),
                ("n_sm", ctypes.c_int), ("has_graphs", ctypes.c_int),
                ("name", ctypes.c_char * 128),
                ("vram_total", ctypes.c_ulonglong),
                ("vram_free", ctypes.c_ulonglong)]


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
    if api != 2:
        sys.exit(f"smoke: unexpected API version {api}")

    need = [
        "kl_model_load", "kl_model_unref", "kl_model_n_vocab",
        "kl_model_state_bytes", "kl_device_query", "kl_device_count",
        "kl_session_new", "kl_session_free", "kl_session_reset",
        "kl_prefill", "kl_feed", "kl_sample", "kl_logits", "kl_generate",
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
        lib.kl_model_load.argtypes = [ctypes.c_char_p, ctypes.POINTER(KlModelOpts),
                                      ctypes.POINTER(ctypes.c_void_p),
                                      ctypes.POINTER(KlError)]
        lib.kl_model_load.restype = ctypes.c_int
        lib.kl_model_n_vocab.argtypes = [ctypes.c_void_p]
        lib.kl_model_n_vocab.restype = ctypes.c_int
        lib.kl_model_unref.argtypes = [ctypes.c_void_p]
        lib.kl_model_on_gpu.argtypes = [ctypes.c_void_p]
        lib.kl_model_on_gpu.restype = ctypes.c_int
        lib.kl_session_new.argtypes = [ctypes.c_void_p, ctypes.POINTER(KlSessionOpts),
                                       ctypes.POINTER(ctypes.c_void_p),
                                       ctypes.POINTER(KlError)]
        lib.kl_session_new.restype = ctypes.c_int
        lib.kl_session_free.argtypes = [ctypes.c_void_p]
        lib.kl_session_pos.argtypes = [ctypes.c_void_p]
        lib.kl_session_pos.restype = ctypes.c_int

        opt = KlModelOpts(use_gpu=1, n_gpu_layers=-1, n_ctx=512)
        opt.struct_size = ctypes.sizeof(KlModelOpts)
        err = KlError()

        lib.kl_device_query.argtypes = [ctypes.c_int, ctypes.POINTER(KlDeviceInfo),
                                        ctypes.POINTER(KlError)]
        lib.kl_device_query.restype = ctypes.c_int
        lib.kl_device_count.restype = ctypes.c_int
        ndev = lib.kl_device_count()
        print(f"smoke: {ndev} CUDA device(s)")
        di = KlDeviceInfo()
        for i in range(ndev):
            if lib.kl_device_query(i, ctypes.byref(di), ctypes.byref(err)) == 0:
                print(f"smoke: device {i} {di.name.decode()}: sm={di.sm} sms={di.n_sm} "
                      f"graphs={di.has_graphs} vram={di.vram_total >> 20}MB")

        mdl = ctypes.c_void_p()
        rc = lib.kl_model_load(model.encode(), ctypes.byref(opt),
                               ctypes.byref(mdl), ctypes.byref(err))
        if rc != 0:
            sys.exit(f"smoke: kl_model_load failed: {rc} {err.msg.decode()}")
        vocab = lib.kl_model_n_vocab(mdl)
        print(f"smoke: loaded {model}: vocab={vocab} gpu={lib.kl_model_on_gpu(mdl)}")

        sopt = KlSessionOpts()
        a = ctypes.c_void_p()
        b = ctypes.c_void_p()
        if lib.kl_session_new(mdl, ctypes.byref(sopt), ctypes.byref(a), ctypes.byref(err)):
            sys.exit(f"smoke: session A failed: {err.msg.decode()}")
        if lib.kl_session_new(mdl, ctypes.byref(sopt), ctypes.byref(b), ctypes.byref(err)):
            sys.exit(f"smoke: session B failed: {err.msg.decode()}")
        if lib.kl_session_pos(a) != 0 or lib.kl_session_pos(b) != 0:
            sys.exit("smoke: fresh session has non-zero position")
        lib.kl_session_free(a)
        lib.kl_session_free(b)
        lib.kl_model_unref(mdl)
        print("smoke: model + two sessions OK")
    else:
        print("smoke: KLLM_MODEL unset, skipped model load")

    print("smoke: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
