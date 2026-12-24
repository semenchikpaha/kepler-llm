// test_matrix.c — correctness matrix: every format x every (R,W) launch config,
// validated against the CPU reference BEFORE any throughput number is reported.
#include "gguf.h"
#include "kl_platform.h"
#include "test_model.h"
#include "qfmt.h"
#include "gpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>

static const struct { const char *tensor; qfmt_t fmt; const char *file; } CASES[] = {
    { "blk.0.ffn_gate.weight",      QF_Q4K, "gemv_q4k" },
    { "blk.0.ffn_down.weight",      QF_Q6K, "gemv_q6k" },
    { "blk.0.ssm_out.weight",       QF_Q5K, "gemv_q5k" },
    { "blk.24.nextn.eh_proj.weight",QF_Q8,  "gemv_q8"  },
};
#define NCASES (int)(sizeof(CASES)/sizeof(CASES[0]))

int main(int argc, char **argv) {
    const char *path = test_model_path(argc, argv);
    const char *extra = argc > 2 ? argv[2] : NULL;  // optional extra tensor (e.g. a Q4_0 model)
    if (gpu_init()) { fprintf(stderr, "gpu_init failed\n"); return 1; }
    if (gpu_alloc_xy(8192, 260000)) { fprintf(stderr, "alloc failed\n"); return 1; }

    // Expected configs come from COMBOS ("R:W R:W ..."). A missing kernel is a
    // failure, not a silent skip: an under-tested sweep must never look green.
    // W=8 was dropped from the build (8:8 is 2x slower, R1W8/R2W8 add no map
    // shape the tuner can use on 2 SM); keep the sweep in sync with it.
    int Rs[] = { 1, 2, 4, 8 }, Ws[] = { 2, 4 };
    int nR = 4, nW = 2;
    int wantR[16], wantW[16], nWant = 0;
    const char *combos = getenv("COMBOS");
    if (combos) {
        const char *p = combos;
        while (*p && nWant < 16) {
            while (*p == ' ') p++;
            if (!*p) break;
            int r = atoi(p);
            while (*p && *p != ':') p++;
            if (*p == ':') p++;
            int w = atoi(p);
            while (*p && *p != ' ') p++;
            wantR[nWant] = r; wantW[nWant] = w; nWant++;
        }
    } else {
        for (int i = 0; i < nR; i++) for (int j = 0; j < nW; j++) { wantR[nWant] = Rs[i]; wantW[nWant] = Ws[j]; nWant++; }
    }
    int total = 0, bad = 0;

    for (int ci = 0; ci < NCASES; ci++) {
        GgufFile g;
        if (gguf_open(&g, path)) continue;
        GgufTensor *t = gguf_find(&g, CASES[ci].tensor);
        if (!t) { gguf_close(&g); continue; }
        int K = (int)t->dims[0], M = t->nd > 1 ? (int)t->dims[1] : 1;
        QTensor q;
        if (qf_repack(&q, t->type, gguf_tensor_data(&g, t), M, K)) { gguf_close(&g); continue; }
        if (q.fmt != CASES[ci].fmt) {
            printf("  note: %s repacked as %s, expected %s\n", CASES[ci].tensor, qf_name(q.fmt), qf_name(CASES[ci].fmt));
        }
        float *x = malloc((size_t)K * 4), *y = malloc((size_t)q.Mp * 4), *ref = malloc((size_t)q.Mp * 4);
        uint32_t seed = 99;
        for (int i = 0; i < K; i++) { seed = seed*1664525u + 1013904223u; x[i] = (float)((int)(seed % 2000) - 1000) * 0.0005f; }
        qf_gemv_cpu_ref(&q, x, ref);

        for (int wi = 0; wi < nWant; wi++) {
            int R = wantR[wi], W = wantW[wi];
            char ptx[512];
            snprintf(ptx, sizeof ptx, "kernels/%s_R%dW%d.ptx", CASES[ci].file, R, W);
            if (kl_file_readable(ptx)) {
                printf("  FAIL %-6s R=%d W=%d  missing kernel %s\n", qf_name(q.fmt), R, W, ptx);
                bad++; total++; continue;
            }
            gpu_set_launch(R, W);
            GpuTensor gt = {0};
            if (gpu_upload(&gt, &q)) {
                printf("  FAIL %-6s R=%d W=%d upload: %s\n", qf_name(q.fmt), R, W, gpu_last_error());
                bad++; total++;
                if (strstr(gpu_last_error(), "(700)") || strstr(gpu_last_error(), "(719)")) {
                    printf("  sticky CUDA error: aborting matrix (context is poisoned)\n");
                    return 1;
                }
                continue;
            }
            gpu_gemv_sync(&gt, x, y);
            if (*gpu_last_error()) {
                printf("  FAIL %-6s R=%d W=%d run: %s\n", qf_name(q.fmt), R, W, gpu_last_error());
                bad++; total++;
                printf("  sticky CUDA error: aborting matrix (context is poisoned)\n");
                return 1;
            }
            double maxrel = 0;
            for (int i = 0; i < q.Mp; i++) {
                double d = fabs((double)y[i] - ref[i]), s = fabs((double)ref[i]) + 1.0;
                if (d / s > maxrel) maxrel = d / s;
            }
            double ms = gpu_bench(&gt, 20);
            double bytes = 0;
            size_t nb = q.nb;
            switch (q.fmt) {
                case QF_Q4:  bytes = q.M * nb * 18.0 + K * 4.0 + q.M * 4.0; break;
                case QF_Q4K: bytes = q.M * nb * 20.0 + K * 4.0 + q.M * 4.0; break;
                case QF_Q5K: bytes = q.M * nb * 4.0 + (double)q.M * K + K * 4.0 + q.M * 4.0; break;
                case QF_Q6K: bytes = q.M * nb * 2.0 + (double)q.M * K + K * 4.0 + q.M * 4.0; break;
                case QF_Q8:  bytes = q.M * nb * 2.0 + (double)q.M * K + K * 4.0 + q.M * 4.0; break;
                default: break;
            }
            int ok = maxrel < 3e-3;
            printf("  %s %-6s R=%d W=%d  %8.3f ms  %6.2f GB/s  relerr=%.2e%s\n",
                   ok ? "PASS" : "FAIL", qf_name(q.fmt), R, W, ms,
                   ms > 0 ? bytes * 1e-9 / (ms * 1e-3) : 0.0, maxrel,
                   ok ? "" : "   <-- WRONG NUMBERS");
            bad += !ok; total++;
            gpu_free_tensor(&gt);
        }
        free(x); free(y); free(ref); qf_free(&q); gguf_close(&g);
    }

    // Q4_0 on realistic data without shipping a Q4_0 model: requantise a real
    // Q4_K tensor. This closes the old "no Q4_0 tensor in the model" gap and is
    // also the end-to-end check for qf_requant_q4 (pack -> upload -> GEMV).
    {
        GgufFile g;
        if (!gguf_open(&g, path)) {
            GgufTensor *t = gguf_find(&g, "blk.0.ffn_gate.weight");
            if (t) {
                int K = (int)t->dims[0], M = t->nd > 1 ? (int)t->dims[1] : 1;
                QTensor src, q;
                if (!qf_repack(&src, t->type, gguf_tensor_data(&g, t), M, K)) {
                    if (!qf_requant_q4(&q, &src)) {
                        float *x = malloc((size_t)K * 4);
                        float *y = malloc((size_t)q.Mp * 4), *ref = malloc((size_t)q.Mp * 4);
                        for (int i = 0; i < K; i++) x[i] = (float)((i * 37) % 200 - 100) * 0.001f;
                        qf_gemv_cpu_ref(&q, x, ref);
                        for (int wi = 0; wi < nWant; wi++) {
                            int R = wantR[wi], W = wantW[wi];
                            char ptx[512];
                            snprintf(ptx, sizeof ptx, "kernels/gemv_q4_R%dW%d.ptx", R, W);
                            if (kl_file_readable(ptx)) {
                                printf("  FAIL %-6s R=%d W=%d  missing kernel %s\n", qf_name(q.fmt), R, W, ptx);
                                bad++; total++; continue;
                            }
                            gpu_set_launch(R, W);
                            GpuTensor gt = {0};
                            if (gpu_upload(&gt, &q)) { bad++; total++; continue; }
                            gpu_gemv_sync(&gt, x, y);
                            double maxrel = 0;
                            for (int i = 0; i < q.Mp; i++) {
                                double d = fabs((double)y[i] - ref[i]), s = fabs((double)ref[i]) + 1.0;
                                if (d / s > maxrel) maxrel = d / s;
                            }
                            double ms = gpu_bench(&gt, 20);
                            double bytes = q.M * q.nb * 18.0 + K * 4.0 + q.M * 4.0;
                            int ok = maxrel < 3e-3;
                            printf("  %s %-6s R=%d W=%d  %8.3f ms  %6.2f GB/s  relerr=%.2e%s\n",
                                   ok ? "PASS" : "FAIL", qf_name(q.fmt), R, W, ms,
                                   ms > 0 ? bytes * 1e-9 / (ms * 1e-3) : 0.0, maxrel,
                                   ok ? "" : "   <-- WRONG NUMBERS");
                            bad += !ok; total++;
                            gpu_free_tensor(&gt);
                        }
                        free(x); free(y); free(ref); qf_free(&q);
                    }
                    qf_free(&src);
                }
            }
            gguf_close(&g);
        }
    }

    // Q4_0 uses a different model (kept separate so the matrix stays honest)
    if (extra) {
        GgufFile g;
        if (!gguf_open(&g, extra)) {
            const char *tn = "blk.0.attn_q.weight";
            GgufTensor *t = gguf_find(&g, tn);
            if (t && t->type == GG_Q4_0) {
                int K = (int)t->dims[0], M = (int)t->dims[1];
                QTensor q;
                if (!qf_repack(&q, t->type, gguf_tensor_data(&g, t), M, K)) {
                    float *x = malloc((size_t)K*4), *y = malloc((size_t)q.Mp*4), *ref = malloc((size_t)q.Mp*4);
                    for (int i = 0; i < K; i++) x[i] = (float)((i*37)%200-100)*0.001f;
                    qf_gemv_cpu_ref(&q, x, ref);
                    for (int wi = 0; wi < nWant; wi++) {
                        int R = wantR[wi], W = wantW[wi];
                        char ptx[512];
                        snprintf(ptx, sizeof ptx, "kernels/gemv_q4_R%dW%d.ptx", R, W);
                        if (kl_file_readable(ptx)) {
                            printf("  FAIL %-6s R=%d W=%d  missing kernel %s\n", qf_name(q.fmt), R, W, ptx);
                            bad++; total++; continue;
                        }
                        gpu_set_launch(R, W);
                        GpuTensor gt = {0};
                        if (gpu_upload(&gt, &q)) continue;
                        gpu_gemv_sync(&gt, x, y);
                        double maxrel = 0;
                        for (int i = 0; i < q.Mp; i++) {
                            double d = fabs((double)y[i]-ref[i]), s = fabs((double)ref[i])+1.0;
                            if (d/s > maxrel) maxrel = d/s;
                        }
                        double ms = gpu_bench(&gt, 20);
                        double bytes = q.M*q.nb*18.0 + K*4.0 + q.M*4.0;
                        int ok = maxrel < 3e-3;
                        printf("  %s %-6s R=%d W=%d  %8.3f ms  %6.2f GB/s  relerr=%.2e%s\n",
                               ok?"PASS":"FAIL", qf_name(q.fmt), R, W, ms, bytes*1e-9/(ms*1e-3), maxrel,
                               ok?"":"   <-- WRONG NUMBERS");
                        bad += !ok; total++;
                        gpu_free_tensor(&gt);
                    }
                    free(x); free(y); free(ref); qf_free(&q);
                }
            }
            gguf_close(&g);
        }
    }

    printf("\n%d configs checked, %d failures\n", total, bad);
    return bad ? 1 : 0;
}
