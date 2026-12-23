// device_provider.c — see device_provider.h.
#include "device_provider.h"
#include <string.h>

static const KllmDeviceProvider k_providers[] = {
    {
        "cpu", "CPU reference", "implemented", "static", "none", "none",
        "none",
        KLLM_PROVIDER_F_CPU_REF,
        "scalar/ISA-specialised CPU kernels and ONNX graph executor"
    },
    {
        "native_ptx", "CUDA PTX driver", "implemented",
        "libcuda.so.1 (Linux), nvcuda.dll (Windows)", "ptx", "sm",
        "gpu+pci+sm+n_sm+driver+kernel_hash+schema+platform",
        KLLM_PROVIDER_F_CPU_REF | KLLM_PROVIDER_F_GPU_KERNEL |
        KLLM_PROVIDER_F_EXTERNAL_PACK,
        "frozen/generated PTX packs selected per slot and card profile"
    },
};
#define K_PROVIDER_N ((int)(sizeof k_providers / sizeof k_providers[0]))

int kllm_provider_count(void) { return K_PROVIDER_N; }

const KllmDeviceProvider *kllm_provider_at(int i) {
    return i >= 0 && i < K_PROVIDER_N ? &k_providers[i] : NULL;
}

const KllmDeviceProvider *kllm_provider_find(const char *id) {
    if (!id || !*id) return NULL;
    for (int i = 0; i < K_PROVIDER_N; i++)
        if (!strcmp(k_providers[i].id, id)) return &k_providers[i];
    return NULL;
}

int kllm_provider_is_kernel_backend(const char *id) {
    const KllmDeviceProvider *p = kllm_provider_find(id);
    return p && (p->flags & KLLM_PROVIDER_F_GPU_KERNEL) != 0;
}
