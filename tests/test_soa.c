// test_soa.c — SoA-8 parity gate for Q4_0 / Q4_K / Q6_K.
//
// For each format: upload the tensor as SoA-8, check B=1 (single-token), all
// narrow batches B=2..8 via gpu_gemv_b_dev, and B=64 via the tiled GEMM against
// the CPU reference and the same tensor uploaded row-major (KLLM_NO_*_SOA).
//
//   test_soa [model.gguf]
#include "gguf.h"
#include "kl_platform.h"
#include "test_model.h"
#include "qfmt.h"
#include "gpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

static void set_env(const char *key, const char *val) {
#if defined(_WIN32)
    _putenv_s(key, val);
#else
    setenv(key, val, 1);
#endif
}

static void unset_env(const char *key) {
#if defined(_WIN32)
    _putenv_s(key, "");
#else
    unsetenv(key);
#endif
}

static int check_close(const float *a, const float *b, int M, int B,
                       double tol, double *worst) {
    double w = 0;
    for (int t = 0; t < B; t++)
        for (int i = 0; i < M; i++) {
            double d = fabs((double)a[(size_t)t * M + i] - b[(size_t)t * M + i]);
            double s = fabs((double)b[(size_t)t * M + i]) + 1.0;
            if (d / s > w) w = d / s;
        }
    if (worst) *worst = w;
    return w < tol;
}

static int run_batched(GpuTensor *gt, const float *x, float *y, int K, int M, int B) {
    unsigned long long dx = 0, dy = 0;
    if (gpu_mem_alloc((size_t)K * 4 * B, &dx) ||
        gpu_mem_alloc((size_t)M * 4 * B, &dy)) return -1;
    gpu_mem_h2d(dx, x, (size_t)K * 4 * B);
    int r = gpu_gemv_b_dev(gt, dx, dy, B);
    gpu_ctx_sync();
    if (r == 0 && *gpu_last_error()) r = -1;
    if (r == 0) gpu_mem_d2h(y, dy, (size_t)M * 4 * B);
    gpu_mem_free(dx); gpu_mem_free(dy);
    return r;
}

