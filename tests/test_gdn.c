// test_gdn.c — gdn kernel with grouped K/Q heads (V heads > K heads).
//
// Qwen3.5-0.8B has one V head per K head. Qwen3.8-27B has 48 V heads and
// 16 K/Q heads, i.e. three V heads share one K/Q head (ggml maps V head h to
// K head h % n_k_heads). This test runs the real GPU kernel with 48/16 and
// compares both the output and the updated recurrent state against a scalar
// reference, so the grouped-head indexing cannot regress unnoticed.
//
// Run: ./tests/test_gdn
#include "gpu.h"
#include "gpu_ops.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

#define KD    128          // state size per head (kernel's v4 x 32-lane layout)
#define NVH   48           // value heads
#define NKH   16           // key/query heads
#define NKEY  (NKH * KD)
#define NV    (NVH * KD)

static int fails;
static uint32_t seed = 12345;
static float frand(void) {
    seed = seed * 1664525u + 1013904223u;
    return (float)((int)(seed % 2000) - 1000) * 0.001f;
}

static unsigned long long alloc_dev(size_t n, const float *src) {
    unsigned long long p = 0;
    if (gpu_ops_alloc(n * 4, &p)) { fprintf(stderr, "alloc: %s\n", gpu_last_error()); exit(1); }
    if (src) gpu_mem_h2d(p, src, n * 4);
    return p;
}

// out[vh][row] = (decay*S + k (x) beta*(v - decay*S.k)) . q / sqrt(KD)
static void ref_gdn(float *state, const float *q, const float *k, const float *v,
                    const float *decay, const float *bt, float *out) {
    const float oscale = 1.0f / sqrtf((float)KD);
    for (int vh = 0; vh < NVH; vh++) {
        int kg = vh % NKH;
        const float *qk = q + kg * KD, *kk = k + kg * KD, *vhv = v + vh * KD;
        float *S = state + (size_t)vh * KD * KD;
        for (int row = 0; row < KD; row++) {
            float *sr = S + (size_t)row * KD;
            double dotk = 0, dotq = 0;
            for (int i = 0; i < KD; i++) dotk += (double)decay[vh] * sr[i] * kk[i];
            float delta = bt[vh] * (vhv[row] - (float)dotk);
            for (int i = 0; i < KD; i++) sr[i] = decay[vh] * sr[i] + kk[i] * delta;
            for (int i = 0; i < KD; i++) dotq += (double)sr[i] * qk[i];
            out[vh * KD + row] = (float)dotq * oscale;
        }
    }
}

int main(void) {
    if (gpu_init()) { fprintf(stderr, "gpu_init: %s\n", gpu_last_error()); return 1; }
    if (gpu_ops_init()) { fprintf(stderr, "gpu_ops_init: %s\n", gpu_last_error()); return 1; }

    float *q = malloc(NKEY * 4), *k = malloc(NKEY * 4), *v = malloc(NV * 4);
    float *decay = malloc(NVH * 4), *bt = malloc(NVH * 4);
    float *out = malloc(NV * 4), *ref = malloc(NV * 4);
    float *st0 = malloc((size_t)NVH * KD * KD * 4);
    float *st_ref = malloc((size_t)NVH * KD * KD * 4);
    if (!q || !k || !v || !decay || !bt || !out || !ref || !st0 || !st_ref) return 1;

    for (int i = 0; i < NKEY; i++) { q[i] = frand(); k[i] = frand(); }
    for (int i = 0; i < NV; i++) v[i] = frand();
    for (int i = 0; i < NVH; i++) { decay[i] = 0.80f + 0.001f * (i % 200); bt[i] = 0.2f + 0.001f * (i % 700); }
    for (size_t i = 0; i < (size_t)NVH * KD * KD; i++) st0[i] = frand() * 0.05f;
    memcpy(st_ref, st0, (size_t)NVH * KD * KD * 4);

    unsigned long long d_state = alloc_dev((size_t)NVH * KD * KD, st0);
    unsigned long long d_q = alloc_dev(NKEY, q), d_k = alloc_dev(NKEY, k), d_v = alloc_dev(NV, v);
    unsigned long long d_dec = alloc_dev(NVH, decay), d_bt = alloc_dev(NVH, bt);
    unsigned long long d_out = alloc_dev(NV, NULL);

    ref_gdn(st_ref, q, k, v, decay, bt, ref);
    if (gpu_ops_gdn_dev(d_state, d_q, d_k, d_v, d_dec, d_bt, KD, NVH, NKH, d_out)) {
        printf("  FAIL launch: %s\n", gpu_last_error()); fails++;
    } else {
        gpu_mem_d2h(out, d_out, NV * 4);
        float maxrel = 0;
        for (int i = 0; i < NV; i++) {
            double d = fabs((double)out[i] - ref[i]), s = fabs((double)ref[i]) + 1.0;
            if (d / s > maxrel) maxrel = (float)(d / s);
        }
        int ok = maxrel < 2e-5;
        printf("  %s grouped V/K = %d/%d, out relerr=%.2e\n",
               ok ? "PASS" : "FAIL", NVH, NKH, maxrel);
        fails += !ok;

        float *st_out = malloc((size_t)NVH * KD * KD * 4);
        gpu_mem_d2h(st_out, d_state, (size_t)NVH * KD * KD * 4);
        maxrel = 0;
        for (size_t i = 0; i < (size_t)NVH * KD * KD; i++) {
            double d = fabs((double)st_out[i] - st_ref[i]), s = fabs((double)st_ref[i]) + 1.0;
            if (d / s > maxrel) maxrel = (float)(d / s);
        }
        ok = maxrel < 2e-5;
        printf("  %s grouped state relerr=%.2e\n", ok ? "PASS" : "FAIL", maxrel);
        fails += !ok;
        free(st_out);
    }

    free(q); free(k); free(v); free(decay); free(bt); free(out); free(ref);
    free(st0); free(st_ref);
    printf("%s\n", fails ? "FAILURES" : "grouped gdn OK");
    return fails ? 1 : 0;
}
