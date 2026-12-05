// test_fmt.c — validate + benchmark the universal quant GEMV kernels on real GGUF tensors.
#include "clocksub.h"
#include "gguf.h"
#include "qfmt.h"
#include "gpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>

static double now_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec*1000.0 + ts.tv_nsec/1e6; }

// bytes actually read from memory by one GEMV of this tensor
static double tensor_bytes(const QTensor *t) {
    double nb = t->nb;
    // Scales are fp16 (2 bytes each), and Q4_K/Q5_K keep a second fp16
    // min/scale plane. Counting 4 bytes per plane inflated every bandwidth
    // figure by 7-20% and made the printed GB/s disagree with the budget.
    switch (t->fmt) {
        case QF_Q4:  return t->M * nb * 2 + t->M * nb * 16 + t->K * 4.0 + t->M * 4.0;
        case QF_Q4K: return t->M * nb * 4 + t->M * nb * 16 + t->K * 4.0 + t->M * 4.0;
        case QF_Q5K: return t->M * nb * 4 + (double)t->M * t->K + t->K * 4.0 + t->M * 4.0;
        case QF_Q6K: return t->M * nb * 2 + (double)t->M * t->K + t->K * 4.0 + t->M * 4.0;
        case QF_Q8:  return t->M * nb * 2 + (double)t->M * t->K + t->K * 4.0 + t->M * 4.0;
        default: return 0;
    }
}

static int run_one(const char *path, const char *tname, int iters, int R, int W) {
    GgufFile g;
    if (gguf_open(&g, path)) return 1;
    GgufTensor *t = gguf_find(&g, tname);
    if (!t) { printf("%-28s NOT FOUND\n", tname); gguf_close(&g); return 1; }
    int K = (int)t->dims[0], M = t->nd > 1 ? (int)t->dims[1] : 1;
    QTensor q;
    double t0 = now_ms();
    if (qf_repack(&q, t->type, gguf_tensor_data(&g, t), M, K)) return 1;
    double repack_ms = kllm_dt_ms(t0);

    GpuTensor gt;
    if (gpu_upload(&gt, &q)) { printf("%-28s upload: %s\n", tname, gpu_last_error()); return 1; }

    float *x = malloc((size_t)K * 4), *y = malloc((size_t)q.Mp * 4), *ref = malloc((size_t)q.Mp * 4);
    uint32_t seed = 12345;
    for (int i = 0; i < K; i++) { seed = seed*1664525u + 1013904223u; x[i] = (float)((int)(seed % 2000) - 1000) * 0.0005f; }

    t0 = now_ms();
    qf_gemv_cpu_ref(&q, x, ref);
    double cpu_ms = kllm_dt_ms(t0);

    gpu_gemv_sync(&gt, x, y);
    double maxrel = 0; int worst = -1;
    for (int i = 0; i < M; i++) {
        double d = fabs((double)y[i] - ref[i]), s = fabs((double)ref[i]) + 1.0;
        if (d / s > maxrel) { maxrel = d / s; worst = i; }
    }
    double ms = gpu_bench(&gt, iters);
    double bytes = tensor_bytes(&q);
    printf("%-26s %-5s M=%-6d K=%-5d  gpu=%8.3f ms  %6.2f GB/s  %5.1f G weights/s  relerr=%.2e  repack=%.0fms  %s\n",
           tname, qf_name(q.fmt), M, K, ms, bytes * 1e-9 / (ms * 1e-3),
           (double)M * K / (ms * 1e6), maxrel, repack_ms,
           maxrel < 3e-3 ? "OK" : "MISMATCH");
    if (maxrel >= 3e-3) printf("    worst row %d: gpu=%g ref=%g\n", worst, y[worst], ref[worst]);

    free(x); free(y); free(ref);
    gpu_free_tensor(&gt); qf_free(&q); gguf_close(&g);
    return 0;
}

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "/home/semen4ik/models/Qwen3.5-0.8B-MTP-Q4_K_M.gguf";
    int iters = argc > 2 ? atoi(argv[2]) : 20;
    int R = argc > 3 ? atoi(argv[3]) : 4;
    int W = argc > 4 ? atoi(argv[4]) : 4;
    if (gpu_init()) { fprintf(stderr, "gpu_init: %s\n", gpu_last_error()); return 1; }
    gpu_set_launch(R, W);

    const char *names[] = {
        "blk.0.ffn_gate.weight",   // Q4_K
        "blk.0.ffn_up.weight",     // Q4_K
        "blk.0.ffn_down.weight",   // Q6_K
        "blk.0.attn_qkv.weight",   // Q6_K
        "blk.0.ssm_out.weight",    // Q5_K
        "blk.3.attn_q.weight",     // Q4_K (full attention layer)
        "blk.3.attn_output.weight",// Q4_K
        "blk.24.nextn.eh_proj.weight", // Q8_0
        "token_embd.weight",       // Q6_K (LM head, tied)
    };
    if (gpu_alloc_xy(8192, 262144)) { fprintf(stderr, "alloc: %s\n", gpu_last_error()); return 1; }
    if (argc > 5) { return run_one(path, argv[5], iters, R, W); }
    for (size_t i = 0; i < sizeof(names)/sizeof(names[0]); i++) run_one(path, names[i], iters, R, W);
    return 0;
}
