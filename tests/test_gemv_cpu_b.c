// test_gemv_cpu_b.c — the batched CPU GEMV must match the single-row GEMV.
// It streams each weight block once for B activation rows; every row must
// match the single-row GEMV bit for bit (memcmp) on real tensors.
#include "model.h"
#include "kl_platform.h"
#include "test_model.h"
#include "qfmt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <time.h>
static double now_ms(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec*1000.0+t.tv_nsec/1e6;}
static double cosine(const float *a, const float *b, int n) {
    double ab = 0, aa = 0, bb = 0;
    for (int i = 0; i < n; i++) { ab += (double)a[i]*b[i]; aa += (double)a[i]*a[i]; bb += (double)b[i]*b[i]; }
    return ab / (sqrt(aa) * sqrt(bb) + 1e-30);
}

static int check(const char *name, const QTensor *t) {
    const int K = t->K, M = t->M, B = 4;
    float *x = malloc((size_t)B * K * 4);
    float *yb = malloc((size_t)B * M * 4);
    float *ys = malloc((size_t)M * 4);
    if (!x || !yb || !ys) return 1;
    for (int j = 0; j < B; j++)
        for (int i = 0; i < K; i++)
            x[(size_t)j * K + i] = sinf((float)(i * 7 + j * 13) * 0.017f) * 0.9f;
    qf_gemv_cpu_b(t, x, B, yb);
    double worst = 0;
    int bitwise = 1;
    for (int j = 0; j < B; j++) {
        qf_gemv_cpu(t, x + (size_t)j * K, ys);
        if (memcmp(yb + (size_t)j * M, ys, (size_t)M * 4) != 0) bitwise = 0;
        for (int i = 0; i < M; i++) {
            double d = fabs((double)yb[(size_t)j * M + i] - ys[i]);
            double s = fabs((double)ys[i]) + 1.0;
            if (d / s > worst) worst = d / s;
        }
    }
    // The batched and single-row paths share the int8/256 kernel, so they can
    // agree with each other while both are wrong. Compare one row against the
    // exact int16 reference too; this catches subscale tables that are not
    // reordered with the weights (attn_q is deinterleaved per head).
    kl_env_set("KLLM_CPU_ACCURATE", "1");
    qf_gemv_cpu(t, x, ys);
    kl_env_set("KLLM_CPU_ACCURATE", NULL);
    double cexact = cosine(yb, ys, M);
    int exact_ok = cexact >= 0.9999;
    // The contract is exact: the batched dot decodes each weight block once but
    // keeps the single-row accumulation order, so every row must memcmp equal.
    // An AVX2/AVX-512 build of the same kernel has to pass this same gate.
    // Interleave single and batch reps: measuring all singles first then all
    // batches biases the second loop on a throttling laptop. Take the min.
    double tsin = 1e9, tbat = 1e9;
    for (int it = 0; it < 5; it++) {
        double t0 = now_ms();
        for (int j = 0; j < B; j++) qf_gemv_cpu(t, x + (size_t)j * K, ys);
        double dt = now_ms() - t0; if (dt < tsin) tsin = dt;
        t0 = now_ms();
        qf_gemv_cpu_b(t, x, B, yb);
        dt = now_ms() - t0; if (dt < tbat) tbat = dt;
    }
    printf("  %-18s %-5s M=%-6d K=%-5d rel=%.1e bitwise=%s exact_cos=%.8f%s  single=%.2fms batch=%.2fms speedup=%.2fx %s\n",
           name, qf_name(t->fmt), M, K, worst, bitwise ? "yes" : "NO",
           cexact, exact_ok ? "" : " (BAD)",
           tsin, tbat, tsin / tbat, (bitwise && exact_ok) ? "OK" : "FAIL");
    free(x); free(yb); free(ys);
    return (bitwise && exact_ok) ? 0 : 1;
}

// The prepared-activation path allows up to QF_PREFILL_CHUNK (16) rows and
// splits them into QF_GEMV_MAXB (8) groups. A 9-row chunk used to leave a
// 1-row tail, which reached the worker pool with x == NULL and crashed.
// Exercise exactly that width and check every row against the single-row GEMV.
static int check_prepared(const char *name, const QTensor *t) {
    const int K = t->K, M = t->M, B = 9;
    float *x = malloc((size_t)B * K * 4);
    float *yp = malloc((size_t)B * M * 4);
    float *ys = malloc((size_t)M * 4);
    if (!x || !yp || !ys) { free(x); free(yp); free(ys); return 1; }
    for (int j = 0; j < B; j++)
        for (int i = 0; i < K; i++)
            x[(size_t)j * K + i] = sinf((float)(i * 11 + j * 5) * 0.013f) * 0.8f;
    const int k8 = t->ksc && (t->K % 256) == 0 &&
                   (t->fmt == QF_Q4K || t->fmt == QF_Q5K || t->fmt == QF_Q6K);
    if (!qf_act_prep(x, K, B, k8)) {
        printf("  %-18s B=%d prepared path unavailable, skip\n", name, B);
        free(x); free(yp); free(ys);
        return 0;
    }
    if (!qf_gemv_cpu_b_pre(t, B, yp)) {
        printf("  %-18s B=%d qf_gemv_cpu_b_pre refused, skip\n", name, B);
        free(x); free(yp); free(ys);
        return 0;
    }
    int bitwise = 1;
    for (int j = 0; j < B; j++) {
        qf_gemv_cpu(t, x + (size_t)j * K, ys);
        if (memcmp(yp + (size_t)j * M, ys, (size_t)M * 4) != 0) bitwise = 0;
    }
    printf("  %-18s B=%d prepared bitwise=%s %s\n",
           name, B, bitwise ? "yes" : "NO", bitwise ? "OK" : "FAIL");
    free(x); free(yp); free(ys);
    return bitwise ? 0 : 1;
}

int main(int argc, char **argv) {
    const char *path = test_model_path(argc, argv);
    if (access(path, R_OK)) { printf("  SKIP (no model at %s)\n", path); return 0; }
    QwModel m;
    if (qw_load(&m, path)) { fprintf(stderr, "load failed: %s\n", path); return 1; }
    int recr = -1, attn = -1;
    for (int il = 0; il < m.hp.n_layer && (recr < 0 || attn < 0); il++) {
        if (m.layers[il].is_recr && recr < 0) recr = il;
        if (!m.layers[il].is_recr && attn < 0) attn = il;
    }
    int fail = 0;
    if (recr >= 0) {
        QwLayer *L = &m.layers[recr];
        fail |= check("recr.wqkv", &L->wqkv);
        fail |= check("recr.wgate", &L->wgate);
        fail |= check("recr.w_ssm_out", &L->w_ssm_out);
        fail |= check_prepared("recr.wqkv", &L->wqkv);
        fail |= check_prepared("recr.wgate", &L->wgate);
    }
    if (attn >= 0) {
        QwLayer *L = &m.layers[attn];
        fail |= check("attn.wq", &L->wq);
        fail |= check("attn.wo", &L->wo);
        fail |= check("attn.ffn_gate", &L->w_ffn_gate);
        fail |= check("attn.ffn_down", &L->w_ffn_down);
        fail |= check_prepared("attn.wq", &L->wq);
        fail |= check_prepared("attn.ffn_gate", &L->w_ffn_gate);
    }
    fail |= check("tok_embd", &m.tok_embd);
    printf("  batched CPU GEMV: %s\n", fail ? "FAIL" : "OK");
    qw_free(&m);
    return fail ? 1 : 0;
}
