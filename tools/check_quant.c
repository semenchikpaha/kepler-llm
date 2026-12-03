// check_quant.c — compare our ggml->internal repack against ggml's own dequantizer.
#include "gguf.h"
#include "qfmt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

typedef struct { uint8_t ql[128]; uint8_t qh[64]; int8_t scales[16]; uint16_t d; } bq6;
typedef struct { uint16_t d, dmin; uint8_t scales[12]; uint8_t qs[128]; } bq4;
typedef struct { uint16_t d, dmin; uint8_t scales[12]; uint8_t qh[32]; uint8_t qs[128]; } bq5;
typedef struct { uint16_t d; int8_t qs[32]; } bq8;
extern void dequantize_row_q6_K(const bq6*, float*, long);
extern void dequantize_row_q4_K(const bq4*, float*, long);
extern void dequantize_row_q5_K(const bq5*, float*, long);
extern void dequantize_row_q8_0(const bq8*, float*, long);

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: %s model tensor\n", argv[0]); return 2; }
    GgufFile g; if (gguf_open(&g, argv[1])) return 1;
    GgufTensor *t = gguf_find(&g, argv[2]);
    if (!t) { fprintf(stderr, "no tensor\n"); return 1; }
    int K = (int)t->dims[0], M = t->nd > 1 ? (int)t->dims[1] : 1;
    QTensor q; if (qf_repack(&q, t->type, gguf_tensor_data(&g, t), M, K)) return 1;

    const uint8_t *raw = gguf_tensor_data(&g, t);
    int nrow = M < 4 ? M : 4;
    double maxerr = 0; int bad = 0;
    for (int r = 0; r < nrow; r++) {
        float *ref = malloc((size_t)K * 4), *mine = malloc((size_t)K * 4);
        if (t->type == GG_Q6_K) dequantize_row_q6_K((const bq6*)(raw + (size_t)r*(K/256)*210), ref, K);
        else if (t->type == GG_Q4_K) dequantize_row_q4_K((const bq4*)(raw + (size_t)r*(K/256)*144), ref, K);
        else if (t->type == GG_Q5_K) dequantize_row_q5_K((const bq5*)(raw + (size_t)r*(K/256)*176), ref, K);
        else if (t->type == GG_Q8_0) dequantize_row_q8_0((const bq8*)(raw + (size_t)r*(K/32)*34), ref, K);
        else { fprintf(stderr, "unsupported type\n"); return 1; }
        qf_row_f32(&q, r, mine);
        for (int i = 0; i < K; i++) {
            double e = fabs((double)ref[i] - mine[i]);
            if (e > maxerr) maxerr = e;
            if (e > 2e-3 * (fabs(ref[i]) + 1)) bad++;   // fp16 scales: ~2^-12 rounding
        }
        free(ref); free(mine);
    }
    printf("%-28s %-5s rows=%d  max|err|=%.3e  bad=%d  %s\n", argv[2], qf_name(q.fmt), nrow, maxerr, bad, bad ? "MISMATCH" : "OK");
    return bad ? 1 : 0;
}
