// fuzz_gguf.c — mutation/truncation fuzzer for gguf_open.
//
// The parser is the first thing that touches an untrusted file, so it must
// either reject a broken GGUF or return a structure whose every tensor stays
// inside the mapping. This tool builds a tiny valid GGUF, then feeds it
// truncations, byte mutations and random garbage. A crash or an invariant
// violation exits non-zero; the offending file is kept for reproduction.
//
// Not part of `make test`: run `make fuzz` (ASan+UBSan) or
// `KLLM_FUZZ_ITERS=200000 ./tools/fuzz_gguf` for a longer pass.
// Set KLLM_FUZZ_VERBOSE=1 to see the parser's own diagnostics.
#include "gguf.h"
#include "qfmt.h"
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

static size_t w4(uint8_t *b, size_t o, uint32_t v) { memcpy(b + o, &v, 4); return o + 4; }
static size_t w8(uint8_t *b, size_t o, uint64_t v) { memcpy(b + o, &v, 8); return o + 8; }

// One F32 tensor of 4 values, no metadata. Small enough to mutate every byte.
static size_t make_fixture(uint8_t *b) {
    size_t o = 0;
    memcpy(b + o, "GGUF", 4); o += 4;
    o = w4(b, o, 3);          // version
    o = w8(b, o, 1);          // n_tensors
    o = w8(b, o, 0);          // n_kv
    o = w8(b, o, 1); b[o++] = 'x';   // tensor name
    o = w4(b, o, 1);          // n_dims
    o = w8(b, o, 4);          // dims[0]
    o = w4(b, o, GG_F32);     // type
    o = w8(b, o, 0);          // offset in the data section
    size_t pad = (32 - o % 32) % 32;
    memset(b + o, 0, pad); o += pad;
    for (int i = 0; i < 16; i++) b[o++] = (uint8_t)i;
    return o;
}

static int write_file(int fd, const uint8_t *b, size_t n) {
    if (ftruncate(fd, (off_t)n)) return -1;
    size_t off = 0;
    while (off < n) {
        ssize_t w = pwrite(fd, b + off, n - off, (off_t)off);
        if (w <= 0) return -1;
        off += (size_t)w;
    }
    return 0;
}

// What gguf_open promises: every tensor starts and ends inside the mapping.
// Recompute the span independently of the parser's own helper.
static int validate(const GgufFile *g) {
    if (g->data_start > g->size) return -1;
    uint64_t data_size = g->size - g->data_start;
    for (uint64_t i = 0; i < g->n_tensors; i++) {
        const GgufTensor *t = &g->tensors[i];
        if (t->off > data_size) return -1;
        size_t bv = qf_ggml_block_vals((int)t->type);
        size_t bb = qf_ggml_block_bytes((int)t->type);
        if (bv && bb) {
            uint64_t elems = 1;
            int ok = 1;
            for (uint32_t d = 0; d < t->nd; d++) {
                if (!t->dims[d] || elems > UINT64_MAX / t->dims[d]) { ok = 0; break; }
                elems *= t->dims[d];
            }
            if (ok && elems % bv == 0) {
                uint64_t bytes = (elems / bv) * bb;
                if (bytes > data_size - t->off) return -1;
            }
        }
        const uint8_t *p = gguf_tensor_data(g, t);
        if (p < g->data || p > g->data + g->size) return -1;
    }
    return 0;
}

int main(void) {
    char path[] = "/tmp/kllm_fuzz_XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) { perror("mkstemp"); return 1; }

    uint8_t base[512], buf[512];
    size_t base_n = make_fixture(base);

    // Sanity: the fixture itself must be accepted.
    if (write_file(fd, base, base_n)) { perror("write"); return 1; }
    GgufFile g;
    if (gguf_open(&g, path) || validate(&g)) {
        fprintf(stderr, "fuzz: fixture rejected\n");
        return 1;
    }
    gguf_close(&g);

    uint64_t iters = 5000;
    const char *e = getenv("KLLM_FUZZ_ITERS");
    if (e) iters = strtoull(e, NULL, 10);
    e = getenv("KLLM_FUZZ_SEED");
    if (e) rng_state = strtoull(e, NULL, 10);
    if (!rng_state) rng_state = 1;

    int verbose = getenv("KLLM_FUZZ_VERBOSE") != NULL;
    int saved_err = -1, devnull = -1;
    if (!verbose && !HAVE_ASAN) {
        saved_err = dup(STDERR_FILENO);
        devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) dup2(devnull, STDERR_FILENO);
    }

    uint64_t cases = 0, accepted = 0;
    int bad = 0;
    const uint8_t *fail_buf = base;
    size_t fail_n = base_n;

    // Every truncation of a valid file.
    for (size_t n = 0; n < base_n && !bad; n++) {
        cases++;
        fail_buf = base; fail_n = n;
        if (write_file(fd, base, n)) { bad = 1; break; }
        if (gguf_open(&g, path) == 0) {
            accepted++;
            if (validate(&g)) bad = 1;
            gguf_close(&g);
        } else if (!gguf_error(&g)[0]) {
            // Every rejection must say why; an empty message is a bug.
            bad = 1;
        }
    }

    // Mutations and random garbage.
    for (uint64_t it = 0; it < iters && !bad; it++) {
        cases++;
        size_t n;
        if ((rnd() & 3) == 0) {
            n = (size_t)(rnd() % 512);
            for (size_t i = 0; i < n; i++) buf[i] = (uint8_t)rnd();
        } else {
            n = base_n;
            memcpy(buf, base, n);
            int muts = 1 + (int)(rnd() % 4);
            for (int m = 0; m < muts; m++) {
                size_t pos = (size_t)(rnd() % n);
                buf[pos] = (uint8_t)rnd();
            }
        }
        fail_buf = buf; fail_n = n;
        if (write_file(fd, buf, n)) { bad = 1; break; }
        if (gguf_open(&g, path) == 0) {
            accepted++;
            if (validate(&g)) bad = 1;
            gguf_close(&g);
        } else if (!gguf_error(&g)[0]) {
            bad = 1;
        }
    }

    if (saved_err >= 0) { dup2(saved_err, STDERR_FILENO); close(saved_err); }
    if (devnull >= 0) close(devnull);

    if (bad) {
        char keep[] = "/tmp/kllm_fuzz_fail.gguf";
        int kfd = open(keep, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (kfd >= 0) { write_file(kfd, fail_buf, fail_n); close(kfd); }
        fprintf(stderr, "fuzz: FAIL after %llu cases (saved /tmp/kllm_fuzz_fail.gguf)\n",
                (unsigned long long)cases);
        close(fd); unlink(path);
        return 1;
    }

    printf("fuzz: %llu cases, %llu accepted, 0 crashes\n",
           (unsigned long long)cases, (unsigned long long)accepted);
    close(fd); unlink(path);
    return 0;
}
