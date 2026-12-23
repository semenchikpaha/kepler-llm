// device_provider.h — cold-path contract for execution backends.
//
// The engine executes on a CPU reference and a CUDA PTX backend today. Future
// providers (ROCm/HIP, NPU runtimes, other accelerators) plug in through a
// trusted descriptor here plus a matching kernel-candidate provider id in
// include/kernel_manifest.h. This table is metadata: it states what a backend
// supplies (runtime, external pack, cache identity fields) and lets tools and
// tests reject unknown or not-yet-implemented providers. Hot dispatch remains
// compile-time specialised kernels.
#ifndef KLLM_DEVICE_PROVIDER_H
#define KLLM_DEVICE_PROVIDER_H

#define KLLM_PROVIDER_F_CPU_REF       (1u << 0)  // can serve as numerical reference
#define KLLM_PROVIDER_F_GPU_KERNEL    (1u << 1)  // accelerates kernels on a device
#define KLLM_PROVIDER_F_EXTERNAL_PACK (1u << 2)  // ships prebuilt kernels outside the binary

typedef struct {
    const char *id;             // stable provider id, e.g. "cpu", "native_ptx"
    const char *label;          // human-readable name
    const char *status;         // "implemented" (no speculative entries)
    const char *runtime;        // loaded library/runtime, "static" for CPU
    const char *pack;           // "none" or external kernel pack kind ("ptx")
    const char *arch_field;     // device architecture field used by tuning, "none" for CPU
    const char *cache_identity; // fields of the autotune cache envelope this provider needs
    unsigned flags;
    const char *note;
} KllmDeviceProvider;

int kllm_provider_count(void);
const KllmDeviceProvider *kllm_provider_at(int i);
const KllmDeviceProvider *kllm_provider_find(const char *id);

// 1 when `id` names an implemented provider that can run GPU kernel
// candidates (used to validate kernel_manifest provider strings).
int kllm_provider_is_kernel_backend(const char *id);

#endif
