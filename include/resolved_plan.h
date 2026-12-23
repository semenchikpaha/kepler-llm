// resolved_plan.h — cold-path validation of a concrete kernel binding.
//
// A profile row or cache row names an operation, a weight format, geometry
// (R/W), an optional trusted kernel candidate id and (when known) an SM. This
// layer resolves that request against the operation registry, the trusted
// kernel manifest and the provider table once, at bind/parse time. The hot
// path receives the resulting specialised kernel and never searches these
// tables per token.
#ifndef KLLM_RESOLVED_PLAN_H
#define KLLM_RESOLVED_PLAN_H

#include "qfmt.h"

typedef struct {
    const char *op;      // operation id from include/op_registry.h, required
    const char *kernel;  // candidate id from kernel_manifest.h; NULL = default for op
    qfmt_t fmt;          // weight format
    int sm;              // slot SM, or 0 when not known at parse time
    int R, W;            // rows-per-warp and warps-per-block
} KllmKernelBinding;

// Validate `b` and resolve `b->kernel` to the chosen candidate id (the input
// pointer may be replaced with the manifest's stable id). Returns 0 on
// success; -1 with a concrete reason in err on unknown op/candidate, an
// unimplemented provider, mismatched op or unsupported format/geometry/SM.
// The structure is validated again unchanged for every future provider; the
// hot kernel dispatch does not call this function.
int kllm_binding_resolve(KllmKernelBinding *b, char *err, size_t cap);

#endif
