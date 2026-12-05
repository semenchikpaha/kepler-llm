// sweep_model.c — find the best (R,W) launch config for the real tensors of a model.
// Prints GB/s per (format, shape) so we tune for the sizes actually used, not one
// synthetic matrix.
#include "model.h"
#include "gpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const struct { const char *n; int R, W; } CFG[] = {
    {"1:2",1,2},{"2:2",2,2},{"2:4",2,4},{"4:2",4,2},{"4:4",4,4},
    {"4:8",4,8},{"8:2",8,2},{"8:4",8,4},{"8:8",8,8},{"2:8",2,8},
};
#define NCFG ((int)(sizeof CFG / sizeof CFG[0]))

typedef struct { qfmt_t f; int M, K; } Shape;

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "/home/semen4ik/models/Qwen3.5-0.8B-MTP-Q4_K_M.gguf";
    QwModel m;
    if (qw_load(&m, path)) return 1;
    if (gpu_init()) { fprintf(stderr, "%s\n", gpu_last_error()); return 1; }

    // collect distinct shapes
    Shape sh[512]; int ns = 0;
    QTensor *ts[512];
#define ADD(t) do { QTensor *_t = (t); if (_t && _t->fmt != QF_F32) { \
        int dup = 0; for (int i = 0; i < ns; i++) \
            if (sh[i].f == _t->fmt && sh[i].M == _t->M && sh[i].K == _t->K) { dup = 1; break; } \
        if (!dup) { sh[ns].f = _t->fmt; sh[ns].M = _t->M; sh[ns].K = _t->K; ts[ns] = _t; ns++; } } } while (0)
    ADD(&m.tok_embd);
    for (int il = 0; il < m.hp.n_layer; il++) {
        QwLayer *L = &m.layers[il];
        ADD(&L->w_ffn_gate); ADD(&L->w_ffn_up); ADD(&L->w_ffn_down);
        if (L->is_recr) { ADD(&L->wqkv); ADD(&L->wgate); ADD(&L->w_ssm_out); }
        else { ADD(&L->wq); ADD(&L->wk); ADD(&L->wv); ADD(&L->wo); }
    }
#undef ADD

    int B = getenv("KLLM_B") ? atoi(getenv("KLLM_B")) : 1;
    int kmax = 0, mmax = 0;
    for (int i = 0; i < ns; i++) { if (sh[i].K > kmax) kmax = sh[i].K; if (sh[i].M > mmax) mmax = sh[i].M; }
    if (gpu_alloc_xy(kmax, mmax)) { fprintf(stderr, "alloc: %s\n", gpu_last_error()); return 1; }
    printf("tensor-shape sweep (%d distinct shapes, kmax=%d mmax=%d)\n", ns, kmax, mmax);

    // KLLM_ONLY="Q4_K:3584:1024" times one shape, which makes it practical to
    // A/B a single kernel change without waiting for the whole model sweep.
    const char *only = getenv("KLLM_ONLY");
    char only_n[16]; int only_m = 0, only_k = 0;
    if (only && sscanf(only, "%15[^:]:%d:%d", only_n, &only_m, &only_k) != 3) only = NULL;

    for (int i = 0; i < ns; i++) {
        if (only && (strcmp(only_n, qf_name(sh[i].f)) || sh[i].M != only_m || sh[i].K != only_k))
            continue;
        GpuTensor g;
        if (gpu_upload(&g, ts[i])) { fprintf(stderr, "upload: %s\n", gpu_last_error()); return 1; }
        double bytes = (double)sh[i].M * sh[i].K * 4;   // logical f32 bytes read-ish (use internal)
        // internal bytes: scales + quants
        bytes = 0;
        {
            QTensor *t = ts[i];
            bytes = (double)t->Mp * t->nb * 2 * (t->mn ? 2 : 1);
            bytes += (t->fmt == QF_Q4 || t->fmt == QF_Q4K) ? (double)t->Mp * t->nb * 16 : (double)t->Mp * t->K;
        }
        // Launch configs are compiled into the PTX in kernels/, so only the
        // built ones can be measured; print every measured time so the table
        // in include/launch_plan.h can be checked against a shape's map.
        double best = 1e30; int bi = -1, nok = 0, nskip = 0;
        for (int c = 0; c < NCFG; c++) {
            gpu_set_launch_fmt(sh[i].f, CFG[c].R, CFG[c].W);
            double ms = B > 1 ? gpu_bench_b(&g, B, 40) : gpu_bench_async(&g, 20);
            if (ms <= 0) { nskip++; continue; }
            nok++;
            if (ms < best) { best = ms; bi = c; }
            if (B == 1 && getenv("KLLM_SWEEP_ALL"))
                printf("    %-5s M=%-7d K=%-5d  %-4s  %.3f ms  %.1f GB/s\n",
                       qf_name(sh[i].f), sh[i].M, sh[i].K, CFG[c].n, ms, bytes / (ms * 1e6));
        }
        if (bi < 0 || nok < 2) {
            printf("%-5s M=%-7d K=%-5d  SKIP (%d built, %d missing)\n",
                   qf_name(sh[i].f), sh[i].M, sh[i].K, nok, nskip);
            gpu_free_tensor(&g);
            continue;
        }
        gpu_set_launch_fmt(sh[i].f, CFG[bi].R, CFG[bi].W);
        double ms = B > 1 ? gpu_bench_b(&g, B, 60) : gpu_bench_async(&g, 40);
        if (B > 1)
            printf("%-5s M=%-7d K=%-5d  best %-4s  %.3f ms/%dtok  %.1f GB/s  %.1f GB/s/tok\n",
                   qf_name(sh[i].f), sh[i].M, sh[i].K, CFG[bi].n, ms, B,
                   bytes * B / (ms * 1e6), bytes / (ms * 1e6));
        else
            printf("%-5s M=%-7d K=%-5d  best %-4s  %.3f ms  %.1f GB/s\n",
                   qf_name(sh[i].f), sh[i].M, sh[i].K, CFG[bi].n, ms, bytes / (ms * 1e6));
        gpu_free_tensor(&g);
    }
    return 0;
}
