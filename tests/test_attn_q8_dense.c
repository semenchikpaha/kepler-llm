// test_attn_q8_dense.c — quantized attention for the real dense Qwen3 shape.
//
// Dense Qwen3 (0.6B) has H=16, KVH=8, head_dim=128 and no output gate
// (gate_type=2, compact Q with H*D rows). The general test_attn_q8 covers
// H=8/KVH=2/HD=256 with the f16/gated layout; this checks the dense-geometry
// path end to end: q8 prep with rope.dimension_count=head_dim, batched decode
// (the route prefill takes), single-row decode, and split-K decode against a
// CPU reference. Acceptance: kernel == CPU quantizer >= 0.9999, batched ==
// single >= 0.9999, q8 vs f16 reference >= 0.999.
#include "gpu.h"
#include "gpu_ops.h"
#include "model.h"
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define H 16
#define KVH 8
#define HD 128
#define NROT 128
#define EPS 1e-6f
#define BASE 1e7f
#define SMAX 64

static uint64_t rng_state = 0x9e3779b97f4a7c15ULL;
static float frand(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return (float)((int)(rng_state >> 40) % 2000 - 1000) / 400.0f;
}
static double cosine(const float *a, const float *b, int n) {
    double ab = 0, aa = 0, bb = 0;
    for (int i = 0; i < n; i++) {
        ab += (double)a[i] * b[i];
        aa += (double)a[i] * a[i];
        bb += (double)b[i] * b[i];
    }
    return ab / (sqrt(aa) * sqrt(bb) + 1e-30);
}
static unsigned long long allocf(size_t n) {
    unsigned long long p = 0;
    if (gpu_ops_alloc(n * 4, &p)) {
        fprintf(stderr, "alloc %zu floats: %s\n", n, gpu_last_error());
        exit(1);
    }
    return p;
}
static unsigned long long allocb(size_t n) {
    unsigned long long p = 0;
    if (gpu_ops_alloc(n, &p)) {
        fprintf(stderr, "alloc %zu bytes: %s\n", n, gpu_last_error());
        exit(1);
    }
    return p;
}
static void putf(unsigned long long p, const float *s, size_t n) {
    if (gpu_mem_h2d(p, s, n * 4)) { fprintf(stderr, "h2d: %s\n", gpu_last_error()); exit(1); }
}
static void getf(unsigned long long p, float *d, size_t n) {
    if (gpu_mem_d2h(d, p, n * 4)) { fprintf(stderr, "d2h: %s\n", gpu_last_error()); exit(1); }
}
static void rms(const float *x, const float *w, int n, float *o) {
    double ss = 0;
    for (int i = 0; i < n; i++) ss += (double)x[i] * x[i];
    float inv = 1.0f / sqrtf((float)(ss / n) + EPS);
    for (int i = 0; i < n; i++) o[i] = x[i] * inv * w[i];
}
static void rope(float *x, int pos) {
    int half = NROT / 2;
    for (int i = 0; i < half; i++) {
        float th = powf(BASE, -2.0f * i / NROT);
        float a = x[i], b = x[i + half];
        float c = cosf(pos * th), s = sinf(pos * th);
        x[i] = a * c - b * s;
        x[i + half] = a * s + b * c;
    }
}

// Reference attention for one query row of T keys, with K/V already prepared
// (f16 path: prepared float K; q8 path: quantized dequantized K or V).
static void ref_row(const float *qh, const float *kp, const float *vp,
                    int t, int kvh, float scale, float *out) {
    float sc[SMAX], mx = -INFINITY;
    for (int p = 0; p <= t; p++) {
        double d = 0;
        for (int i = 0; i < HD; i++)
            d += (double)qh[i] * kp[((size_t)p * KVH + kvh) * HD + i];
        sc[p] = (float)d * scale;
        if (sc[p] > mx) mx = sc[p];
    }
    double sum = 0;
    for (int p = 0; p <= t; p++) { sc[p] = expf(sc[p] - mx); sum += sc[p]; }
    for (int i = 0; i < HD; i++) out[i] = 0;
    for (int p = 0; p <= t; p++) {
        float pr = (float)(sc[p] / sum);
        for (int i = 0; i < HD; i++)
            out[i] += pr * vp[((size_t)p * KVH + kvh) * HD + i];
    }
}

