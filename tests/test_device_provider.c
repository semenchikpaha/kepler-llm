// test_device_provider — backend contracts stay honest: only implemented
// providers are listed, every trusted kernel candidate names one of them, and
// CPU/CUDA provider fields are complete enough for diagnostics and manifests.
#include "device_provider.h"
#include "kernel_manifest.h"

#include <stdio.h>
#include <string.h>

static int fails;
static void check(int ok, const char *what) {
    printf("%-62s %s\n", what, ok ? "OK" : "FAIL");
    if (!ok) fails++;
}

int main(void) {
    int n = kllm_provider_count();
    check(n >= 2, "provider table lists CPU and CUDA PTX");
    check(kllm_provider_at(-1) == NULL && kllm_provider_at(n) == NULL,
          "provider table bounds are enforced");
    check(kllm_provider_find(NULL) == NULL && kllm_provider_find("") == NULL &&
          kllm_provider_find("rocm-hip") == NULL &&
          kllm_provider_find("npu") == NULL,
          "future/unknown providers are not claimed as implemented");
    check(!kllm_provider_is_kernel_backend("rocm-hip") &&
          !kllm_provider_is_kernel_backend("cpu") &&
          !kllm_provider_is_kernel_backend(NULL),
          "only GPU-kernel backends pass the kernel-backend check");

    int dup = 0, has_cpu = 0, has_ptx = 0;
    for (int i = 0; i < n; i++) {
        const KllmDeviceProvider *p = kllm_provider_at(i);
        check(p && p->id && *p->id && p->label && *p->label &&
              p->status && !strcmp(p->status, "implemented"),
              "provider has id/label and implemented status");
        check(p && p->runtime && *p->runtime && p->pack && *p->pack &&
              p->arch_field && *p->arch_field && p->cache_identity &&
              *p->cache_identity && p->note && *p->note,
              "provider documents runtime, pack, arch and cache identity");
        check(p && kllm_provider_find(p->id) == p,
              "provider lookup finds its own id");
        if (!p) continue;
        if (!strcmp(p->id, "cpu")) {
            has_cpu = 1;
            check((p->flags & KLLM_PROVIDER_F_CPU_REF) &&
                  !(p->flags & KLLM_PROVIDER_F_GPU_KERNEL) &&
                  !(p->flags & KLLM_PROVIDER_F_EXTERNAL_PACK),
                  "CPU provider is reference-only");
        }
        if (!strcmp(p->id, "native_ptx")) {
            has_ptx = 1;
            check((p->flags & KLLM_PROVIDER_F_GPU_KERNEL) &&
                  (p->flags & KLLM_PROVIDER_F_EXTERNAL_PACK) &&
                  !strcmp(p->arch_field, "sm") &&
                  strstr(p->cache_identity, "kernel_hash") &&
                  strstr(p->cache_identity, "platform"),
                  "CUDA PTX provider declares pack, sm and full cache envelope");
        }
        for (int j = 0; j < i; j++) {
            const KllmDeviceProvider *g = kllm_provider_at(j);
            if (g && !strcmp(g->id, p->id)) dup++;
        }
    }
    check(has_cpu && has_ptx, "both current providers are present");
    check(!dup, "provider ids are unique");

    int candidates = 0;
    for (int i = 0; i < KLLM_KERNEL_CANDIDATE_N; i++) {
        const KernelCandidate *c = &kllm_kernel_candidates[i];
        check(c->provider && kllm_provider_is_kernel_backend(c->provider),
              "kernel candidate names an implemented GPU provider");
        candidates++;
    }
    check(candidates >= 1, "kernel candidate table is not empty");
    check(!strcmp(KLLM_KERNEL_PROVIDER_PTX, "native_ptx"),
          "kernel manifest PTX provider id matches the provider table");

    printf(fails ? "test_device_provider: %d failure(s)\n"
                 : "test_device_provider: all checks passed\n", fails);
    return fails ? 1 : 0;
}
