// test_op_registry — operation contracts stay complete, honest and linked to
// the trusted kernel manifest and format table.
#include "op_registry.h"
#include "format_contracts.h"
#include "kernel_manifest.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static int fails;
static void check(int ok, const char *what) {
    printf("%-68s %s\n", what, ok ? "OK" : "FAIL");
    if (!ok) fails++;
}

static int is_op_id(const char *s) {
    if (!s || !*s) return 0;
    for (; *s; s++)
        if (!(islower((unsigned char)*s) || isdigit((unsigned char)*s) ||
              *s == '_'))
            return 0;
    return 1;
}

int main(void) {
    int n = kllm_op_count();
    check(n >= 15, "registry covers the current native operation families");
    check(kllm_op_at(-1) == NULL && kllm_op_at(n) == NULL,
          "bounds are enforced");

    int dup = 0;
    int fam_seen[KLLM_OP_FAMILY_N] = { 0 };
    for (int i = 0; i < n; i++) {
        const KllmOpInfo *o = kllm_op_at(i);
        check(o && is_op_id(o->id), "id is a lowercase stable identifier");
        check(o && o->semantics && *o->semantics && o->note && *o->note,
              "semantics and note are set");
        check(o && o->family >= 0 && o->family < KLLM_OP_FAMILY_N,
              "family is valid");
        if (o && o->family >= 0 && o->family < KLLM_OP_FAMILY_N)
            fam_seen[o->family] = 1;
        check(o && o->flags != 0, "flags describe at least one backend");
        check(o && ((o->flags & KLLM_OP_F_CPU_REF) != 0) == (o->cpu_ref != NULL),
              "cpu_ref is present exactly when CPU_REF is flagged");
        check(o && ((o->flags & KLLM_OP_F_GPU_PTX) != 0) == (o->gpu_pack != NULL),
              "gpu_pack is present exactly when GPU_PTX is flagged");
        check(o && (o->weight_fmt_mask == 0 ||
                    (o->flags & KLLM_OP_F_QUANT) != 0),
              "format mask is only used by quantised operations");
        int mask_ok = 1;
        if (o) {
            for (int q = 0; q < QF_NFMT; q++) {
                if (!(o->weight_fmt_mask & (1u << q))) continue;
                if (!kllm_format_for_weight((qfmt_t)q)) mask_ok = 0;
            }
            if (o->weight_fmt_mask & ~((1u << QF_NFMT) - 1)) mask_ok = 0;
        }
        check(mask_ok, "format mask only names weight contracts");
        for (int j = 0; j < i; j++) {
            const KllmOpInfo *g = kllm_op_at(j);
            if (g && o && !strcmp(g->id, o->id)) dup++;
        }
        check(o && kllm_op_find(o->id) == o, "lookup finds its own record");
    }
    check(!dup, "no duplicate operation id");
    for (int f = 0; f < KLLM_OP_FAMILY_N; f++)
        check(fam_seen[f], "every operation family has a contract");

    check(kllm_op_find(NULL) == NULL && kllm_op_find("") == NULL &&
          kllm_op_find("no-such-op") == NULL,
          "lookup rejects NULL, empty and unknown ids");
    const KllmOpInfo *gemv = kllm_op_find("gemv");
    check(gemv && gemv->family == KLLM_OP_FAMILY_LLM &&
          (gemv->flags & KLLM_OP_F_QUANT) &&
          gemv->weight_fmt_mask == ((1u << QF_NFMT) - 1),
          "gemv advertises every weight format");
    check(kllm_op_find("paged_attention") &&
          kllm_op_find("paged_attention")->family == KLLM_OP_FAMILY_ATTN &&
          kllm_op_find("gdn") &&
          kllm_op_find("gdn")->family == KLLM_OP_FAMILY_GDN &&
          kllm_op_find("layernorm") &&
          kllm_op_find("layernorm")->family == KLLM_OP_FAMILY_ONNX,
          "representative operations are in the right families");

    // Every trusted kernel candidate must point at a known operation whose
    // format contract covers the candidate's format mask.
    for (int i = 0; i < KLLM_KERNEL_CANDIDATE_N; i++) {
        const KernelCandidate *c = &kllm_kernel_candidates[i];
        const KllmOpInfo *o = kllm_op_find(c->op);
        check(c->id && *c->id && o != NULL,
              "kernel candidate names a registered operation");
        check(o && (o->flags & KLLM_OP_F_GPU_PTX) && o->gpu_pack &&
              !strcmp(o->gpu_pack, "gemv"),
              "gemv candidate uses the gemv device pack");
        check(o && (c->fmt_mask & ~o->weight_fmt_mask) == 0,
              "candidate formats are a subset of the operation contract");
    }

    for (int f = 0; f < KLLM_OP_FAMILY_N; f++) {
        const char *name = kllm_op_family_name((KllmOpFamily)f);
        check(name && *name && strcmp(name, "unknown") != 0,
              "family has a printable name");
    }
    check(!strcmp(kllm_op_family_name(KLLM_OP_FAMILY_N), "unknown"),
          "unknown family is reported as unknown");

    printf(fails ? "test_op_registry: %d failure(s)\n"
                 : "test_op_registry: all checks passed\n", fails);
    return fails ? 1 : 0;
}
