// fuzz_jstr.c — mutation/truncation fuzzer for the JSON string reader j_str.
//
// j_str() decodes request bodies (model names, chat content, tool arguments),
// so hostile bytes in a quoted string must never read or write outside the
// caller's buffer. This harness feeds random bytes, valid escapes, truncations
// and mutations under ASan/UBSan, and checks the known-good decodings,
// including UTF-16 surrogate pairs.
//
// Not part of `make test`: run `make fuzz` or
//   KLLM_FUZZ_ITERS=200000 ./tools/fuzz_jstr
#include "serve_http.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// serve_http.c assigns the status only from http_reply(); nothing here calls
// it, but the linker still needs the definition.
int g_status = 0;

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

static uint64_t rng_state = 0x9e3779b97f4a7c15ULL;
static uint64_t rnd(void) {
    uint64_t x = rng_state;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return rng_state = x;
}
static unsigned rnd_below(unsigned n) { return n ? (unsigned)(rnd() % n) : 0; }

static int failures;

// Decode a NUL-terminated document and compare the result byte for byte.
static void expect(const char *doc, const char *want) {
    J j = { doc, doc + strlen(doc) };
    char *got = j_str(&j);
    int ok = got && !strcmp(got, want);
    if (!ok)
        fprintf(stderr, "fuzz_jstr: decode mismatch: %s -> %s (want %s)\n",
                doc, got ? got : "(null)", want);
    if (!ok) failures++;
    free(got);
}

static int valid_cases(void) {
    expect("\"\"", "");
    expect("\"plain\"", "plain");
    expect("\"a\\\"b\"", "a\"b");
    expect("\"a\\\\b\"", "a\\b");
    expect("\"a\\/b\"", "a/b");
    expect("\"\\b\\f\\n\\r\\t\"", "\b\f\n\r\t");
    expect("\"\\u0041\"", "A");
    expect("\"\\u00e9\"", "\xC3\xA9");                 // é
    expect("\"\\u20ac\"", "\xE2\x82\xAC");             // €
    expect("\"\\uD83D\\uDE00\"", "\xF0\x9F\x98\x80");  // 😀 surrogate pair
    expect("\"\\uD83D\\uDE00x\"", "\xF0\x9F\x98\x80x");
    expect("\"\\uD83D\"", "\xEF\xBF\xBD");             // lone high -> U+FFFD
    expect("\"\\uDE00\"", "\xEF\xBF\xBD");             // lone low -> U+FFFD
    expect("\"\\uD83Dx\"", "\xEF\xBF\xBDx");           // not a pair -> U+FFFD
    expect("\"\\uZZZZ\"", "\xEF\xBF\xBD");             // bad hex, not NUL
    expect("\"a\\u0000b\"", "a");                      // embedded NUL (C string)

    // A high surrogate cut off by the closing quote must not read past it.
    const char *trunc = "\"\\uD83D";
    J j = { trunc, trunc + strlen(trunc) };
    char *s = j_str(&j);
    free(s);

    // Truncated \u escape returns NULL rather than a partial decode.
    const char *short_u = "\"\\u12";
    J k = { short_u, short_u + strlen(short_u) };
    char *t = j_str(&k);
    if (t) { failures++; fprintf(stderr, "fuzz_jstr: truncated \\u decoded\n"); }
    free(t);

    // Not a string at all.
    const char *num = "123";
    J m = { num, num + strlen(num) };
    char *u = j_str(&m);
    if (u) { failures++; fprintf(stderr, "fuzz_jstr: non-string accepted\n"); }
    free(u);
    return failures;
}

