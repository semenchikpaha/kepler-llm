// kernel_manifest.h — trusted catalog of kernel candidates a profile/cache may
// select. External JSON is data-only: it can reference an id from this table,
// never PTX paths, symbol names or raw instructions. New backends (CUTLASS,
// cuBLASLt, another PTX family) extend this trusted table; the hot path still
// executes the resolved candidate directly.
#ifndef KLLM_KERNEL_MANIFEST_H
#define KLLM_KERNEL_MANIFEST_H
#include "qfmt.h"

#include <string.h>

#define KLLM_KERNEL_MANIFEST_VERSION 1
#define KLLM_KERNEL_PROVIDER_PTX "native_ptx"

typedef struct {
    const char *id;        // stable id used by profiles and autotune caches
    const char *provider;  // backend family, e.g. native_ptx / cutlass / cublaslt
    const char *op;        // operation family, currently "gemv"
    int min_sm, max_sm;    // inclusive; 0 means unbounded on that side
    unsigned fmt_mask;     // bit (1u << qfmt_t) for each supported format
    int r_min, r_max;      // allowed rows-per-warp range
    int w_min, w_max;      // allowed warps-per-block range
    int is_default;        // fallback candidate when a row names none
} KernelCandidate;

static const KernelCandidate kllm_kernel_candidates[] = {
    // The existing frozen/generated PTX GEMV family. It is the default across
    // all supported formats and architectures; R/W are still validated per row.
    {
        "ptx-gemv", KLLM_KERNEL_PROVIDER_PTX, "gemv",
        0, 0,
        (1u << QF_Q4) | (1u << QF_Q4K) | (1u << QF_Q5K) |
        (1u << QF_Q6K) | (1u << QF_Q8) | (1u << QF_F32),
        1, 8, 1, 8, 1
    },
};
#define KLLM_KERNEL_CANDIDATE_N \
    ((int)(sizeof kllm_kernel_candidates / sizeof kllm_kernel_candidates[0]))

static inline const KernelCandidate *kllm_kernel_candidate(const char *id) {
    if (!id || !*id) return NULL;
    for (int i = 0; i < KLLM_KERNEL_CANDIDATE_N; i++)
        if (!strcmp(id, kllm_kernel_candidates[i].id))
            return &kllm_kernel_candidates[i];
    return NULL;
}

static inline const KernelCandidate *kllm_kernel_default_candidate(void) {
    for (int i = 0; i < KLLM_KERNEL_CANDIDATE_N; i++)
        if (kllm_kernel_candidates[i].is_default)
            return &kllm_kernel_candidates[i];
    return KLLM_KERNEL_CANDIDATE_N ? &kllm_kernel_candidates[0] : NULL;
}

// sm <= 0 means "architecture not known yet" (schema validation); callers
// applying a rule to a live slot pass the slot's real sm.
static inline int kllm_kernel_candidate_supports(const KernelCandidate *c,
                                                 qfmt_t f, int sm,
                                                 int R, int W) {
    if (!c || f < 0 || f >= QF_NFMT) return 0;
    if (!(c->fmt_mask & (1u << f))) return 0;
    if (sm > 0 && c->min_sm && sm < c->min_sm) return 0;
    if (sm > 0 && c->max_sm && sm > c->max_sm) return 0;
    if (R < c->r_min || R > c->r_max) return 0;
    if (W < c->w_min || W > c->w_max) return 0;
    return 1;
}

#endif
