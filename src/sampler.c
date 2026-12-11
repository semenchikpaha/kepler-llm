// sampler.c — see sampler.h. No dependencies beyond libm.
#include "sampler.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

void sp_defaults(SampleParams *p) {
    p->temp = 0.7f;
    p->top_k = 20;
    p->top_p = 0.8f;
    p->min_p = 0.0f;
    p->repeat_penalty = 1.0f;   // overridden by config; 0 = off
    p->repeat_last = 64;
    p->bias_ids = NULL;
    p->bias_vals = NULL;
    p->n_bias = 0;
    p->seed = 0x9E3779B97F4A7C15ull;
}

uint64_t sp_splitmix64(uint64_t *state) {
    uint64_t z = (*state += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

float sp_rng_f32(uint64_t *state) {
    // 24 high bits -> [0,1) with exactly 2^-24 granularity.
    return (float)(sp_splitmix64(state) >> 40) * (1.0f / 16777216.0f);
}

typedef struct { float v; int id; } Cand;

// Min-heap on v: root is the smallest of the retained top-cap candidates.
static void heap_sift_down(Cand *h, int n, int i) {
    for (;;) {
        int l = 2 * i + 1, r = l + 1, m = i;
        if (l < n && h[l].v < h[m].v) m = l;
        if (r < n && h[r].v < h[m].v) m = r;
        if (m == i) return;
        Cand t = h[i]; h[i] = h[m]; h[m] = t;
        i = m;
    }
}

static void heap_push(Cand *h, int *n, int cap, Cand c) {
    if (*n < cap) {
        int i = (*n)++;
        h[i] = c;
        while (i > 0) {                       // sift up
            int par = (i - 1) / 2;
            if (h[par].v <= h[i].v) break;
            Cand t = h[par]; h[par] = h[i]; h[i] = t;
            i = par;
        }
    } else if (c.v > h[0].v) {
        h[0] = c;
        heap_sift_down(h, *n, 0);
    }
}

// Descending by value, ties resolved by ascending id (deterministic).
static int cand_cmp(const void *a, const void *b) {
    const Cand *x = a, *y = b;
    if (x->v < y->v) return 1;
    if (x->v > y->v) return -1;
    return (x->id > y->id) - (x->id < y->id);
}

static int int_cmp(const void *a, const void *b) {
    int x = *(const int *)a, y = *(const int *)b;
    return (x > y) - (x < y);
}

// logit after the repetition penalty (positive values shrink, negative grow)
static inline float penalize(float v, float p) {
    return v > 0.0f ? v / p : v * p;
}

// Sparse additive bias, sorted by id so the O(n) scan can merge it with a
// cursor instead of searching the caller's array for every token.
typedef struct { int id; float v; } Bias;
static int bias_cmp(const void *a, const void *b) {
    int x = ((const Bias *)a)->id, y = ((const Bias *)b)->id;
    return (x > y) - (x < y);
}
#define SP_MAX_BIAS 256

int sp_sample_allow(const float *logits, int n, const int *hist, int n_hist,
                    const SampleParams *p, uint64_t *rng, const unsigned char *allow) {
    if (!logits || n <= 0 || !p) return -1;

    Bias bias[SP_MAX_BIAS];
    int nb = 0;
    if (p->bias_ids && p->bias_vals && p->n_bias > 0) {
        int lim = p->n_bias < SP_MAX_BIAS ? p->n_bias : SP_MAX_BIAS;
        for (int i = 0; i < lim; i++) {
            int id = p->bias_ids[i];
            if (id < 0 || id >= n) continue;
            bias[nb].id = id; bias[nb].v = p->bias_vals[i]; nb++;
        }
        if (nb > 1) qsort(bias, (size_t)nb, sizeof(Bias), bias_cmp);
    }

    // Distinct history tokens inside the repeat window, then sorted ascending
    // so a single cursor can merge them into the O(n) scan below.
    int recent[256], n_recent = 0;
    if (p->repeat_penalty > 1.0f && p->repeat_last > 0 && hist && n_hist > 0) {
        int win = p->repeat_last < 256 ? p->repeat_last : 256;
        int lo = n_hist - win; if (lo < 0) lo = 0;
        for (int i = n_hist - 1; i >= lo; i--) {
            int t = hist[i];
            if (t < 0 || t >= n) continue;
            int dup = 0;
            for (int j = 0; j < n_recent; j++) if (recent[j] == t) { dup = 1; break; }
            if (!dup) recent[n_recent++] = t;
        }
        qsort(recent, (size_t)n_recent, sizeof(int), int_cmp);
    }
    const float rp = p->repeat_penalty;

    // Greedy: exact argmax over penalized logits, lowest id wins ties.
    // The penalty map is applied inline, so the caller's logits are untouched
    // and no full-vocabulary copy is needed.
    if (!(p->temp > 0.0f)) {
        int bi = 0, rp_i = 0, bzi = 0;
        float bv = -INFINITY;
        int seen = 0;
        for (int i = 0; i < n; i++) {
            while (rp_i < n_recent && recent[rp_i] < i) rp_i++;
            while (bzi < nb && bias[bzi].id < i) bzi++;
            if (allow && !allow[i]) continue;
            float v = (rp_i < n_recent && recent[rp_i] == i) ? penalize(logits[i], rp) : logits[i];
            if (bzi < nb && bias[bzi].id == i) v += bias[bzi].v;
            if (!seen || v > bv) { bv = v; bi = i; seen = 1; }
        }
        if (!seen) return -1;
        return bi;
    }

    // Candidate window: never sort the full vocabulary. With a positive
    // top_k the heap holds exactly that many, otherwise a 1024 floor keeps
    // top_p/min_p meaningful.
    int cap = p->top_k > 0 ? p->top_k : 1024;
    if (cap > n) cap = n;
    // The common case (top_k <= 1024) fits on the stack: sampling happens once
    // per token, so avoiding two heap calls here is cheap to do and keeps the
    // hot path allocation-free. Larger windows still fall back to malloc.
    enum { SP_STACK_CAND = 1024 };
    Cand stack_heap[SP_STACK_CAND];
    Cand *heap = cap <= SP_STACK_CAND ? stack_heap : malloc((size_t)cap * sizeof(Cand));
    if (!heap) return -1;
    int hn = 0, rp_i = 0, bzi = 0;
    for (int i = 0; i < n; i++) {
        while (rp_i < n_recent && recent[rp_i] < i) rp_i++;
        while (bzi < nb && bias[bzi].id < i) bzi++;
        if (allow && !allow[i]) continue;
        float v = (rp_i < n_recent && recent[rp_i] == i) ? penalize(logits[i], rp) : logits[i];
        if (bzi < nb && bias[bzi].id == i) v += bias[bzi].v;
        if (hn < cap) {
            heap_push(heap, &hn, cap, (Cand){ v, i });
        } else if (v > heap[0].v) {         // fast reject: most logits lose
            heap[0] = (Cand){ v, i };
            heap_sift_down(heap, hn, 0);
        }
    }

    if (hn == 0) {   // grammar left nothing to pick
        if (heap != stack_heap) free(heap);
        return -1;
    }
    int nc = hn;
    qsort(heap, (size_t)nc, sizeof(Cand), cand_cmp);

    // exp((v - max)/temp); max is heap[0], so the largest value maps to 1.0.
    float stack_prob[SP_STACK_CAND];
    float *prob = nc <= SP_STACK_CAND ? stack_prob : malloc((size_t)nc * sizeof(float));
    if (!prob) { if (heap != stack_heap) free(heap); return -1; }
    const float maxv = heap[0].v;
    const float inv_t = 1.0f / p->temp;
    for (int i = 0; i < nc; i++) {
        float e = expf((heap[i].v - maxv) * inv_t);
        prob[i] = (e == e) ? e : 0.0f;         // NaN -> 0, keep going
    }

    if (p->top_k > 0 && p->top_k < nc) nc = p->top_k;

    // min_p: threshold relative to the most likely token (whose prob is 1.0).
    if (p->min_p > 0.0f) {
        int keep = 0;
        while (keep < nc && prob[keep] >= p->min_p) keep++;
        if (keep > 0) nc = keep;
    }

    // top_p over the surviving prefix; keep the token that crosses the mass.
    if (p->top_p > 0.0f && p->top_p < 1.0f) {
        double total = 0;
        for (int i = 0; i < nc; i++) total += prob[i];
        double target = (double)p->top_p * total, acc = 0;
        int keep = nc;
        for (int i = 0; i < nc; i++) {
            acc += prob[i];
            if (acc >= target) { keep = i + 1; break; }
        }
        nc = keep;
    }

    double sum = 0;
    for (int i = 0; i < nc; i++) sum += prob[i];
    if (!(sum > 0.0)) {                        // underflow: most likely token
        int r = heap[0].id;
        if (prob != stack_prob) free(prob);
        if (heap != stack_heap) free(heap);
        return r;
    }

    double r = (double)sp_rng_f32(rng) * sum, acc = 0;
    int pick = nc - 1;
    for (int i = 0; i < nc; i++) {
        acc += prob[i];
        if (r < acc) { pick = i; break; }
    }
    int id = heap[pick].id;
    if (prob != stack_prob) free(prob);
    if (heap != stack_heap) free(heap);
    return id;
}

int sp_sample(const float *logits, int n, const int *hist, int n_hist,
              const SampleParams *p, uint64_t *rng) {
    return sp_sample_allow(logits, n, hist, n_hist, p, rng, NULL);
}