// One arbitrary buffer, decoded as a string body, a value to skip, and a
// member of an object. All three must stay inside [s, end).
static void run_one(const char *buf, size_t n) {
    J j = { buf, buf + n };
    char *s = j_str(&j);
    if (s) {
        for (size_t i = 0; i < n + 1 && s[i]; i++) { /* ASan checks the read */ }
        free(s);
    }

    J k = { buf, buf + n };
    j_skip(&k);
    if (k.s < buf || k.s > buf + n) {
        failures++;
        fprintf(stderr, "fuzz_jstr: j_skip left the buffer\n");
    }

    J o = { buf, buf + n };
    J v;
    if (j_find_key(&o, "k", &v) == 0) {
        char *v2 = j_str(&v);
        free(v2);
    }
}

static void random_body(char *out, size_t *len) {
    static const char *frag[] = {
        "\\", "\\u", "\\uD83D", "\\uDE00", "\\u00", "\\n", "\\\"", "\xC3\xA9",
        "a", "\x00", "\xff", "{", "}", "[", "]", "\"", ":", ",", "0",
    };
    size_t n = 0, max = 1 + rnd_below(63);
    if (rnd_below(4) == 0) max = 1 + rnd_below(300);
    while (n < max) {
        if (rnd_below(3) == 0) {
            const char *f = frag[rnd_below(sizeof frag / sizeof frag[0])];
            size_t m = strlen(f);
            if (n + m > max) break;
            memcpy(out + n, f, m);
            n += m;
        } else {
            out[n++] = (char)rnd();
        }
    }
    *len = n;
}

int main(void) {
    long iters = 20000;
    const char *env = getenv("KLLM_FUZZ_ITERS");
    if (env && atol(env) > 0) iters = atol(env);

    if (valid_cases()) {
        fprintf(stderr, "fuzz_jstr: known-good cases failed\n");
        return 1;
    }

    char buf[512];
    for (long it = 0; it < iters; it++) {
        size_t n;
        switch (rnd_below(4)) {
        case 0: {                       // random garbage, no opening quote
            n = rnd_below(sizeof buf);
            for (size_t i = 0; i < n; i++) buf[i] = (char)rnd();
            run_one(buf, n);
            break;
        }
        case 1:                         // quoted random body
            n = 1;
            buf[0] = '"';
            random_body(buf + 1, &n);
            n += 1;
            if (rnd_below(2)) buf[n++] = '"';
            run_one(buf, n);
            break;
        case 2: {                       // an object with a "k" string
            n = 1;
            buf[0] = '{';
            if (n < sizeof buf - 4) { memcpy(buf + n, "\"k\":", 4); n += 4; }
            buf[n++] = '"';
            size_t m;
            random_body(buf + n, &m);
            n += m;
            if (n < sizeof buf - 2) buf[n++] = '"';
            if (n < sizeof buf - 1) buf[n++] = '}';
            run_one(buf, n);
            break;
        }
        default: {                      // mutate a valid document
            static const char *docs[] = {
                "\"\\uD83D\\uDE00\"", "\"a\\\"b\\\\c\\n\"", "{\"k\":\"v\"}",
                "\"\\u20ac\\u00e9\"", "[\"x\",1]", "\"\\uD800\\uDC00\"",
            };
            const char *d = docs[rnd_below(sizeof docs / sizeof docs[0])];
            n = strlen(d);
            memcpy(buf, d, n);
            unsigned muts = rnd_below(4);
            for (unsigned i = 0; i < muts; i++) {
                if (!n) break;
                size_t at = rnd_below((unsigned)n);
                switch (rnd_below(3)) {
                case 0: buf[at] = (char)rnd(); break;
                case 1: n = at; break;              // truncate
                default: buf[at] ^= (char)(1u << rnd_below(7)); break;
                }
            }
            run_one(buf, n);
            break;
        }
        }
    }

    if (failures) {
        fprintf(stderr, "fuzz_jstr: FAILED (%d)\n", failures);
        return 1;
    }
    printf("j_str fuzz: %ld iterations, 0 failures%s\n", iters,
           HAVE_ASAN ? " (ASan+UBSan)" : "");
    return 0;
}