int main(int argc, char **argv) {
    const char *path = test_model_path(argc, argv);
    if (gpu_init()) { fprintf(stderr, "gpu_init: %s\n", gpu_last_error()); return 1; }
    if (gpu_alloc_xy(8192, 260000)) { fprintf(stderr, "alloc: %s\n", gpu_last_error()); return 1; }

    const char *names[] = { "blk.0.ffn_gate.weight", "blk.0.ffn_down.weight" };
    const qfmt_t fmts[] = { QF_Q4K, QF_Q6K };
    const char *envs[] = { "KLLM_NO_Q4K_SOA", "KLLM_NO_Q6K_SOA" };
    int total = 0, bad = 0;

    for (int ci = 0; ci < 2; ci++) {
        GgufFile g;
        if (gguf_open(&g, path)) { fprintf(stderr, "cannot open %s\n", path); return 1; }
        GgufTensor *t = gguf_find(&g, names[ci]);
        if (!t) { gguf_close(&g); printf("  skip %s (missing)\n", names[ci]); continue; }
        int K = (int)t->dims[0], M = t->nd > 1 ? (int)t->dims[1] : 1;
        QTensor q;
        if (qf_repack(&q, t->type, gguf_tensor_data(&g, t), M, K) || q.fmt != fmts[ci]) {
            printf("  FAIL %s: repack/type mismatch\n", names[ci]);
            gguf_close(&g); return 1;
        }
        gguf_close(&g);

        int Bmax = 64;
        float *x = malloc((size_t)K * 4 * Bmax);
        float *y1 = malloc((size_t)M * 4);
        float *yb = malloc((size_t)M * 4 * Bmax);
        float *yr = malloc((size_t)M * 4 * Bmax);
        float *ref = malloc((size_t)M * 4);
        uint32_t seed = 4242 + ci;
        for (int i = 0; i < K * Bmax; i++) {
            seed = seed * 1664525u + 1013904223u;
            x[i] = (float)((int)(seed % 2000) - 1000) * 0.0005f;
        }
        qf_gemv_cpu_ref(&q, x, ref);

        unset_env("KLLM_NO_SOA");
        unset_env(envs[ci]);
        GpuTensor gt = {0};
        if (gpu_upload(&gt, &q) || gt.soa != 8) {
            printf("  FAIL %-5s SoA upload: soa=%d %s\n", qf_name(q.fmt), gt.soa, gpu_last_error());
            bad++; total++;
            goto next_fmt;
        }
        gpu_gemv_sync(&gt, x, y1);
        double w_cpu = 0;
        if (*gpu_last_error() || !check_close(y1, ref, M, 1, 3e-3, &w_cpu)) {
            printf("  FAIL %-5s B=1 vs_cpu=%.2e %s\n", qf_name(q.fmt), w_cpu, gpu_last_error());
            bad++;
        } else {
            printf("  PASS %-5s B=1 vs_cpu=%.2e\n", qf_name(q.fmt), w_cpu);
        }
        total++;

        // Row-major fallback via the per-format switch.
        set_env(envs[ci], "1");
        GpuTensor gr = {0};
        if (gpu_upload(&gr, &q) || gr.soa != 0) {
            printf("  FAIL %-5s row-major upload: soa=%d %s\n", qf_name(q.fmt), gr.soa, gpu_last_error());
            bad++; total++;
            unset_env(envs[ci]);
            goto next_fmt;
        }
        gpu_gemv_sync(&gr, x, y1);
        w_cpu = 0;
        double w_row = 0;
        float *ysoa = malloc((size_t)M * 4);
        unset_env(envs[ci]);
        GpuTensor gs = {0};
        if (gpu_upload(&gs, &q) || gs.soa != 8) { bad++; total++; gpu_free_tensor(&gs); gpu_free_tensor(&gr); free(ysoa); goto next_fmt; }
        gpu_gemv_sync(&gs, x, ysoa);
        int ok = !*gpu_last_error() && check_close(y1, ref, M, 1, 3e-3, &w_cpu) &&
                 check_close(ysoa, y1, M, 1, 3e-3, &w_row);
        printf("  %s %-5s row-major vs SoA=%.2e vs_cpu=%.2e\n",
               ok ? "PASS" : "FAIL", qf_name(q.fmt), w_row, w_cpu);
        bad += !ok; total++;
        gpu_free_tensor(&gs);

        // Row-major fallback must also work for batched and tiled widths.
        for (int B = 2; B <= 8; B += 6) {
            for (int b = 0; b < B; b++)
                gpu_gemv_sync(&gt, x + (size_t)b * K, yr + (size_t)b * M);
            int rr = run_batched(&gr, x, yb, K, M, B);
            double wr = 0;
            int okr = (rr == 0) && check_close(yb, yr, M, B, 3e-3, &wr);
            printf("  %s %-5s row-major B=%d vs_single=%.2e\n",
                   okr ? "PASS" : "FAIL", qf_name(q.fmt), B, wr);
            bad += !okr; total++;
        }
        for (int b = 0; b < 64; b++)
            gpu_gemv_sync(&gt, x + (size_t)b * K, yr + (size_t)b * M);
        int rr = gpu_tile_available(q.fmt, 0) ? run_batched(&gr, x, yb, K, M, 64) : -1;
        double wr = 0;
        int okr = (rr == 0) && check_close(yb, yr, M, 64, 3e-3, &wr);
        printf("  %s %-5s row-major B=64 tile vs_single=%.2e\n",
               okr ? "PASS" : "FAIL", qf_name(q.fmt), wr);
        bad += !okr; total++;
        gpu_free_tensor(&gr); free(ysoa);

        // Narrow batches B=2..8: SoA batched kernel vs repeated SoA single rows.
        for (int B = 2; B <= 8; B++) {
            for (int b = 0; b < B; b++)
                gpu_gemv_sync(&gt, x + (size_t)b * K, yr + (size_t)b * M);
            int r = run_batched(&gt, x, yb, K, M, B);
            double w = 0, wc = 0;
            ok = (r == 0) && check_close(yb, yr, M, B, 3e-3, &w) &&
                 check_close(yb, ref, M, 1, 3e-3, &wc);
            printf("  %s %-5s B=%d smem vs_single=%.2e vs_cpu=%.2e%s\n",
                   ok ? "PASS" : "FAIL", qf_name(q.fmt), B, w, wc, ok ? "" : "  <-- WRONG");
            bad += !ok; total++;
        }

        // Tile path: B=64.
        for (int b = 0; b < 64; b++)
            gpu_gemv_sync(&gt, x + (size_t)b * K, yr + (size_t)b * M);
        int r = gpu_tile_available(q.fmt, 8) ? run_batched(&gt, x, yb, K, M, 64) : -1;
        double w = 0, wc = 0;
        ok = (r == 0) && check_close(yb, yr, M, 64, 3e-3, &w) &&
             check_close(yb, ref, M, 1, 3e-3, &wc);
        printf("  %s %-5s B=64 tile vs_single=%.2e vs_cpu=%.2e%s\n",
               ok ? "PASS" : "FAIL", qf_name(q.fmt), w, wc, ok ? "" : "  <-- WRONG/MISSING");
        bad += !ok; total++;
        gpu_free_tensor(&gt);

        // Global rollback switch also forces row-major.
        set_env("KLLM_NO_SOA", "1");
        GpuTensor gg = {0};
        if (gpu_upload(&gg, &q) || gg.soa != 0) {
            printf("  FAIL %-5s KLLM_NO_SOA upload: soa=%d %s\n", qf_name(q.fmt), gg.soa, gpu_last_error());
            bad++; total++;
        } else {
            printf("  PASS %-5s KLLM_NO_SOA row-major upload\n", qf_name(q.fmt));
            total++;
        }
        gpu_free_tensor(&gg);
        unset_env("KLLM_NO_SOA");

next_fmt:
        free(x); free(y1); free(yb); free(yr); free(ref);
        qf_free(&q);
    }

    // Q4_0: requantise the real Q4_K tensor (no Q4_0 in the default model).
    {
        GgufFile g;
        if (!gguf_open(&g, path)) {
            GgufTensor *t = gguf_find(&g, names[0]);
            if (t) {
                int K = (int)t->dims[0], M = t->nd > 1 ? (int)t->dims[1] : 1;
                QTensor q, src;
                if (!qf_repack(&src, t->type, gguf_tensor_data(&g, t), M, K) &&
                    !qf_requant_q4(&q, &src)) {
                    float *x = malloc((size_t)K * 4 * 64);
                    float *yb = malloc((size_t)M * 4 * 64);
                    float *yr = malloc((size_t)M * 4 * 64);
                    float *ref = malloc((size_t)M * 4);
                    for (int i = 0; i < K * 64; i++)
                        x[i] = (float)((int)((i * 37) % 200) - 100) * 0.001f;
                    qf_gemv_cpu_ref(&q, x, ref);
                    unset_env("KLLM_NO_Q4_SOA");
                    GpuTensor gt = {0};
                    if (gpu_upload(&gt, &q) || gt.soa != 8) {
                        printf("  FAIL Q4_0 SoA upload: soa=%d %s\n", gt.soa, gpu_last_error());
                        bad++;
                    } else {
                        double w = 0;
                        gpu_gemv_sync(&gt, x, yb);
                        int ok = check_close(yb, ref, M, 1, 3e-3, &w);
                        printf("  %s Q4_0  B=1 vs_cpu=%.2e\n", ok ? "PASS" : "FAIL", w);
                        bad += !ok;
                        total++;
                        for (int B = 2; B <= 8; B++) {
                            for (int b = 0; b < B; b++)
                                gpu_gemv_sync(&gt, x + (size_t)b * K, yr + (size_t)b * M);
                            int r = run_batched(&gt, x, yb, K, M, B);
                            ok = (r == 0) && check_close(yb, yr, M, B, 3e-3, &w);
                            printf("  %s Q4_0  B=%d vs_single=%.2e\n", ok ? "PASS" : "FAIL", B, w);
                            bad += !ok; total++;
                        }
                        for (int b = 0; b < 64; b++)
                            gpu_gemv_sync(&gt, x + (size_t)b * K, yr + (size_t)b * M);
                        int r = run_batched(&gt, x, yb, K, M, 64);
                        ok = (r == 0) && check_close(yb, yr, M, 64, 3e-3, &w);
                        printf("  %s Q4_0  B=64 tile vs_single=%.2e\n", ok ? "PASS" : "FAIL", w);
                        bad += !ok; total++;
                        gpu_free_tensor(&gt);
                        set_env("KLLM_NO_Q4_SOA", "1");
                        GpuTensor gr = {0};
                        if (gpu_upload(&gr, &q) || gr.soa != 0) {
                            printf("  FAIL Q4_0 row-major upload: soa=%d\n", gr.soa);
                            bad++; total++;
                        } else {
                            double wr = 0;
                            gpu_gemv_sync(&gr, x, yb);
                            ok = check_close(yb, ref, M, 1, 3e-3, &wr);
                            printf("  %s Q4_0  row-major vs_cpu=%.2e\n", ok ? "PASS" : "FAIL", wr);
                            bad += !ok; total++;
                        }
                        gpu_free_tensor(&gr);
                        unset_env("KLLM_NO_Q4_SOA");
                    }
                    gpu_free_tensor(&gt);
                    free(x); free(yb); free(yr); free(ref);
                    qf_free(&q);
                }
                qf_free(&src);
            }
            gguf_close(&g);
        }
    }

    printf("%d SoA checks, %d failures\n", total, bad);
    return bad ? 1 : 0;
}
