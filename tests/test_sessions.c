// test_sessions.c — two sessions on one loaded model must not share state.
//
// Stage 1 splits the weights (one copy) from the per-session KV cache,
// recurrent state, scratch and history. This test loads the model once, runs
// two different prompts through two sessions while interleaving their tokens,
// and checks each session's logits against a run of the same prompt done
// alone. Then it resets one session and verifies the other is untouched.
//
//   test_sessions [model.gguf]
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>

static int compare(const float *a, const float *b, int n, double *cos_out) {
    double dot = 0, na = 0, nb = 0;
    int ia = 0, ib = 0;
    for (int i = 0; i < n; i++) {
        dot += (double)a[i] * b[i];
        na += (double)a[i] * a[i];
        nb += (double)b[i] * b[i];
        if (a[i] > a[ia]) ia = i;
        if (b[i] > b[ib]) ib = i;
    }
    *cos_out = (na > 0 && nb > 0) ? dot / sqrt(na * nb) : 0.0;
    return ia == ib;
}

// Run a prompt plus `k` fed tokens in a session of its own, copying logits.
static int run_alone(RtModel *mdl, const int *ids, int n,
                     const int *feed, int k, float *out, int V) {
    Runtime *r = rt_session_new(mdl);
    if (!r) return -1;
    int rc = -1;
    if (rt_prefill(r, ids, n) == 0) {
        for (int i = 0; i < k; i++)
            if (rt_feed(r, feed[i])) goto done;
        memcpy(out, rt_logits(r), (size_t)V * 4);
        rc = 0;
    }
done:
    rt_session_free(r);
    return rc;
}

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1]
                                : "/home/semen4ik/models/Qwen3.5-0.8B-MTP-Q4_K_M.gguf";
    if (access(path, R_OK)) { printf("  SKIP (no model at %s)\n", path); return 0; }

    RtModel *mdl = rt_model_load(path, 512);
    if (!mdl) { fprintf(stderr, "load failed: %s\n", path); return 1; }

    Runtime *A = rt_session_new(mdl);
    Runtime *B = rt_session_new(mdl);
    if (!A || !B) { fprintf(stderr, "session_new failed\n"); return 1; }

    const int V = rt_n_vocab(A);
    float *refA = malloc((size_t)V * 4), *refB = malloc((size_t)V * 4);
    float *gotA = malloc((size_t)V * 4), *gotB = malloc((size_t)V * 4);
    float *gotA2 = malloc((size_t)V * 4), *b_before = malloc((size_t)V * 4);
    if (!refA || !refB || !gotA || !gotB || !gotA2 || !b_before) return 1;

    int idsA[16], idsB[16], feedA[8], feedB[8];
    const int nA = 12, nB = 9, kA = 5, kB = 4;
    for (int i = 0; i < nA; i++) idsA[i] = 1 + (i * 37) % 500;
    for (int i = 0; i < nB; i++) idsB[i] = 1 + (i * 53 + 7) % 500;
    for (int i = 0; i < kA; i++) feedA[i] = 1 + (i * 71 + 3) % 500;
    for (int i = 0; i < kB; i++) feedB[i] = 1 + (i * 29 + 11) % 500;

    int fails = 0;

    if (run_alone(mdl, idsA, nA, feedA, kA, refA, V) ||
        run_alone(mdl, idsB, nB, feedB, kB, refB, V)) {
        fprintf(stderr, "reference run failed\n");
        return 1;
    }

    if (rt_prefill(A, idsA, nA) || rt_prefill(B, idsB, nB)) {
        fprintf(stderr, "prefill failed\n");
        return 1;
    }
    // Interleave the fed tokens so any shared scratch would be overwritten
    // between the two sessions' steps.
    for (int i = 0; i < (kA > kB ? kA : kB); i++) {
        if (i < kA && rt_feed(A, feedA[i])) { fprintf(stderr, "feed A failed\n"); return 1; }
        if (i < kB && rt_feed(B, feedB[i])) { fprintf(stderr, "feed B failed\n"); return 1; }
    }
    memcpy(gotA, rt_logits(A), (size_t)V * 4);
    memcpy(gotB, rt_logits(B), (size_t)V * 4);

    double ca, cb;
    int ta = compare(refA, gotA, V, &ca);
    int tb = compare(refB, gotB, V, &cb);
    const double need = 0.9999;
    if (!ta || !tb || ca < need || cb < need) fails++;
    printf("  %s isolated: cos A=%.8f B=%.8f top=%s\n",
           (!ta || !tb || ca < need || cb < need) ? "FAIL" : "PASS",
           ca, cb, (ta && tb) ? "same" : "differ");

    // Reset A (its own KV/state/history) and replay the same prompt. B's
    // logits and position must not move.
    int posA = rt_pos(A), posB = rt_pos(B);
    memcpy(b_before, gotB, (size_t)V * 4);
    rt_reset(A);
    if (rt_pos(A) != 0) { printf("  FAIL reset pos A=%d\n", rt_pos(A)); fails++; }
    if (rt_pos(B) != posB) { printf("  FAIL reset moved B pos %d->%d\n", posB, rt_pos(B)); fails++; }
    if (memcmp(b_before, rt_logits(B), (size_t)V * 4) != 0) {
        printf("  FAIL reset A changed B logits\n"); fails++;
    }
    if (rt_prefill(A, idsA, nA) == 0) {
        for (int i = 0; i < kA; i++) rt_feed(A, feedA[i]);
        memcpy(gotA2, rt_logits(A), (size_t)V * 4);
        double c2;
        int t2 = compare(refA, gotA2, V, &c2);
        if (!t2 || c2 < need) { printf("  FAIL replay A cos=%.8f\n", c2); fails++; }
        else printf("  PASS replay after reset: cos A=%.8f pos_old=%d\n", c2, posA);
    } else { printf("  FAIL replay prefill\n"); fails++; }

    printf("%d failure(s)\n", fails);
    rt_session_free(A);
    rt_session_free(B);
    rt_model_free(mdl);
    return fails ? 1 : 0;
}
