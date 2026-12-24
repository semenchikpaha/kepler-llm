// Every tensor of a GGUF, repacked whole (KLLM_REPACK_BAND=0) and in small
// bands: the two results must be byte-identical.
#include <stdio.h>
#include "kl_platform.h"
#include <stdlib.h>
#include <string.h>
#include "gguf.h"
#include "qfmt.h"

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s MODEL.gguf [band]\n", argv[0]); return 2; }
    const char *band = argc > 2 ? argv[2] : "16";
    GgufFile g;
    if (gguf_open(&g, argv[1])) { fprintf(stderr, "%s\n", gguf_error(&g)); return 1; }
    // Pick a few tensors per ggml type instead of all of them: a band-boundary
    // bug shows up on any matrix of the same type, and this keeps the check
    // to seconds on a slow CPU. "all" as the third argument compares every
    // tensor (minutes to an hour on 4B).
    const char *all = argc > 3 && !strcmp(argv[3], "all") ? "1" : "0";
    int per_type[GG_Q6_K + 1] = {0};
    int bad = 0, n = 0;
    for (uint64_t i = 0; i < g.n_tensors; i++) {
        GgufTensor *t = &g.tensors[i];
        if (!all[0] && t->type <= GG_Q6_K && per_type[t->type]++ >= 1) continue;
        int K = (int)t->dims[0];
        int M = t->nd > 1 ? (int)t->dims[1] : 1;
        if (!qf_ggml_is_matrix_type(t->type)) continue;
        printf("tensor %s type=%d %dx%d\n", t->name, t->type, t->nd > 1 ? (int)t->dims[1] : 1, (int)t->dims[0]);
        fflush(stdout);
        // Copy the rows out of the mapping: the banded path drops mapped pages
        // it has consumed, and this test reads them again for the second pass.
        size_t bytes = (size_t)M * qf_ggml_block_bytes(t->type) * (K / (int)qf_ggml_block_vals(t->type));
        uint8_t *src = malloc(bytes);
        if (!src) { fprintf(stderr, "oom %s\n", t->name); bad++; continue; }
        memcpy(src, gguf_tensor_data(&g, t), bytes);
        kl_env_set("KLLM_REPACK_BAND", "0");
        QTensor a = {0}, b = {0};
        if (qf_repack(&a, t->type, src, M, K)) { fprintf(stderr, "whole failed %s\n", t->name); bad++; free(src); continue; }
        kl_env_set("KLLM_REPACK_BAND", band);
        if (qf_repack(&b, t->type, src, M, K)) { fprintf(stderr, "band failed %s\n", t->name); bad++; qf_free(&a); free(src); continue; }
        int diff = a.fmt != b.fmt || a.M != b.M || a.K != b.K || a.Mp != b.Mp || a.nb != b.nb ||
                   (a.mn != NULL) != (b.mn != NULL);
        if (!diff) {
            size_t scb = (size_t)a.Mp * a.nb * 2;
            size_t qb = a.fmt == QF_F32 ? (size_t)a.Mp * a.K * 4 : (size_t)a.Mp * qf_row_bytes(&a);
            diff = memcmp(a.sc, b.sc, scb) != 0;
            if (a.mn && !diff) diff = memcmp(a.mn, b.mn, scb) != 0;
            if (!a.q || !b.q) diff = (a.q != b.q);
            else if (!diff) diff = memcmp(a.q, b.q, qb) != 0;
        }
        if (diff) { printf("DIFF %s (type %d %dx%d)\n", t->name, t->type, M, K); bad++; }
        n++;
        qf_free(&a); qf_free(&b); free(src);
    }
    gguf_close(&g);
    printf("%d tensors compared, %d differ\n", n, bad);
    return bad ? 1 : 0;
}
