// test_sampler.c — sanity checks for the CPU sampler (no GPU, no model).
#include "sampler.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

static int fails;
#define CHECK(cond, name) do { \
    int _ok = (cond) != 0; \
    printf("%-38s %s\n", name, _ok ? "OK" : "FAIL"); \
    if (!_ok) fails++; \
} while (0)

// Deterministic pattern with a clear top-1 somewhere in the middle.
static void make_logits(float *v, int n) {
    for (int i = 0; i < n; i++)
        v[i] = sinf((float)i * 0.37f) * 3.0f + cosf((float)i * 0.011f);
    v[777] = 12.0f;
    v[1234] = 11.5f;
}

int main(void) {
    enum { N = 5000 };
    static float base[N], v[N];
    static int hist[64];
    make_logits(base, N);

    SampleParams p;

    // 1. greedy == argmax, and the input is not modified.
    memcpy(v, base, sizeof v);
    sp_defaults(&p);
    p.temp = 0.0f;
    uint64_t rng = p.seed;
    int t = sp_sample(v, N, NULL, 0, &p, &rng);
    CHECK(t == 777, "greedy picks argmax");
    CHECK(memcmp(v, base, sizeof v) == 0, "logits are left untouched");

    // 2. repetition penalty flips a positive top token that is in history.
    memcpy(v, base, sizeof v);
    p.repeat_penalty = 2.0f;
    p.repeat_last = 64;
    hist[0] = 777;
    t = sp_sample(v, N, hist, 1, &p, &rng);
    CHECK(t == 1234, "repeat penalty demotes recent token");

    // 3. negative logits are pushed further down by the penalty.
    memcpy(v, base, sizeof v);
    p.repeat_penalty = 2.0f;
    p.temp = 0.0f;
    hist[0] = 3;
    int a = sp_sample(v, N, NULL, 0, &p, &rng);
    int b = sp_sample(v, N, hist, 1, &p, &rng);
    CHECK(a == b && v[3] == base[3], "negative-logit penalty keeps argmax");

    // 4. top_k = 1 and tiny top_p collapse to the argmax.
    sp_defaults(&p);
    p.top_k = 1; p.top_p = 0.0f; p.min_p = 0.0f; p.repeat_penalty = 1.0f;
    {
        int ok = 1;
        for (int i = 0; i < 200; i++)
            if (sp_sample(base, N, NULL, 0, &p, &rng) != 777) ok = 0;
        CHECK(ok, "top_k=1 always returns argmax");
    }
    sp_defaults(&p);
    p.top_k = 0; p.top_p = 0.01f; p.min_p = 0.0f; p.repeat_penalty = 1.0f;
    {
        int ok = 1;
        for (int i = 0; i < 200; i++)
            if (sp_sample(base, N, NULL, 0, &p, &rng) != 777) ok = 0;
        CHECK(ok, "top_p=0.01 always returns argmax");
    }

    // 5. determinism: same seed -> same stream, different seed -> different.
    sp_defaults(&p);
    p.top_k = 0; p.top_p = 1.0f; p.min_p = 0.0f; p.repeat_penalty = 1.0f;
    {
        uint64_t r1 = 42, r2 = 42, r3 = 43;
        int same = 1, diff = 0;
        for (int i = 0; i < 500; i++) {
            int x = sp_sample(base, N, NULL, 0, &p, &r1);
            int y = sp_sample(base, N, NULL, 0, &p, &r2);
            int z = sp_sample(base, N, NULL, 0, &p, &r3);
            if (x != y) same = 0;
            if (x != z) diff = 1;
        }
        CHECK(same, "same seed reproduces the stream");
        CHECK(diff, "different seed changes the stream");
    }

    // 6. distribution follows softmax: two candidates at delta = ln 3 -> 3:1.
    {
        static float two[2];
        two[0] = logf(3.0f); two[1] = 0.0f;
        p.temp = 1.0f; p.top_k = 0; p.top_p = 1.0f; p.min_p = 0.0f;
        uint64_t r = 12345;
        int c0 = 0, c1 = 0;
        for (int i = 0; i < 20000; i++) {
            int x = sp_sample(two, 2, NULL, 0, &p, &r);
            if (x == 0) c0++; else if (x == 1) c1++; else { c0 = -1; break; }
        }
        double share = c0 < 0 ? -1 : (double)c0 / (c0 + c1);
        printf("  share(3:1) = %.4f (expect 0.75)\n", share);
        CHECK(share > 0.73 && share < 0.77, "softmax proportions hold");
    }

    // 7. temperature sharpens: delta/temp grows -> share approaches 1.
    {
        static float two[2];
        two[0] = 2.0f; two[1] = 0.0f;
        p.temp = 0.25f; p.top_k = 0; p.top_p = 1.0f; p.min_p = 0.0f;
        uint64_t r = 999;
        int c0 = 0, c1 = 0;
        for (int i = 0; i < 20000; i++) {
            int x = sp_sample(two, 2, NULL, 0, &p, &r);
            if (x == 0) c0++; else if (x == 1) c1++;
        }
        double share = (double)c0 / (c0 + c1);
        printf("  share(temp=0.25) = %.4f (expect 0.9993)\n", share);
        CHECK(share > 0.995, "low temperature sharpens");
    }

    // 8. min_p keeps only the dominant token when the gap is large.
    {
        static float two[2];
        two[0] = 0.0f; two[1] = -20.0f;
        p.temp = 1.0f; p.top_k = 0; p.top_p = 1.0f; p.min_p = 0.5f;
        uint64_t r = 7;
        int ok = 1;
        for (int i = 0; i < 500; i++)
            if (sp_sample(two, 2, NULL, 0, &p, &r) != 0) ok = 0;
        CHECK(ok, "min_p drops negligible tails");
    }

    // 9. top_k window inside a long vocabulary is respected.
    {
        static float many[4096];
        for (int i = 0; i < 4096; i++) many[i] = (float)i;  // ids 4095..4091 are best
        p.temp = 1.0f; p.top_k = 5; p.top_p = 1.0f; p.min_p = 0.0f;
        uint64_t r = 2024;
        int ok = 1;
        for (int i = 0; i < 2000; i++) {
            int x = sp_sample(many, 4096, NULL, 0, &p, &r);
            if (x < 4091) ok = 0;
        }
        CHECK(ok, "top_k=5 stays in the top 5");
    }

    // 9b. A window larger than the stack buffer still works (malloc fallback).
    {
        static float many[4096];
        for (int i = 0; i < 4096; i++) many[i] = (float)i;
        p.temp = 1.0f; p.top_k = 1500; p.top_p = 1.0f; p.min_p = 0.0f;
        uint64_t r = 777;
        int ok = 1;
        for (int i = 0; i < 500; i++) {
            int x = sp_sample(many, 4096, NULL, 0, &p, &r);
            if (x < 4096 - 1500) ok = 0;
        }
        CHECK(ok, "large top_k window uses the fallback correctly");
    }

    // 10. logit bias is additive and applied before candidate selection.
    {
        static float small[8];
        for (int i = 0; i < 8; i++) small[i] = (float)i;   // argmax = 7
        int bid[2] = { 2, 7 };
        float bv[2] = { 100.0f, -100.0f };
        sp_defaults(&p);
        p.temp = 0.0f;
        p.bias_ids = bid; p.bias_vals = bv; p.n_bias = 2;
        uint64_t r = 99;
        CHECK(sp_sample(small, 8, NULL, 0, &p, &r) == 2, "logit bias flips greedy pick");
        p.temp = 1.0f; p.top_k = 0; p.top_p = 1.0f; p.min_p = 0.0f;
        int ok = 1;
        for (int i = 0; i < 500; i++)
            if (sp_sample(small, 8, NULL, 0, &p, &r) != 2) ok = 0;
        CHECK(ok, "biased token stays in the sampling window");
        // A bias id outside the vocabulary is ignored, not a crash.
        int oob = 100; float ov = 5.0f;
        p.bias_ids = &oob; p.bias_vals = &ov; p.n_bias = 1;
        p.temp = 0.0f;
        CHECK(sp_sample(small, 8, NULL, 0, &p, &r) == 7, "out-of-range bias id ignored");
    }

    // 11. degenerate inputs do not crash.
    {
        p.temp = 0.8f; p.top_k = 40; p.top_p = 0.95f; p.min_p = 0.05f;
        CHECK(sp_sample(NULL, 0, NULL, 0, &p, &rng) == -1, "empty input returns -1");
        float one = 0.0f;
        CHECK(sp_sample(&one, 1, NULL, 0, &p, &rng) == 0, "single token returns 0");
        float nanv[3] = { NAN, NAN, NAN };
        int x = sp_sample(nanv, 3, NULL, 0, &p, &rng);
        CHECK(x >= 0 && x < 3, "all-NaN logits still return an id");
    }

    printf(fails ? "\n%d FAILED\n" : "\nall OK\n", fails);
    return fails != 0;
}
