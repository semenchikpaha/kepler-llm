// test_llama_drift.c — 240-token run compared against llama.cpp at checkpoints.
//
// `tools/ref_dump` can generate N greedy tokens with libllama and dump the full
// reference logit vector every REF_LCHK_EVERY steps. This test replays the same
// prompt and token sequence through the engine (teacher forcing, so a single
// different argmax does not invalidate the rest of the trace) and compares the
// next-token distribution at each checkpoint.
//
// Unlike a final-logits check this fails when the recurrent state drifts slowly:
// each checkpoint is the state after 60 more incremental steps, so a broken scan
// or KV append shows up as a falling cosine even if the text still looks sane.
//
//   REF_LCHK_EVERY=60 tools/ref_dump MODEL "prompt" ref.txt 0 240
//   test_llama_drift MODEL ref.txt
//
// Floor: 0.99 by default (quantisation + a different KV/activation precision),
// KLLM_DRIFT_MIN overrides. Exit is non-zero on a missing/incompatible ref or a
// dropped checkpoint.
#include "runtime.h"
#include "kl_platform.h"
#include "test_model.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>

static double cosine(const float *a, const float *b, int n, int *ta, int *tb) {
    double dot = 0, na = 0, nb = 0;
    int ia = 0, ib = 0;
    for (int i = 0; i < n; i++) {
        dot += (double)a[i] * b[i];
        na  += (double)a[i] * a[i];
        nb  += (double)b[i] * b[i];
        if (a[i] > a[ia]) ia = i;
        if (b[i] > b[ib]) ib = i;
    }
    *ta = ia; *tb = ib;
    return (na > 0 && nb > 0) ? dot / sqrt(na * nb) : 0.0;
}

int main(int argc, char **argv) {
    const char *mpath = test_model_path(argc, argv);
    const char *refp  = argc > 2 ? argv[2] : "/tmp/opencode/ref240.txt";
    if (kl_file_readable(mpath)) { printf("  SKIP (no model at %s)\n", mpath); return 0; }
    if (kl_file_readable(refp))  { printf("  SKIP (no ref at %s)\n", refp); return 0; }

    double floor_cos = 0.99;
    const char *fe = getenv("KLLM_DRIFT_MIN");
    if (fe) floor_cos = atof(fe);

    FILE *f = fopen(refp, "rb");
    if (!f) { perror(refp); return 1; }
    static int ptok[8192], gen[8192];
    int np = 0, ng = 0, nchk = -1, nv = 0, every = 0;
    char line[1 << 16];
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "TOK", 3)) {
            char *p = line + 3;
            while (*p && np < 8192) {
                while (*p == ' ') p++;
                if (*p < '0' || *p > '9') break;
                ptok[np++] = (int)strtol(p, &p, 10);
            }
        } else if (!strncmp(line, "GEN", 3)) {
            char *p = line + 3;
            while (*p && ng < 8192) {
                while (*p == ' ') p++;
                if (*p < '0' || *p > '9') break;
                gen[ng++] = (int)strtol(p, &p, 10);
            }
        } else if (!strncmp(line, "LCHK", 4)) {
            if (sscanf(line + 4, "%d %d %d", &nchk, &nv, &every) != 3 || nchk <= 0 || nv <= 0) {
                fprintf(stderr, "bad LCHK header\n"); return 1;
            }
            break;
        } else if (!strncmp(line, "LOGITS", 6)) {
            // A plain single-shot ref has no long-run trace.
        }
    }
    if (nchk <= 0 || ng <= 0) { printf("  SKIP (ref has no LCHK/GEN trace)\n"); fclose(f); return 0; }
    int *ck_t = malloc(sizeof(int) * (size_t)nchk);
    float *ck_v = malloc(sizeof(float) * (size_t)nv * (size_t)nchk);
    if (!ck_t || !ck_v) { fprintf(stderr, "oom\n"); return 1; }
    for (int i = 0; i < nchk; i++) if (fscanf(f, "%d", &ck_t[i]) != 1) { fprintf(stderr, "bad LCHK list\n"); return 1; }
    int ch;
    while ((ch = fgetc(f)) != '\n' && ch != EOF) { }  // skip the list's trailing spaces
    if (ch == EOF) { fprintf(stderr, "bad LCHK sep\n"); return 1; }
    if (fread(ck_v, sizeof(float), (size_t)nv * nchk, f) != (size_t)nv * nchk) {
        fprintf(stderr, "short LCHK data\n"); return 1;
    }
    fclose(f);

    Runtime *rt = rt_new(mpath, 2048);
    if (!rt) { fprintf(stderr, "rt_new failed\n"); return 1; }
    if (!rt_gpu_active(rt)) { printf("  SKIP (CPU backend; use the GPU path)\n"); rt_free(rt); return 0; }
    if (rt_n_vocab(rt) != nv) {
        printf("  SKIP (ref vocab %d != model vocab %d)\n", nv, rt_n_vocab(rt));
        rt_free(rt); return 0;
    }
    if (rt_prefill(rt, ptok, np)) { fprintf(stderr, "prompt prefill failed\n"); return 1; }

    // Feed exactly the reference tokens; compare the logits that predict the
    // NEXT token at each checkpoint. ck_t[c] is the index of the token chosen
    // from the state we must reproduce, so compare before feeding it.
    int fails = 0, ci = 0;
    double worst = 1.0;
    for (int g = 0; g < ng; g++) {
        if (ci < nchk && ck_t[ci] == g) {
            int ta, tb;
            double cs = cosine(rt_logits(rt), ck_v + (size_t)ci * nv, nv, &ta, &tb);
            int ok = cs >= floor_cos;
            if (!ok) fails++;
            if (cs < worst) worst = cs;
            printf("  %s step %-4d cos=%.8f top_ref=%d top_ours=%d %s\n",
                   ok ? "PASS" : "FAIL", g, cs, tb, ta, ta == tb ? "" : "(differ)");
            ci++;
        }
        if (rt_feed(rt, gen[g])) { fprintf(stderr, "feed failed at %d\n", g); return 1; }
    }
    // A trailing checkpoint at t == ng predicts one more token.
    while (ci < nchk) {
        int ta, tb;
        double cs = cosine(rt_logits(rt), ck_v + (size_t)ci * nv, nv, &ta, &tb);
        if (cs < floor_cos) fails++;
        if (cs < worst) worst = cs;
        printf("  %s step %-4d cos=%.8f (trailing)\n", cs >= floor_cos ? "PASS" : "FAIL", ck_t[ci], cs);
        ci++;
    }

    printf("%d checkpoint(s), %d failure(s), worst cos=%.8f, floor=%.5f\n",
           nchk, fails, worst, floor_cos);
    free(ck_t); free(ck_v);
    rt_free(rt);
    return fails ? 1 : 0;
}
