// resolved_plan.c — see resolved_plan.h.
#include "resolved_plan.h"

#include "device_provider.h"
#include "format_contracts.h"
#include "kernel_manifest.h"
#include "op_registry.h"

#include <stdio.h>
#include <string.h>

static const KernelCandidate *default_for_op(const char *op) {
    const KernelCandidate *first = NULL;
    for (int i = 0; i < KLLM_KERNEL_CANDIDATE_N; i++) {
        const KernelCandidate *c = &kllm_kernel_candidates[i];
        if (strcmp(c->op, op)) continue;
        if (c->is_default) return c;
        if (!first) first = c;
    }
    return first;
}

int kllm_binding_resolve(KllmKernelBinding *b, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!b || !b->op || !*b->op) {
        if (err && cap) snprintf(err, cap, "%s", "operation id is required");
        return -1;
    }
    const KllmOpInfo *op = kllm_op_find(b->op);
    if (!op) {
        if (err && cap) snprintf(err, cap, "unknown operation '%s'", b->op);
        return -1;
    }
    if (b->fmt < 0 || b->fmt >= QF_NFMT ||
        !kllm_format_for_weight(b->fmt)) {
        if (err && cap) snprintf(err, cap, "unknown weight format %d", (int)b->fmt);
        return -1;
    }
    const KernelCandidate *cand = NULL;
    if (b->kernel && *b->kernel) {
        cand = kllm_kernel_candidate(b->kernel);
        if (!cand) {
            if (err && cap) snprintf(err, cap, "unknown kernel candidate '%s'",
                                     b->kernel);
            return -1;
        }
    } else {
        cand = default_for_op(op->id);
        if (!cand) {
            if (err && cap) snprintf(err, cap,
                                     "no kernel candidate for operation '%s'",
                                     op->id);
            return -1;
        }
    }
    if (!cand->op || strcmp(cand->op, op->id)) {
        if (err && cap) snprintf(err, cap,
                                 "kernel '%s' implements '%s', not '%s'",
                                 cand->id, cand->op ? cand->op : "?", op->id);
        return -1;
    }
    if (!kllm_provider_is_kernel_backend(cand->provider)) {
        if (err && cap) snprintf(err, cap,
                                 "provider '%s' is not an implemented kernel backend",
                                 cand->provider ? cand->provider : "?");
        return -1;
    }
    if ((op->flags & KLLM_OP_F_QUANT) && op->weight_fmt_mask &&
        !(op->weight_fmt_mask & (1u << b->fmt))) {
        if (err && cap) snprintf(err, cap,
                                 "operation '%s' does not accept format %s",
                                 op->id, qf_name(b->fmt));
        return -1;
    }
    if (!kllm_kernel_candidate_supports(cand, b->fmt, b->sm, b->R, b->W)) {
        if (err && cap) snprintf(err, cap,
                                 "kernel '%s' does not support fmt=%s sm=%d R=%d W=%d",
                                 cand->id, qf_name(b->fmt), b->sm, b->R, b->W);
        return -1;
    }
    b->kernel = cand->id;
    return 0;
}
