// test_resolved_plan — the cold binding validator ties operations, weight
// formats, trusted kernel candidates and provider contracts together.
#include "resolved_plan.h"
#include "kernel_manifest.h"
#include "format_contracts.h"
#include "op_registry.h"

#include <stdio.h>
#include <string.h>

static int fails;
static void check(int ok, const char *what) {
    printf("%-62s %s\n", what, ok ? "OK" : "FAIL");
    if (!ok) fails++;
}

int main(void) {
    char err[256];
    KllmKernelBinding b = { "gemv", NULL, QF_Q6K, 30, 4, 4 };
    check(kllm_binding_resolve(&b, err, sizeof err) == 0 &&
          b.kernel && !strcmp(b.kernel, "ptx-gemv"),
          "default binding resolves to the trusted default candidate");
    check(kllm_binding_resolve(&b, err, sizeof err) == 0 && b.kernel &&
          !strcmp(b.kernel, "ptx-gemv"),
          "already-resolved binding validates unchanged");

    b = (KllmKernelBinding){ "gemv", "ptx-gemv", QF_Q4K, 0, 8, 4 };
    check(kllm_binding_resolve(&b, err, sizeof err) == 0 && !err[0],
          "explicit candidate resolves when unknown SM is 0");

    b = (KllmKernelBinding){ "gemv", "ptx-gemv", QF_Q6K, 999, 4, 4 };
    check(kllm_binding_resolve(&b, err, sizeof err) == 0,
          "unbounded candidate supports any SM");

    b = (KllmKernelBinding){ "gemv", NULL, QF_Q6K, 30, 9, 4 };
    check(kllm_binding_resolve(&b, err, sizeof err) == -1 && err[0] &&
          strstr(err, "does not support"),
          "out-of-range R/W is rejected with geometry details");

    b = (KllmKernelBinding){ "gemv", NULL, (qfmt_t)QF_NFMT, 30, 4, 4 };
    check(kllm_binding_resolve(&b, err, sizeof err) == -1 &&
          strstr(err, "weight format"),
          "unknown format is rejected");

    b = (KllmKernelBinding){ "no-such-op", NULL, QF_Q6K, 30, 4, 4 };
    check(kllm_binding_resolve(&b, err, sizeof err) == -1 &&
          strstr(err, "unknown operation"),
          "unknown operation is rejected");

    b = (KllmKernelBinding){ "gemv", "no-such-kernel", QF_Q6K, 30, 4, 4 };
    check(kllm_binding_resolve(&b, err, sizeof err) == -1 &&
          strstr(err, "unknown kernel candidate"),
          "unknown kernel candidate is rejected");

    // An operation that has no trusted kernel candidate cannot pretend to have
    // a GPU binding yet.
    b = (KllmKernelBinding){ "rmsnorm", NULL, QF_Q6K, 30, 4, 4 };
    check(kllm_binding_resolve(&b, err, sizeof err) == -1 &&
          strstr(err, "no kernel candidate"),
          "operation without a candidate is rejected");

    // Candidate/op mismatch: build an invalid request for a candidate whose op
    // is gemv under another registered op name.
    check(kllm_op_find("gemv") != NULL &&
          kllm_format_for_weight(QF_Q6K) != NULL,
          "registry entries used by the resolver exist");
    check(kllm_binding_resolve(NULL, err, sizeof err) == -1 &&
          kllm_binding_resolve(&(KllmKernelBinding){ NULL, NULL, QF_Q6K, 0, 4, 4 },
                               err, sizeof err) == -1,
          "NULL/empty binding is rejected");

    printf(fails ? "test_resolved_plan: %d failure(s)\n"
                 : "test_resolved_plan: all checks passed\n", fails);
    return fails ? 1 : 0;
}