int main(void) {
    const int T = 17;
    if (gpu_init() || gpu_ops_init()) {
        printf("init: %s\n", gpu_last_error());
        return 1;
    }
    float *rope_tab = malloc((size_t)SMAX * NROT * 4);
    for (int t = 0; t < SMAX; t++)
        for (int i = 0; i < NROT / 2; i++) {
            float th = powf(BASE, -2.0f * i / NROT);
            rope_tab[(size_t)t * NROT + i] = cosf(t * th);
            rope_tab[(size_t)t * NROT + NROT / 2 + i] = sinf(t * th);
        }
    unsigned long long d_rope = allocf((size_t)SMAX * NROT);
    putf(d_rope, rope_tab, (size_t)SMAX * NROT);
    float *qw = malloc(HD * 4), *kw = malloc(HD * 4);
    for (int i = 0; i < HD; i++) { qw[i] = frand() * 0.1f; kw[i] = frand() * 0.1f; }
    unsigned long long d_qw = allocf(HD), d_kw = allocf(HD);
    putf(d_qw, qw, HD);
    putf(d_kw, kw, HD);

    const size_t row = (size_t)SMAX * KVH * HD;
    unsigned long long d_kc = allocb(row), d_vc = allocb(row);
    unsigned long long d_ks = allocf((size_t)SMAX * KVH);
    unsigned long long d_vs = allocf((size_t)SMAX * KVH);
    unsigned long long d_q = allocf(H * HD);
    unsigned long long d_k = allocf(KVH * HD), d_v = allocf(KVH * HD);
    unsigned long long d_pos = allocf(1);
    unsigned long long d_qp = allocf((size_t)T * H * HD);
    unsigned long long d_out = allocf((size_t)T * H * HD);
    unsigned long long d_sc = allocf((size_t)T * H * SMAX);

    float *qraw = malloc((size_t)H * HD * 4);
    float *qprep = malloc((size_t)T * H * HD * 4);
    float *kraw = malloc((size_t)T * KVH * HD * 4);
    float *vraw = malloc((size_t)T * KVH * HD * 4);
    float *kref = malloc((size_t)T * KVH * HD * 4);
    float *vref = malloc((size_t)T * KVH * HD * 4);
    float *kq = malloc((size_t)T * KVH * HD * 4);
    float *vq = malloc((size_t)T * KVH * HD * 4);
    float *out_b = malloc((size_t)T * H * HD * 4);
    float *out_s = malloc((size_t)H * HD * 4);
    float *out_split = malloc((size_t)H * HD * 4);
    if (!rope_tab || !qw || !kw || !qraw || !qprep || !kraw || !vraw ||
        !kref || !vref || !kq || !vq || !out_b || !out_s || !out_split) {
        printf("alloc failed\n");
        return 1;
    }
    for (size_t i = 0; i < (size_t)T * KVH * HD; i++) {
        kraw[i] = frand();
        vraw[i] = frand();
    }
    for (int t = 0; t < T; t++) {
        for (int i = 0; i < H * HD; i++) qraw[i] = frand();
        putf(d_q, qraw, (size_t)H * HD);
        putf(d_k, kraw + (size_t)t * KVH * HD, (size_t)KVH * HD);
        putf(d_v, vraw + (size_t)t * KVH * HD, (size_t)KVH * HD);
        int pos = t;
        putf(d_pos, (const float *)&pos, 1);
        if (gpu_ops_attn_prep_q8(d_q, d_k, d_v, d_kc, d_ks, d_vc, d_vs,
                                 d_qw, d_kw, d_rope, d_pos, HD, NROT, H, KVH,
                                 1, 1, EPS, QW_GATE_NONE)) {
            printf("prep: %s\n", gpu_last_error());
            return 1;
        }
        gpu_stream_sync();
        getf(d_q, qprep + (size_t)t * H * HD, (size_t)H * HD);
    }

    // CPU references: f16 prepared K/V, and q8 quantized/dequantized K/V.
    for (int t = 0; t < T; t++) {
        for (int hh = 0; hh < KVH; hh++) {
            size_t off = ((size_t)t * KVH + hh) * HD;
            float kt[HD];
            rms(kraw + off, kw, HD, kt);
            rope(kt, t);
            memcpy(kref + off, kt, HD * 4);
            memcpy(vref + off, vraw + off, HD * 4);
            float mxk = 0, mxv = 0;
            for (int i = 0; i < HD; i++) {
                float a = fabsf(kt[i]);
                float b = fabsf(vraw[off + i]);
                if (a > mxk) mxk = a;
                if (b > mxv) mxv = b;
            }
            float ksc = mxk / 127.0f, vsc = mxv / 127.0f;
            float kmul = mxk > 0 ? 127.0f / mxk : 0;
            float vmul = mxv > 0 ? 127.0f / mxv : 0;
            for (int i = 0; i < HD; i++) {
                int qi = (int)lrintf(kt[i] * kmul);
                if (qi < -127) qi = -127;
                if (qi > 127) qi = 127;
                kq[off + i] = qi * ksc;
                int qv = (int)lrintf(vraw[off + i] * vmul);
                if (qv < -127) qv = -127;
                if (qv > 127) qv = 127;
                vq[off + i] = qv * vsc;
            }
        }
    }

    const float scale = 1.0f / sqrtf((float)HD);
    putf(d_qp, qprep, (size_t)T * H * HD);
    if (gpu_ops_attn_decode_q8_b(d_qp, d_kc, d_ks, d_vc, d_vs, d_out, d_sc,
                                 0, HD, KVH, H / KVH, H, SMAX, 1, 1, scale,
                                 QW_GATE_NONE, T,
                                 (unsigned long long)H * HD * 4,
                                 (unsigned long long)H * SMAX * 4,
                                 (unsigned long long)H * HD * 4)) {
        printf("decode_b: %s\n", gpu_last_error());
        return 1;
    }
    gpu_stream_sync();
    getf(d_out, out_b, (size_t)T * H * HD);

    double min_single_ref = 1.0, min_batch_ref = 1.0;
    double min_batch_single = 1.0, min_f16 = 1.0;
    int fails = 0;
    float refq[HD], reff[HD];
    for (int t = 0; t < T; t++) {
        putf(d_q, qprep + (size_t)t * H * HD, (size_t)H * HD);
        int pos = t;
        putf(d_pos, (const float *)&pos, 1);
        if (gpu_ops_attn_decode_q8(d_q, d_kc, d_ks, d_vc, d_vs, d_out, d_sc,
                                   d_pos, HD, KVH, H / KVH, H, SMAX, 1, 1,
                                   scale, QW_GATE_NONE)) {
            printf("decode: %s\n", gpu_last_error());
            return 1;
        }
        gpu_stream_sync();
        getf(d_out, out_s, (size_t)H * HD);
        double cs_batch = cosine(out_s, out_b + (size_t)t * H * HD, H * HD);
        if (cs_batch < min_batch_single) min_batch_single = cs_batch;
        for (int hh = 0; hh < H; hh++) {
            int kvh = hh / (H / KVH);
            const float *qh = qprep + ((size_t)t * H + hh) * HD;
            ref_row(qh, kq, vq, t, kvh, scale, refq);
            ref_row(qh, kref, vref, t, kvh, scale, reff);
            double c_s = cosine(refq, out_s + (size_t)hh * HD, HD);
            double c_b = cosine(refq, out_b + ((size_t)t * H + hh) * HD, HD);
            double c_f = cosine(reff, out_s + (size_t)hh * HD, HD);
            if (c_s < min_single_ref) min_single_ref = c_s;
            if (c_b < min_batch_ref) min_batch_ref = c_b;
            if (c_f < min_f16) min_f16 = c_f;
        }
        // Split-K decode at the last position (two chunks because smax=256).
        if (t == T - 1) {
            const int smax_ch = 256, ch = 128, nch = 2;
            unsigned long long d_part = allocf((size_t)nch * H * HD);
            unsigned long long d_ml = allocf((size_t)nch * H * 2);
            if (gpu_ops_attn_decode_split_q8(d_q, d_kc, d_ks, d_vc, d_vs,
                                             d_part, d_ml, d_out, d_pos,
                                             HD, KVH, H / KVH, H, smax_ch, 1, 1,
                                             scale, ch, QW_GATE_NONE)) {
                printf("split decode: %s\n", gpu_last_error());
                return 1;
            }
            gpu_stream_sync();
            getf(d_out, out_split, (size_t)H * HD);
            double csp = cosine(out_s, out_split, H * HD);
            printf("  split-K vs single: cos=%.8f\n", csp);
            if (csp < 0.9999) fails++;
            gpu_ops_free(d_part);
            gpu_ops_free(d_ml);
        }
    }
    int ok = min_single_ref >= 0.9999 && min_batch_ref >= 0.9999 &&
             min_batch_single >= 0.9999 && min_f16 >= 0.999;
    printf("  dense geometry H=%d KVH=%d HD=%d NROT=%d T=%d\n", H, KVH, HD, NROT, T);
    printf("  single/q8ref=%.7f batch/q8ref=%.7f batch/single=%.7f q8/f16ref=%.7f %s\n",
           min_single_ref, min_batch_ref, min_batch_single, min_f16,
           ok && !fails ? "OK" : "FAIL");
    if (!ok) fails++;

    free(rope_tab); free(qw); free(kw); free(qraw); free(qprep);
    free(kraw); free(vraw); free(kref); free(vref); free(kq); free(vq);
    free(out_b); free(out_s); free(out_split);
    gpu_ops_free(d_rope); gpu_ops_free(d_qw); gpu_ops_free(d_kw);
    gpu_ops_free(d_kc); gpu_ops_free(d_vc); gpu_ops_free(d_ks); gpu_ops_free(d_vs);
    gpu_ops_free(d_q); gpu_ops_free(d_k); gpu_ops_free(d_v); gpu_ops_free(d_pos);
    gpu_ops_free(d_qp); gpu_ops_free(d_out); gpu_ops_free(d_sc);
    return fails ? 1 : 0;
}
