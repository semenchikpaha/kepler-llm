// test_decode_cpu.c — the int8 CPU GEMV must be as close to the exact
// float32/reference GEMV as the activation quantisation allows, and it must
// never collapse features (a bug that reads 16 weight bytes against the wrong
// 32-value activation block still gives ~0.9999 cosine but wrecks generation).
//
// Three checks over real quantized rows from the model:
//   1. cosine vs the exact reference path      (format/scale/sign correctness)
//   2. worst |fast - exact| vs the largest |row dot|  (magnitude sanity)
//   3. regression probe: every fast lane must keep a cosine above the bound
//      for its weight format (catches plane/stride bugs). Q4_K combines 4-bit
//      weights with 8-bit activations, so its bound is 0.9995; the finer
//      formats must stay at 0.9999.
//
//   test_decode_cpu [model.gguf]
#include "gpu.h"
#include "kl_platform.h"
#include "test_model.h"
#include "gpu_model.h"
#include "model.h"
#include "forward.h"
#include "qfmt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>

static double cos2(const float *a, const float *b, int n) {
    double d = 0, na = 0, nb = 0;
    for (int i = 0; i < n; i++) { d += (double)a[i] * b[i]; na += (double)a[i] * a[i]; nb += (double)b[i] * b[i]; }
    return na > 0 && nb > 0 ? d / sqrt(na * nb) : 0;
}

int main(int argc, char **argv) {
    const char *path = test_model_path(argc, argv);
    if (kl_file_readable(path)) { printf("  SKIP (no model at %s)\n", path); return 0; }
    QwModel m;
    if (qw_load(&m, path)) { fprintf(stderr, "load failed: %s\n", path); return 1; }
    const int E = m.hp.n_embd;
    printf("  model: %d layers, hidden %d\n", m.hp.n_layer, E);
    int fail = 0, n = 0;
    unsigned seed = 12345;
    for (int il = 0; il < m.hp.n_layer; il++) {
        QwLayer *L = &m.layers[il];
        const QTensor *ts[3] = { &L->wqkv, &L->w_ssm_out, &L->w_ffn_gate };
        for (int k = 0; k < 3; k++) {
            const QTensor *t = ts[k];
            if (t->M <= 0 || t->K != E) continue;
            for (int probe = 0; probe < 2; probe++) {
                float *x = malloc((size_t)t->K * 4);
                float *yf = malloc((size_t)t->M * 4), *yr = malloc((size_t)t->M * 4);
                for (int i = 0; i < t->K; i++) {
                    seed = seed * 1103515245u + 12345u;
                    x[i] = ((int)(seed >> 8) % 2001 - 1000) / 400.0f;
                }
                qf_gemv_cpu(t, x, yf);          // fast int8 path
                qf_gemv_cpu_ref(t, x, yr);      // exact reference path
                double c = cos2(yf, yr, t->M);
                // Relative-to-feature magnitude: the best |exact| output row in
                // this vector. A mis-stride lane produces errors of the same
                // order as the features themselves.
                double big = 0;
                for (int i = 0; i < t->M; i++) if (fabs(yr[i]) > big) big = fabs(yr[i]);
                double md = 0;
                for (int i = 0; i < t->M; i++) {
                    double d = fabs((double)yf[i] - yr[i]);
                    if (d > md) md = d;
                }
                const double cmin = t->fmt == QF_Q4K ? 0.9995 : 0.9999;
                if (c < cmin || md > 0.02 * (big > 1 ? big : 1)) {
                    printf("  FAIL layer %d tensor %d fmt %d cos=%.6f maxdiff=%.3e (feature %.3e)\n",
                           il, k, (int)t->fmt, c, md, big);
                    fail++;
                }
                n++;
                free(x); free(yf); free(yr);
            }
        }
    }
    printf("  %d probes, %d failure(s)\n", n, fail);
    return fail ? 1 : 0;
}
