// test_longrun.c — a 240-token greedy run must not drift away from a cold
// prefill of the same sequence.
//
// The incremental path carries the recurrent state (conv ring, delta-net
// matrices) and the KV cache step by step; the batched prefill path rebuilds
// the same prefix in one weight pass. If the carried state slowly diverges
// (a broken scan, a wrong KV append, an attention bug that only shows after
// many steps), the next-token distribution will peel away from the cold
// recomputation. Short tests cannot see that, and a text-only "looks sane"
// check is not a gate.
//
// So: generate 240 tokens greedily, remembering the logits at a few
// checkpoints; then at each checkpoint restore the prompt snapshot and
// re-prefill the recorded suffix, and compare the logits. The tokens are fixed
// by the first pass, so both arms see exactly the same sequence.
//
//   test_longrun [model.gguf] [N]
//
// Cosine must stay >= 0.999 at every checkpoint. KLLM_LONGRUN_MIN overrides
// the floor and KLLM_LONGRUN_EVERY the checkpoint spacing.
#include "runtime.h"
#include "kl_platform.h"
#include "test_model.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>

#define MAXN 1024

static double cosine(const float *a, const float *b, int n, int *top_a, int *top_b) {
    double dot = 0, na = 0, nb = 0;
    int ia = 0, ib = 0;
    for (int i = 0; i < n; i++) {
        dot += (double)a[i] * b[i];
        na  += (double)a[i] * a[i];
        nb  += (double)b[i] * b[i];
        if (a[i] > a[ia]) ia = i;
        if (b[i] > b[ib]) ib = i;
    }
    *top_a = ia;
    *top_b = ib;
    return (na > 0 && nb > 0) ? dot / sqrt(na * nb) : 0.0;
}

int main(int argc, char **argv) {
    const char *path = test_model_path(argc, argv);
    int N = argc > 2 ? atoi(argv[2]) : 240;
    if (N < 2 || N > MAXN) N = 240;
    if (kl_file_readable(path)) { printf("  SKIP (no model at %s)\n", path); return 0; }

    double floor_cos = 0.999;
    // The opt-in f16 cache is the tighter reference, but there the incremental
    // and batched GEMV variants round differently (same class as
    // test_prefill_b), which lands around 0.99. q8 is the default and has to
    // stay near-exact.
    {
        const char *k = getenv("KLLM_KV_K"), *v = getenv("KLLM_KV_V");
        int kk = k ? atoi(k) : 1, vv = v ? atoi(v) : 1;
        if (kk == 0 || vv == 0) floor_cos = 0.98;
    }
    const char *fe = getenv("KLLM_LONGRUN_MIN");
    if (fe) floor_cos = atof(fe);
    int every = 60;
    const char *ee = getenv("KLLM_LONGRUN_EVERY");
    if (ee) { int v = atoi(ee); if (v >= 1 && v <= N) every = v; }

    Runtime *rt = rt_new(path, 2048);
    if (!rt) { fprintf(stderr, "rt_new failed\n"); return 1; }
    if (!rt_gpu_active(rt)) { printf("  SKIP (CPU backend; drift gate needs the GPU path)\n"); rt_free(rt); return 0; }
    const int V = rt_n_vocab(rt);
    float *logits = malloc((size_t)V * 4);
    float *saved  = malloc((size_t)V * 4 * (size_t)(N / every + 2));
    int  *ids     = malloc(sizeof(int) * (size_t)(N + 64));
    int   check_t[MAXN / 2 + 4], nchk = 0;
    if (!logits || !saved || !ids) { fprintf(stderr, "oom\n"); return 1; }

    // A fixed 16-token prompt (valid ids that exercise plain token rows). It
    // does not need to be text: the gate is about state drift, not language.
    const int NP = 16;
    for (int i = 0; i < NP; i++) ids[i] = 1 + (i * 37) % 500;
    if (rt_prefill(rt, ids, NP)) { fprintf(stderr, "prompt prefill failed\n"); return 1; }

    RtSnap *s0 = rt_snapshot(rt);
    if (!s0) { printf("  SKIP (no snapshot, not enough free VRAM)\n"); rt_free(rt); return 0; }

    // Phase 1: greedy generation, record logits at checkpoints.
    int gen = 0;
    for (; gen < N; gen++) {
        if (gen > 0 && gen % every == 0) {
            memcpy(saved + (size_t)nchk * V, rt_logits(rt), (size_t)V * 4);
            check_t[nchk++] = gen;
        }
        int tok = rt_greedy(rt);
        if (tok < 0) break;
        ids[NP + gen] = tok;
        if (rt_feed(rt, tok)) break;
    }
    // Always check the final step too (covers N not divisible by `every`).
    if (gen > 0 && (nchk == 0 || check_t[nchk - 1] != gen)) {
        memcpy(saved + (size_t)nchk * V, rt_logits(rt), (size_t)V * 4);
        check_t[nchk++] = gen;
    }
    if (nchk == 0) { printf("  SKIP (no checkpoint)\n"); rt_snapshot_free(s0); rt_free(rt); return 0; }

    // Phase 2: rebuild each checkpoint from the prompt snapshot and compare.
    int fails = 0;
    double worst = 1.0;
    for (int c = 0; c < nchk; c++) {
        int t = check_t[c];
        if (rt_restore(rt, s0)) { fprintf(stderr, "restore failed at %d\n", t); fails++; break; }
        // rt_prefill(ids, t) runs t-1 tokens batched plus the last one through
        // the LM head, i.e. exactly the state that produced logits at step t.
        int rc = (t == 0) ? 0 : rt_prefill(rt, ids + NP, t);
        if (rc) { fprintf(stderr, "re-prefill failed at %d (ctx?)\n", t); fails++; continue; }
        int ta, tb;
        double cs = cosine(rt_logits(rt), saved + (size_t)c * V, V, &ta, &tb);
        int ok = cs >= floor_cos;
        if (!ok) fails++;
        if (cs < worst) worst = cs;
        printf("  %s step %-4d cos=%.8f top=%s\n", ok ? "PASS" : "FAIL", t, cs,
               ta == tb ? "same" : "DIFF");
    }

    printf("%d checkpoint(s), %d failure(s), worst cos=%.8f, floor=%.5f\n",
           nchk, fails, worst, floor_cos);
    rt_snapshot_free(s0);
    free(logits); free(saved); free(ids);
    rt_free(rt);
    return fails ? 1 : 0;
}
