// fuzz_json.c — fuzz the constrained-decoding JSON grammar.
//
// jgram_feed() runs on every candidate token's bytes, so it must never read
// or write outside the small POD state no matter how hostile the byte string
// is. This harness feeds random garbage, truncations and mutations of valid
// documents, plus a set of known-good/known-bad cases, under ASan/UBSan.
//
// Not part of `make test`: run `make fuzz` or
//   KLLM_FUZZ_ITERS=200000 ./tools/fuzz_json
#include "jsongram.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__SANITIZE_ADDRESS__)
#define HAVE_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define HAVE_ASAN 1
#endif
#endif
#ifndef HAVE_ASAN
#define HAVE_ASAN 0
#endif

static uint64_t rng_state = 0x243f6a8885a308d3ULL;

static uint64_t rnd(void) {
    uint64_t x = rng_state;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return rng_state = x;
}

static unsigned rnd_below(unsigned n) { return n ? (unsigned)(rnd() % n) : 0; }

// Copy-and-feed: the sampler always feeds a copy, so a rejected prefix must
// not matter. Updates `g` in place; returns 0 if the whole prefix stayed valid.
static int feed_all(JsonGram *g, const unsigned char *b, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (jgram_feed(g, b + i, 1)) return -1;
    return 0;
}

static int valid_cases(int *n) {
    static const char *docs[] = {
        "{}", "[]", "0", "-0", "12", "-12", "1.5", "1e10", "-1.2e-3",
        "true", "false", "null",
        "\"\"", "\"x\"", "\"a\\\"b\"", "\"\\u00e9\"", "\"\\n\\t\"",
        "{\"a\":1}", "{\"a\":[1,2,3]}", "[{\"a\":{}}]",
        " { \"a\" : [ true , null ] } ",
        "[1,2,[3,[4,[5]]]]", "{\"\":\"\",\"k\":-1.25e+2}",
    };
    int fails = 0;
    for (size_t i = 0; i < sizeof docs / sizeof docs[0]; i++) {
        JsonGram g;
        jgram_reset(&g);
        const unsigned char *b = (const unsigned char *)docs[i];
        size_t n = strlen(docs[i]);
        if (feed_all(&g, b, n) == 0 && !jgram_complete(&g)) {
            fprintf(stderr, "valid doc not complete: %s\n", docs[i]);
            fails++;
        }
    }
    *n += (int)(sizeof docs / sizeof docs[0]);
    return fails;
}

static int invalid_cases(int *n) {
    static const char *docs[] = {
        "", "{", "[", "}", "]", "tru", "fals", "nul",
        "{\"a\"}", "{\"a\":}", "{,}", "[1,]", "[1 2]", "01", "1.",
        "\"\\q\"", "\"\\u12\"", "\"unterminated", "{\"a\":1,}",
        "123abc", "true false", "[][]",
    };
    int fails = 0;
    for (size_t i = 0; i < sizeof docs / sizeof docs[0]; i++) {
        JsonGram g;
        jgram_reset(&g);
        const unsigned char *b = (const unsigned char *)docs[i];
        size_t n = strlen(docs[i]);
        if (feed_all(&g, b, n) == 0 && jgram_complete(&g)) {
            fprintf(stderr, "invalid doc accepted: %s\n", docs[i]);
            fails++;
        }
    }
    *n += (int)(sizeof docs / sizeof docs[0]);
    return fails;
}

static int object_mode_cases(int *n) {
    static const char *bad[] = { "1", "\"x\"", "true", "null" };
    static const char *good[] = { "{}", "{\"a\":1}", "[]", "[1]" };
    int fails = 0;
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        JsonGram g;
        jgram_reset_object(&g);
        const unsigned char *b = (const unsigned char *)bad[i];
        if (feed_all(&g, b, strlen(bad[i])) == 0 && jgram_complete(&g)) {
            fprintf(stderr, "object mode accepted bare value: %s\n", bad[i]);
            fails++;
        }
    }
    for (size_t i = 0; i < sizeof good / sizeof good[0]; i++) {
        JsonGram g;
        jgram_reset_object(&g);
        const unsigned char *b = (const unsigned char *)good[i];
        if (feed_all(&g, b, strlen(good[i])) == 0 && !jgram_complete(&g)) {
            fprintf(stderr, "object mode rejected: %s\n", good[i]);
            fails++;
        }
    }
    *n += (int)(sizeof bad / sizeof bad[0] + sizeof good / sizeof good[0]);
    return fails;
}

int main(void) {
    unsigned iters = 20000;
    const char *e = getenv("KLLM_FUZZ_ITERS");
    if (e && atoi(e) > 0) iters = (unsigned)atoi(e);

    int fails = 0, checks = 0;
    fails += valid_cases(&checks);
    fails += invalid_cases(&checks);
    fails += object_mode_cases(&checks);

    static const char *seeds[] = {
        "{\"a\":[1,2,{\"b\":true}]}", "[1,-2.5e3,\"x\\u00e9\"]", "null",
    };
    unsigned char buf[96];

    for (unsigned it = 0; it < iters && fails == 0; it++) {
        size_t n;
        int mode = (int)rnd_below(3);
        if (mode == 0) {
            // Pure garbage, biased towards structural bytes so it reaches deep
            // states instead of dying on the first byte.
            static const char alpha[] = "{}[],:\"\\0123456789.eE+-truefalsnl \t\n";
            n = 1 + rnd_below(sizeof buf);
            for (size_t i = 0; i < n; i++) {
                if (rnd_below(4) == 0) buf[i] = (unsigned char)rnd();
                else buf[i] = (unsigned char)alpha[rnd_below(sizeof alpha - 1)];
            }
        } else {
            // Truncation or single-byte mutation of a valid document.
            const char *s = seeds[rnd_below(sizeof seeds / sizeof seeds[0])];
            n = strlen(s);
            memcpy(buf, s, n);
            if (mode == 1) {
                n = rnd_below(n + 1);
            } else {
                size_t k = rnd_below(n);
                buf[k] ^= (unsigned char)(1u << rnd_below(8));
            }
        }

        JsonGram g;
        if (rnd_below(2)) jgram_reset(&g); else jgram_reset_object(&g);
        size_t cut = rnd_below(n + 1);
        // Feed the prefix in one call, then the rest byte by byte, so both
        // entry points and a mid-stream rejection are exercised.
        if (cut) jgram_feed(&g, buf, (int)cut);
        for (size_t i = cut; i < n; i++) {
            JsonGram copy = g;
            if (jgram_feed(&copy, buf + i, 1) == 0) g = copy;
        }
        // Touch every query on whatever state we ended in.
        for (int c = 0; c < 256; c++) {
            int can = jgram_can_byte(&g, c);
            if (can != 0 && can != 1) { fprintf(stderr, "can_byte=%d\n", can); fails++; break; }
        }
        (void)jgram_complete(&g);
        checks++;
    }

    printf("json fuzz: %d checks, %d iterations, %d failures%s\n",
           checks, iters, fails, HAVE_ASAN ? " (ASan)" : "");
    return fails ? 1 : 0;
}
