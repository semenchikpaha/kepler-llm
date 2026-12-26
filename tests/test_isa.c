// test_isa.c — host ISA detection and dispatch contract.
//
// Cheap, model-free. Confirms that the CPUID layer reports a coherent level,
// that at_least is monotonic, and prints what a dispatcher may call here.
// The per-kernel bitwise check lives in test_gemv_cpu_b (single-row vs batched
// dot, same math); the SSE4.1 and AVX builds were also compared and match
// exactly (rel = 0).
//
//   test_isa                 # report + contract checks
//   test_isa --expect NAME   # assert the detected level is NAME (KLLM_CPU_ISA
//                            # can cap it; run in a fresh process to test that)
#include "cpu_isa.h"
#include "kl_platform.h"
#include "qfmt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const enum qf_isa levels[] = {
    QF_ISA_SCALAR, QF_ISA_SSE41, QF_ISA_AVX, QF_ISA_AVX2, QF_ISA_AVX512F
};

int main(int argc, char **argv) {
    enum qf_isa hw = qf_isa_detect();

    if (argc >= 3 && !strcmp(argv[1], "--expect")) {
        const char *got = qf_isa_name(hw);
        if (strcmp(got, argv[2])) {
            printf("  FAIL expect %s, got %s\n", argv[2], got);
            return 1;
        }
        printf("  expect %s: OK\n", argv[2]);
        return 0;
    }

    printf("  detected: %s (level %d)\n", qf_isa_name(hw), (int)hw);
    printf("  simd dot active: %s\n", qf_simd_active() ? "yes" : "no");
    printf("  avx2 dot active: %s\n", qf_avx2_active() ? "yes" : "no");
    printf("  avx1 dot active: %s\n", qf_avx1_active() ? "yes" : "no");
    printf("  worker threads: %d\n", qf_threads());

    int fail = 0;
    for (size_t i = 0; i < sizeof levels / sizeof *levels; i++) {
        enum qf_isa l = levels[i];
        const char *n = qf_isa_name(l);
        if (!n || !*n || !strcmp(n, "unknown")) {
            printf("  FAIL level %d has no name\n", (int)l);
            fail++;
        }
        int ok = qf_isa_at_least(l);
        int want = hw >= l;
        if (ok != want) {
            printf("  FAIL at_least(%s)=%d want %d\n", n, ok, want);
            fail++;
        }
    }

    // The worker pool is fixed at first GEMV use; later settings must not
    // change the dispatcher count without creating or retiring workers.
    kl_env_set("KLLM_THREADS", NULL);
    qf_set_threads(1);
    float weight = 3.0f, input = 2.0f, output = 0.0f;
    QTensor t = {0};
    t.fmt = QF_F32;
    t.M = t.Mp = t.K = 1;
    t.f32 = &weight;
    qf_gemv_cpu(&t, &input, &output);
    qf_set_threads(2);
    if (output != 6.0f || qf_threads() != 1) {
        printf("  FAIL thread pool size changed after initialization "
               "(output %.1f, threads %d)\n", output, qf_threads());
        fail++;
    }

    // This machine can only execute a kernel whose compile-time target is at
    // or below the detected level. Print the safe set for the log.
    printf("  dispatchable kernels:");
    for (size_t i = 0; i < sizeof levels / sizeof *levels; i++)
        if (hw >= levels[i]) printf(" %s", qf_isa_name(levels[i]));
    printf("\n");

    printf("%s\n", fail ? "ISA dispatch: FAIL" : "ISA dispatch: OK");
    return fail ? 1 : 0;
}
