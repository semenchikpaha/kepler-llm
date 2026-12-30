// kl_crypto.c — optional at-rest encryption (see include/kl_crypto.h).
//
// Standard primitives implemented locally so Windows/Linux builds have no
// external crypto dependency: SHA-256 (FIPS 180-4), HMAC/PBKDF2 (RFC 2104 /
// RFC 8018), ChaCha20 and Poly1305 (RFC 8439). The KDF and AEAD are checked
// against published test vectors by kl_crypto_selftest().
#include "kl_crypto.h"

#include "kl_compat.h"
#include "kl_platform.h"
#include "kl_util.h"

#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <conio.h>
#include <io.h>
#else
#include <termios.h>
#include <unistd.h>
#endif

#define AT_MAGIC "KEPLER-ATREST-V1"
#define AT_PREFIX "KEPLER-ATREST-"
#define AT_LINE_MAGIC "KEPLER-ATREST-LINE-V1"
#define AT_LINE_PREFIX AT_LINE_MAGIC " "
#define AT_KDF "pbkdf2-sha256"
#define AT_ITER 210000
#define AT_ITER_MIN 1000
#define AT_ITER_MAX 5000000
#define AT_SALT_LEN 16
#define AT_NONCE_LEN 12
#define AT_TAG_LEN 16
#define AT_KEY_LEN 32
#define AT_PASS_MIN 8
#define AT_PASS_MAX 255

static void wipe(void *p, size_t n) {
    volatile unsigned char *v = (volatile unsigned char *)p;
    while (n--) *v++ = 0;
}

static uint32_t load32le(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void store32le(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

static void store64le(unsigned char *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (unsigned char)(v >> (i * 8));
}

static uint32_t load32be(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void store32be(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
}

static int have_hex(const unsigned char *a, const char *hex) {
    size_t n = strlen(hex);
    if (n & 1) return 0;
    n /= 2;
    for (size_t i = 0; i < n; i++) {
        unsigned v = (unsigned)(a[i] >> 4);
        unsigned w = (unsigned)(a[i] & 15);
        unsigned hi = hex[i * 2] >= 'a' ? (unsigned)(hex[i * 2] - 'a' + 10)
                                        : (unsigned)(hex[i * 2] - '0');
        unsigned lo = hex[i * 2 + 1] >= 'a'
                          ? (unsigned)(hex[i * 2 + 1] - 'a' + 10)
                          : (unsigned)(hex[i * 2 + 1] - '0');
        if (v != hi || w != lo) return 0;
    }
    return 1;
}

// ---- SHA-256 ---------------------------------------------------------------

typedef struct {
    uint32_t s[8];
    uint64_t total;
    unsigned char buf[64];
    size_t n;
} Sha256;

static uint32_t rotr32(uint32_t x, int n) {
    return (x >> n) | (x << (32 - n));
}

static void sha256_block(Sha256 *c, const unsigned char p[64]) {
    static const uint32_t K[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
        0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
        0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
        0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };
    uint32_t w[64];
    for (int i = 0; i < 16; i++) w[i] = load32be(p + i * 4);
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^
                      (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^
                      (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->s[0], b = c->s[1], cc = c->s[2], d = c->s[3];
    uint32_t e = c->s[4], f = c->s[5], g = c->s[6], h = c->s[7];
    for (int k = 0; k < 64; k++) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + K[k] + w[k];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->s[0] += a; c->s[1] += b; c->s[2] += cc; c->s[3] += d;
    c->s[4] += e; c->s[5] += f; c->s[6] += g; c->s[7] += h;
}

static void sha256_init(Sha256 *c) {
    c->s[0] = 0x6a09e667u; c->s[1] = 0xbb67ae85u;
    c->s[2] = 0x3c6ef372u; c->s[3] = 0xa54ff53au;
    c->s[4] = 0x510e527fu; c->s[5] = 0x9b05688cu;
    c->s[6] = 0x1f83d9abu; c->s[7] = 0x5be0cd19u;
    c->total = 0;
    c->n = 0;
}

static void sha256_update(Sha256 *c, const void *data, size_t len) {
    const unsigned char *p = data;
    c->total += len;
    while (len) {
        size_t take = 64 - c->n;
        if (take > len) take = len;
        memcpy(c->buf + c->n, p, take);
        c->n += take;
        p += take;
        len -= take;
        if (c->n == 64) {
            sha256_block(c, c->buf);
            c->n = 0;
        }
    }
}

static void sha256_final(Sha256 *c, unsigned char out[32]) {
    uint64_t bits = c->total * 8;
    unsigned char one = 0x80, zero = 0;
    sha256_update(c, &one, 1);
    while (c->n != 56) sha256_update(c, &zero, 1);
    unsigned char len[8];
    for (int i = 0; i < 8; i++) len[i] = (unsigned char)(bits >> (56 - i * 8));
    memcpy(c->buf + 56, len, 8);
    sha256_block(c, c->buf);
    for (int i = 0; i < 8; i++) store32be(out + i * 4, c->s[i]);
}

// ---- HMAC-SHA256 / PBKDF2 --------------------------------------------------

typedef struct {
    Sha256 inner;
    Sha256 outer;
} HmacKey;

static void hmac_prepare(HmacKey *k, const unsigned char *key, size_t klen) {
    unsigned char pad[64];
    unsigned char khash[32];
    if (klen > 64) {
        Sha256 h;
        sha256_init(&h);
        sha256_update(&h, key, klen);
        sha256_final(&h, khash);
        key = khash;
        klen = sizeof khash;
    }
    memset(pad, 0, sizeof pad);
    if (klen) memcpy(pad, key, klen);
    for (int i = 0; i < 64; i++) pad[i] ^= 0x36;
    sha256_init(&k->inner);
    sha256_update(&k->inner, pad, 64);
    for (int i = 0; i < 64; i++) pad[i] ^= 0x36 ^ 0x5c;
    sha256_init(&k->outer);
    sha256_update(&k->outer, pad, 64);
    wipe(pad, sizeof pad);
    wipe(khash, sizeof khash);
}

static void hmac_apply(const HmacKey *k, const unsigned char *a, size_t alen,
                       const unsigned char *b, size_t blen,
                       unsigned char out[32]) {
    Sha256 h = k->inner;
    if (alen) sha256_update(&h, a, alen);
    if (blen) sha256_update(&h, b, blen);
    unsigned char ih[32];
    sha256_final(&h, ih);
    h = k->outer;
    sha256_update(&h, ih, sizeof ih);
    sha256_final(&h, out);
    wipe(ih, sizeof ih);
}

static void pbkdf2_sha256(const char *pass, size_t plen,
                          const unsigned char *salt, size_t slen,
                          int iter, unsigned char out[32]) {
    HmacKey hk;
    hmac_prepare(&hk, (const unsigned char *)pass, plen);
    unsigned char u[32], t[32], idx[4];
    store32be(idx, 1);
    hmac_apply(&hk, salt, slen, idx, sizeof idx, u);
    memcpy(t, u, sizeof t);
    for (int i = 1; i < iter; i++) {
        hmac_apply(&hk, u, sizeof u, NULL, 0, u);
        for (size_t j = 0; j < sizeof t; j++) t[j] ^= u[j];
    }
    memcpy(out, t, 32);
    wipe(&hk, sizeof hk);
    wipe(u, sizeof u);
    wipe(t, sizeof t);
}

// ---- ChaCha20 / Poly1305 / AEAD (RFC 8439) --------------------------------

static uint32_t rotl32(uint32_t x, int n) {
    return (x << n) | (x >> (32 - n));
}

#define QR(a, b, c, d)                                                    \
    do {                                                                   \
        (a) += (b); (d) ^= (a); (d) = rotl32((d), 16);                    \
        (c) += (d); (b) ^= (c); (b) = rotl32((b), 12);                    \
        (a) += (b); (d) ^= (a); (d) = rotl32((d), 8);                     \
        (c) += (d); (b) ^= (c); (b) = rotl32((b), 7);                     \
    } while (0)

static void chacha_block(uint32_t out[16], const uint32_t in[16]) {
    uint32_t x[16];
    memcpy(x, in, sizeof x);
    for (int i = 0; i < 10; i++) {
        QR(x[0], x[4], x[8], x[12]);
        QR(x[1], x[5], x[9], x[13]);
        QR(x[2], x[6], x[10], x[14]);
        QR(x[3], x[7], x[11], x[15]);
        QR(x[0], x[5], x[10], x[15]);
        QR(x[1], x[6], x[11], x[12]);
        QR(x[2], x[7], x[8], x[13]);
        QR(x[3], x[4], x[9], x[14]);
    }
    for (int i = 0; i < 16; i++) out[i] = x[i] + in[i];
}

static void chacha_init(uint32_t st[16], const unsigned char key[32],
                        const unsigned char nonce[12], uint32_t counter) {
    st[0] = 0x61707865u;
    st[1] = 0x3320646eu;
    st[2] = 0x79622d32u;
    st[3] = 0x6b206574u;
    for (int i = 0; i < 8; i++) st[4 + i] = load32le(key + i * 4);
    st[12] = counter;
    st[13] = load32le(nonce);
    st[14] = load32le(nonce + 4);
    st[15] = load32le(nonce + 8);
}

static void chacha20_xor(const unsigned char key[32],
                         const unsigned char nonce[12], uint32_t counter,
                         const unsigned char *in, unsigned char *out,
                         size_t len) {
    uint32_t st[16];
    chacha_init(st, key, nonce, counter);
    unsigned char block[64];
    while (len) {
        uint32_t w[16];
        chacha_block(w, st);
        for (int i = 0; i < 16; i++) store32le(block + i * 4, w[i]);
        size_t take = len < 64 ? len : 64;
        for (size_t i = 0; i < take; i++)
            out[i] = (unsigned char)(in[i] ^ block[i]);
        in += take;
        out += take;
        len -= take;
        st[12]++;
    }
    wipe(st, sizeof st);
    wipe(block, sizeof block);
}

typedef struct {
    uint32_t r[5], h[5], pad[4];
    unsigned char buf[16];
    size_t n;
} Poly1305;

static void poly_init(Poly1305 *p, const unsigned char key[32]) {
    p->r[0] = load32le(key + 0) & 0x3ffffffu;
    p->r[1] = (load32le(key + 3) >> 2) & 0x3ffff03u;
    p->r[2] = (load32le(key + 6) >> 4) & 0x3ffc0ffu;
    p->r[3] = (load32le(key + 9) >> 6) & 0x3f03fffu;
    p->r[4] = (load32le(key + 12) >> 8) & 0x00fffffu;
    memset(p->h, 0, sizeof p->h);
    p->pad[0] = load32le(key + 16);
    p->pad[1] = load32le(key + 20);
    p->pad[2] = load32le(key + 24);
    p->pad[3] = load32le(key + 28);
    p->n = 0;
}

static void poly_block(Poly1305 *p, const unsigned char m[16], uint32_t hibit) {
    uint32_t r0 = p->r[0], r1 = p->r[1], r2 = p->r[2];
    uint32_t r3 = p->r[3], r4 = p->r[4];
    uint32_t s1 = r1 * 5, s2 = r2 * 5, s3 = r3 * 5, s4 = r4 * 5;
    uint32_t h0 = p->h[0] + (load32le(m + 0) & 0x3ffffffu);
    uint32_t h1 = p->h[1] + ((load32le(m + 3) >> 2) & 0x3ffffffu);
    uint32_t h2 = p->h[2] + ((load32le(m + 6) >> 4) & 0x3ffffffu);
    uint32_t h3 = p->h[3] + ((load32le(m + 9) >> 6) & 0x3ffffffu);
    uint32_t h4 = p->h[4] + ((load32le(m + 12) >> 8) | hibit);
    uint64_t d0 = (uint64_t)h0 * r0 + (uint64_t)h1 * s4 +
                  (uint64_t)h2 * s3 + (uint64_t)h3 * s2 +
                  (uint64_t)h4 * s1;
    uint64_t d1 = (uint64_t)h0 * r1 + (uint64_t)h1 * r0 +
                  (uint64_t)h2 * s4 + (uint64_t)h3 * s3 +
                  (uint64_t)h4 * s2;
    uint64_t d2 = (uint64_t)h0 * r2 + (uint64_t)h1 * r1 +
                  (uint64_t)h2 * r0 + (uint64_t)h3 * s4 +
                  (uint64_t)h4 * s3;
    uint64_t d3 = (uint64_t)h0 * r3 + (uint64_t)h1 * r2 +
                  (uint64_t)h2 * r1 + (uint64_t)h3 * r0 +
                  (uint64_t)h4 * s4;
    uint64_t d4 = (uint64_t)h0 * r4 + (uint64_t)h1 * r3 +
                  (uint64_t)h2 * r2 + (uint64_t)h3 * r1 +
                  (uint64_t)h4 * r0;
    uint64_t c = d0 >> 26;
    h0 = (uint32_t)d0 & 0x3ffffffu;
    d1 += c; c = d1 >> 26;
    h1 = (uint32_t)d1 & 0x3ffffffu;
    d2 += c; c = d2 >> 26;
    h2 = (uint32_t)d2 & 0x3ffffffu;
    d3 += c; c = d3 >> 26;
    h3 = (uint32_t)d3 & 0x3ffffffu;
    d4 += c; c = d4 >> 26;
    h4 = (uint32_t)d4 & 0x3ffffffu;
    h0 += (uint32_t)c * 5;
    c = h0 >> 26;
    h0 &= 0x3ffffffu;
    h1 += (uint32_t)c;
    p->h[0] = h0; p->h[1] = h1; p->h[2] = h2;
    p->h[3] = h3; p->h[4] = h4;
}

static void poly_update(Poly1305 *p, const unsigned char *m, size_t len) {
    if (p->n) {
        size_t take = 16 - p->n;
        if (take > len) take = len;
        memcpy(p->buf + p->n, m, take);
        p->n += take;
        m += take;
        len -= take;
        if (p->n == 16) {
            poly_block(p, p->buf, 1u << 24);
            p->n = 0;
        }
    }
    while (len >= 16) {
        poly_block(p, m, 1u << 24);
        m += 16;
        len -= 16;
    }
    if (len) {
        memcpy(p->buf, m, len);
        p->n = len;
    }
}

static void poly_final(Poly1305 *p, unsigned char mac[16]) {
    if (p->n) {
        memset(p->buf + p->n, 0, 16 - p->n);
        p->buf[p->n] = 1;
        poly_block(p, p->buf, 0);
        p->n = 0;
    }
    uint32_t h0 = p->h[0], h1 = p->h[1], h2 = p->h[2];
    uint32_t h3 = p->h[3], h4 = p->h[4];
    uint32_t c = h1 >> 26;
    h1 &= 0x3ffffffu;
    h2 += c; c = h2 >> 26;
    h2 &= 0x3ffffffu;
    h3 += c; c = h3 >> 26;
    h3 &= 0x3ffffffu;
    h4 += c; c = h4 >> 26;
    h4 &= 0x3ffffffu;
    h0 += c * 5;
    c = h0 >> 26;
    h0 &= 0x3ffffffu;
    h1 += c;

    uint32_t g0 = h0 + 5;
    c = g0 >> 26;
    g0 &= 0x3ffffffu;
    uint32_t g1 = h1 + c;
    c = g1 >> 26;
    g1 &= 0x3ffffffu;
    uint32_t g2 = h2 + c;
    c = g2 >> 26;
    g2 &= 0x3ffffffu;
    uint32_t g3 = h3 + c;
    c = g3 >> 26;
    g3 &= 0x3ffffffu;
    uint32_t g4 = h4 + c - (1u << 26);

    uint32_t mask = (g4 >> 31) - 1;
    g0 &= mask; g1 &= mask; g2 &= mask; g3 &= mask; g4 &= mask;
    mask = ~mask;
    h0 = (h0 & mask) | g0;
    h1 = (h1 & mask) | g1;
    h2 = (h2 & mask) | g2;
    h3 = (h3 & mask) | g3;
    h4 = (h4 & mask) | g4;

    uint32_t f0 = (h0 | (h1 << 26));
    uint32_t f1 = ((h1 >> 6) | (h2 << 20));
    uint32_t f2 = ((h2 >> 12) | (h3 << 14));
    uint32_t f3 = ((h3 >> 18) | (h4 << 8));

    uint64_t f = (uint64_t)f0 + p->pad[0];
    f0 = (uint32_t)f;
    f = (uint64_t)f1 + p->pad[1] + (f >> 32);
    f1 = (uint32_t)f;
    f = (uint64_t)f2 + p->pad[2] + (f >> 32);
    f2 = (uint32_t)f;
    f = (uint64_t)f3 + p->pad[3] + (f >> 32);
    f3 = (uint32_t)f;
    store32le(mac + 0, f0);
    store32le(mac + 4, f1);
    store32le(mac + 8, f2);
    store32le(mac + 12, f3);
}

static void aead_tag(const unsigned char key[32],
                     const unsigned char nonce[12],
                     const unsigned char *aad, size_t aad_len,
                     const unsigned char *ct, size_t ct_len,
                     unsigned char tag[16]) {
    unsigned char polykey[32];
    uint32_t st[16], w[16];
    chacha_init(st, key, nonce, 0);
    chacha_block(w, st);
    for (int i = 0; i < 8; i++) store32le(polykey + i * 4, w[i]);
    Poly1305 p;
    poly_init(&p, polykey);
    static const unsigned char zeros[16] = {0};
    if (aad_len) poly_update(&p, aad, aad_len);
    if (aad_len & 15) poly_update(&p, zeros, 16 - (aad_len & 15));
    if (ct_len) poly_update(&p, ct, ct_len);
    if (ct_len & 15) poly_update(&p, zeros, 16 - (ct_len & 15));
    unsigned char lens[16];
    store64le(lens, (uint64_t)aad_len);
    store64le(lens + 8, (uint64_t)ct_len);
    poly_update(&p, lens, 16);
    poly_final(&p, tag);
    wipe(polykey, sizeof polykey);
    wipe(st, sizeof st);
    wipe(w, sizeof w);
    wipe(&p, sizeof p);
}

static void aead_seal(const unsigned char key[32],
                      const unsigned char nonce[12],
                      const unsigned char *aad, size_t aad_len,
                      const unsigned char *plain, size_t len,
                      unsigned char *out) {
    chacha20_xor(key, nonce, 1, plain, out, len);
    aead_tag(key, nonce, aad, aad_len, out, len, out + len);
}

static int ct_equal(const unsigned char *a, const unsigned char *b,
                    size_t n) {
    unsigned char d = 0;
    for (size_t i = 0; i < n; i++) d |= (unsigned char)(a[i] ^ b[i]);
    return d == 0;
}

static int aead_open(const unsigned char key[32],
                     const unsigned char nonce[12],
                     const unsigned char *aad, size_t aad_len,
                     const unsigned char *ct, size_t len,
                     unsigned char *out) {
    if (len < AT_TAG_LEN) return -1;
    size_t plen = len - AT_TAG_LEN;
    unsigned char tag[16];
    aead_tag(key, nonce, aad, aad_len, ct, plen, tag);
    int ok = ct_equal(tag, ct + plen, 16);
    wipe(tag, sizeof tag);
    if (!ok) return -1;
    chacha20_xor(key, nonce, 1, ct, out, plen);
    return 0;
}

// ---- base64 ----------------------------------------------------------------

static const char B64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static char *b64_encode(const unsigned char *in, size_t n) {
    size_t olen = (n + 2) / 3 * 4;
    char *out = malloc(olen + 1);
    if (!out) return NULL;
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = (unsigned)in[i] << 16;
        if (i + 1 < n) v |= (unsigned)in[i + 1] << 8;
        if (i + 2 < n) v |= in[i + 2];
        out[o++] = B64[(v >> 18) & 63];
        out[o++] = B64[(v >> 12) & 63];
        out[o++] = i + 1 < n ? B64[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < n ? B64[v & 63] : '=';
    }
    out[o] = 0;
    return out;
}

static int b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static int b64_decode(const char *s, size_t n, unsigned char **out,
                      size_t *out_len) {
    *out = NULL;
    *out_len = 0;
    if (!s || n % 4 != 0) return -1;
    size_t pad = 0;
    if (n) {
        if (s[n - 1] == '=') pad++;
        if (s[n - 2] == '=') pad++;
    }
    size_t olen = n / 4 * 3 - pad;
    unsigned char *buf = malloc(olen ? olen : 1);
    if (!buf) return -1;
    size_t o = 0;
    for (size_t i = 0; i < n; i += 4) {
        int v[4];
        for (int j = 0; j < 4; j++) {
            char c = s[i + j];
            if (c == '=') {
                if (i + 4 != n || j < 2) { free(buf); return -1; }
                v[j] = 0;
            } else {
                v[j] = b64_val((unsigned char)c);
                if (v[j] < 0) { free(buf); return -1; }
            }
        }
        unsigned x = ((unsigned)v[0] << 18) | ((unsigned)v[1] << 12) |
                     ((unsigned)v[2] << 6) | (unsigned)v[3];
        if (o < olen) buf[o++] = (unsigned char)(x >> 16);
        if (o < olen) buf[o++] = (unsigned char)(x >> 8);
        if (o < olen) buf[o++] = (unsigned char)x;
    }
    if (o != olen) { free(buf); return -1; }
    *out = buf;
    *out_len = olen;
    return 0;
}

// ---- passphrase handling ---------------------------------------------------

static KL_THREAD_LOCAL char g_session_pass[AT_PASS_MAX + 1];
static KL_THREAD_LOCAL int g_session_set;

#define KEY_CACHE_N 8
typedef struct {
    int valid;
    int iter;
    unsigned char pass_hash[32];
    unsigned char salt[AT_SALT_LEN];
    unsigned char key[AT_KEY_LEN];
    unsigned long long age;
} KeyCacheEntry;
static KL_THREAD_LOCAL KeyCacheEntry g_keys[KEY_CACHE_N];
static KL_THREAD_LOCAL unsigned long long g_key_clock;

static void set_err(char *err, size_t cap, const char *msg) {
    if (err && cap) snprintf(err, cap, "%s", msg ? msg : "crypto error");
}

static void pass_hash(const char *pass, unsigned char out[32]) {
    Sha256 h;
    sha256_init(&h);
    sha256_update(&h, pass, strlen(pass));
    sha256_final(&h, out);
}

static int cache_lookup(const unsigned char ph[32],
                        const unsigned char salt[AT_SALT_LEN], int iter,
                        unsigned char key[AT_KEY_LEN]) {
    for (int i = 0; i < KEY_CACHE_N; i++) {
        KeyCacheEntry *e = &g_keys[i];
        if (e->valid && e->iter == iter &&
            memcmp(e->pass_hash, ph, 32) == 0 &&
            memcmp(e->salt, salt, AT_SALT_LEN) == 0) {
            memcpy(key, e->key, AT_KEY_LEN);
            e->age = ++g_key_clock;
            return 1;
        }
    }
    return 0;
}

static void cache_store(const unsigned char ph[32],
                        const unsigned char salt[AT_SALT_LEN], int iter,
                        const unsigned char key[AT_KEY_LEN]) {
    int slot = 0;
    unsigned long long oldest = ~0ULL;
    for (int i = 0; i < KEY_CACHE_N; i++) {
        KeyCacheEntry *e = &g_keys[i];
        if (!e->valid) { slot = i; oldest = 0; break; }
        if (e->age < oldest) { oldest = e->age; slot = i; }
    }
    KeyCacheEntry *e = &g_keys[slot];
    wipe(e, sizeof *e);
    e->valid = 1;
    e->iter = iter;
    memcpy(e->pass_hash, ph, 32);
    memcpy(e->salt, salt, AT_SALT_LEN);
    memcpy(e->key, key, AT_KEY_LEN);
    e->age = ++g_key_clock;
}

static int derive_key(const char *pass, const unsigned char salt[AT_SALT_LEN],
                      int iter, unsigned char key[AT_KEY_LEN]) {
    if (iter < AT_ITER_MIN || iter > AT_ITER_MAX) return -1;
    unsigned char ph[32];
    pass_hash(pass, ph);
    if (cache_lookup(ph, salt, iter, key)) {
        wipe(ph, sizeof ph);
        return 0;
    }
    pbkdf2_sha256(pass, strlen(pass), salt, AT_SALT_LEN, iter, key);
    cache_store(ph, salt, iter, key);
    wipe(ph, sizeof ph);
    return 0;
}

static int read_pass_file(const char *path, char out[AT_PASS_MAX + 1],
                          char *err, size_t cap) {
#if !defined(_WIN32)
    int mode = 0;
    if (kl_file_mode(path, &mode) == 0 && (mode & 0077)) {
        if (err && cap)
            snprintf(err, cap,
                     "passphrase file %s is accessible by other users "
                     "(chmod 600)", path);
        return -1;
    }
#endif
    char *text = NULL;
    size_t len = 0;
    char rerr[200] = "";
    if (kl_file_read_all(path, 4096, 1, &text, &len, rerr, sizeof rerr) != 0) {
        if (err && cap)
            snprintf(err, cap, "cannot read passphrase file %s: %s", path,
                     rerr[0] ? rerr : "read failed");
        return -1;
    }
    while (len && (text[len - 1] == '\n' || text[len - 1] == '\r')) text[--len] = 0;
    const char *nl = strpbrk(text, "\r\n");
    if (nl) len = (size_t)(nl - text);
    if (!len || len > AT_PASS_MAX) {
        wipe(text, len);
        free(text);
        set_err(err, cap, "passphrase file must hold one non-empty line");
        return -1;
    }
    memcpy(out, text, len);
    out[len] = 0;
    wipe(text, len);
    free(text);
    return 0;
}

static int prompt_tty(const char *prompt, char *out, size_t cap);

static KlAtrestVoicePromptFn g_voice_fn;
static void *g_voice_ctx;

void kl_atrest_set_voice_prompt(KlAtrestVoicePromptFn fn, void *ctx) {
    g_voice_fn = fn;
    g_voice_ctx = ctx;
}

// Ask for one passphrase on the active interactive channel. A registered
// voice callback is preferred; return code -2 from it means the audio
// channel is unavailable and a terminal prompt may still be tried. Any other
// callback failure aborts instead of falling back.
static int prompt_secret(KlAtrestVoiceKind kind, const char *tty_prompt,
                         char out[AT_PASS_MAX + 1], const char *fail_msg,
                         char *err, size_t cap) {
    out[0] = 0;
    if (g_voice_fn) {
        char buf[AT_PASS_MAX + 1];
        buf[0] = 0;
        int vrc = g_voice_fn(kind, tty_prompt, buf, sizeof buf, g_voice_ctx);
        if (vrc == 0) {
            size_t n = strlen(buf);
            if (!n || n > AT_PASS_MAX) {
                wipe(buf, sizeof buf);
                set_err(err, cap, "empty passphrase");
                return -1;
            }
            memcpy(out, buf, n + 1);
            wipe(buf, sizeof buf);
            return 0;
        }
        int unavailable = (vrc == -2);
        wipe(buf, sizeof buf);
        if (!unavailable) {
            set_err(err, cap, "voice passphrase prompt failed or cancelled");
            return -1;
        }
    }
    if (prompt_tty(tty_prompt, out, AT_PASS_MAX + 1) != 0 || !out[0]) {
        out[0] = 0;
        set_err(err, cap, fail_msg);
        return -1;
    }
    return 0;
}

// Returns 0 on success. Sources: env, passphrase file, session, then (when
// allow_prompt) an interactive prompt (voice when registered, else no-echo
// terminal) cached in the session.
static int resolve_pass(int allow_prompt, int for_new,
                        char out[AT_PASS_MAX + 1], char *err, size_t cap) {
    const char *env = getenv("KEPLER_ATREST_PASSPHRASE");
    if (env && *env) {
        size_t n = strlen(env);
        if (n > AT_PASS_MAX) {
            set_err(err, cap, "KEPLER_ATREST_PASSPHRASE is too long");
            return -1;
        }
        memcpy(out, env, n + 1);
        if (for_new && n < AT_PASS_MIN) {
            wipe(out, n + 1);
            set_err(err, cap, "passphrase must be at least 8 characters");
            return -1;
        }
        return 0;
    }
    const char *pfile = getenv("KEPLER_ATREST_PASSPHRASE_FILE");
    if (pfile && *pfile) {
        if (read_pass_file(pfile, out, err, cap) != 0) return -1;
        if (for_new && strlen(out) < AT_PASS_MIN) {
            wipe(out, strlen(out));
            set_err(err, cap, "passphrase must be at least 8 characters");
            return -1;
        }
        return 0;
    }
    if (g_session_set) {
        size_t n = strlen(g_session_pass);
        if (n > AT_PASS_MAX) n = AT_PASS_MAX;
        memcpy(out, g_session_pass, n + 1);
        return 0;
    }
    if (!allow_prompt) {
        set_err(err, cap,
                "encrypted store needs a passphrase: set "
                "KEPLER_ATREST_PASSPHRASE_FILE (mode 0600) or run on a "
                "terminal");
        return -1;
    }
    char buf[AT_PASS_MAX + 1];
    if (prompt_secret(KL_ATREST_VOICE_UNLOCK,
                      "Kepler encryption passphrase: ", buf,
                      "encrypted store needs a passphrase: set "
                      "KEPLER_ATREST_PASSPHRASE_FILE (mode 0600) or run on a "
                      "terminal",
                      err, cap) != 0)
        return -1;
    snprintf(g_session_pass, sizeof g_session_pass, "%s", buf);
    g_session_set = 1;
    memcpy(out, buf, strlen(buf) + 1);
    wipe(buf, sizeof buf);
    return 0;
}

static int prompt_tty(const char *prompt, char *out, size_t cap) {
    out[0] = 0;
#if defined(_WIN32)
    if (!_isatty(_fileno(stdin))) return -1;
    fputs(prompt, stderr);
    fflush(stderr);
    size_t n = 0;
    for (;;) {
        int c = _getch();
        if (c == '\r' || c == '\n') break;
        if (c == 3) {
            fputc('\n', stderr);
            return -1;
        }
        if (c == '\b' || c == 127) {
            if (n) n--;
            continue;
        }
        if (c >= 32 && c < 127 && n + 1 < cap) out[n++] = (char)c;
    }
    out[n] = 0;
    fputc('\n', stderr);
    return n ? 0 : -1;
#else
    if (!isatty(STDIN_FILENO)) return -1;
    FILE *tty = fopen("/dev/tty", "r+");
    FILE *in = tty;
    FILE *outf = tty;
    if (!in) {
        in = stdin;
        outf = stderr;
    }
    struct termios old, no;
    int have = tcgetattr(fileno(in), &old) == 0;
    if (have) {
        no = old;
        no.c_lflag &= (tcflag_t)~ECHO;
        if (tcsetattr(fileno(in), TCSANOW, &no) != 0) have = 0;
    }
    fputs(prompt, outf);
    fflush(outf);
    char buf[AT_PASS_MAX + 2];
    int ok = fgets(buf, sizeof buf, in) != NULL;
    if (have) tcsetattr(fileno(in), TCSANOW, &old);
    fputs("\n", stderr);
    if (tty) fclose(tty);
    if (!ok) return -1;
    size_t len = strlen(buf);
    while (len && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
        buf[--len] = 0;
    if (!len || len >= cap) {
        wipe(buf, len);
        return -1;
    }
    memcpy(out, buf, len + 1);
    wipe(buf, len);
    return 0;
#endif
}

void kl_atrest_clear_session(void) {
    wipe(g_session_pass, sizeof g_session_pass);
    g_session_set = 0;
    wipe(g_keys, sizeof g_keys);
    g_key_clock = 0;
}

int kl_atrest_explicit_configured(void) {
    const char *env = getenv("KEPLER_ATREST_PASSPHRASE");
    if (env && *env) return 1;
    const char *pfile = getenv("KEPLER_ATREST_PASSPHRASE_FILE");
    return pfile && *pfile;
}

int kl_atrest_unlock(char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (g_session_set) return 0;
    char pass[AT_PASS_MAX + 1];
    if (resolve_pass(1, 0, pass, err, cap) != 0) return -1;
    snprintf(g_session_pass, sizeof g_session_pass, "%s", pass);
    g_session_set = 1;
    wipe(pass, sizeof pass);
    return 0;
}

int kl_atrest_prompt_new(char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (kl_atrest_explicit_configured()) {
        char pass[AT_PASS_MAX + 1];
        if (resolve_pass(0, 1, pass, err, cap) != 0) return -1;
        snprintf(g_session_pass, sizeof g_session_pass, "%s", pass);
        g_session_set = 1;
        wipe(pass, sizeof pass);
        return 0;
    }
    if (g_session_set) return 0;
    char a[AT_PASS_MAX + 1], b[AT_PASS_MAX + 1];
    if (prompt_secret(KL_ATREST_VOICE_NEW,
                      "New Kepler encryption passphrase: ", a,
                      "cannot read a passphrase (terminal required)",
                      err, cap) != 0)
        return -1;
    if (strlen(a) < AT_PASS_MIN) {
        wipe(a, sizeof a);
        set_err(err, cap, "passphrase must be at least 8 characters");
        return -1;
    }
    if (prompt_secret(KL_ATREST_VOICE_REPEAT, "Repeat passphrase: ", b,
                      "cannot read a passphrase (terminal required)",
                      err, cap) != 0 ||
        strcmp(a, b) != 0) {
        wipe(a, sizeof a);
        wipe(b, sizeof b);
        set_err(err, cap, "passphrases do not match");
        return -1;
    }
    snprintf(g_session_pass, sizeof g_session_pass, "%s", a);
    g_session_set = 1;
    wipe(a, sizeof a);
    wipe(b, sizeof b);
    return 0;
}

// ---- envelope parsing / encoding ------------------------------------------

static int starts_with(const void *data, size_t len, const char *prefix) {
    size_t n = strlen(prefix);
    return len >= n && memcmp(data, prefix, n) == 0;
}

int kl_atrest_is_envelope(const void *data, size_t len) {
    if (!data) return 0;
    size_t m = strlen(AT_MAGIC);
    if (len < m || memcmp(data, AT_MAGIC, m) != 0) return 0;
    if (len == m) return 1;
    const char *p = data;
    return p[m] == '\n' || p[m] == '\r';
}

int kl_atrest_line_is_envelope(const char *line, size_t len) {
    return line && starts_with(line, len, AT_LINE_PREFIX);
}

int kl_atrest_file_is_encrypted(const char *path) {
    if (!path || !*path) return 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    char buf[64];
    size_t n = fread(buf, 1, sizeof buf, f);
    int bad = ferror(f);
    fclose(f);
    if (bad) return -1;
    return kl_atrest_is_envelope(buf, n) ||
           kl_atrest_line_is_envelope(buf, n);
}

typedef struct {
    int have_kdf, have_iter, have_salt, have_nonce, have_ct;
    int iter;
    unsigned char salt[AT_SALT_LEN];
    unsigned char nonce[AT_NONCE_LEN];
    const char *ct_b64;
    size_t ct_b64_len;
    size_t aad_len;
} EnvHeader;

static int parse_u64_digits(const char *s, size_t n, int *out) {
    if (!n || n > 9) return -1;
    long v = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return -1;
        v = v * 10 + (s[i] - '0');
    }
    if (v < AT_ITER_MIN || v > AT_ITER_MAX) return -1;
    *out = (int)v;
    return 0;
}

// Parse the envelope header. `aad_out` receives the byte length of all header
// lines up to (not including) the ct= line. The ct value is not NUL-copied.
static int parse_envelope(const char *data, size_t len, EnvHeader *h,
                          char *err, size_t cap) {
    memset(h, 0, sizeof *h);
    if (!starts_with(data, len, AT_PREFIX)) {
        set_err(err, cap, "not an encrypted store");
        return -1;
    }
    size_t pos = 0;
    int first = 1;
    while (pos < len) {
        size_t start = pos;
        while (pos < len && data[pos] != '\n') pos++;
        size_t end = pos;
        if (pos < len) pos++;
        if (first) {
            if (end - start != strlen(AT_MAGIC) ||
                memcmp(data + start, AT_MAGIC, strlen(AT_MAGIC)) != 0) {
                set_err(err, cap, "unsupported encrypted store format");
                return -1;
            }
            first = 0;
            continue;
        }
        if (end - start == 0) {
            // Tolerate trailing blank lines only after ct=.
            if (h->have_ct) {
                while (pos < len &&
                       (data[pos] == '\n' || data[pos] == '\r' ||
                        data[pos] == ' ' || data[pos] == '\t'))
                    pos++;
                break;
            }
            continue;
        }
        size_t vlen = end - start;
        if (vlen >= 3 && memcmp(data + start, "ct=", 3) == 0) {
            if (h->have_ct) {
                set_err(err, cap, "duplicate ct field in encrypted store");
                return -1;
            }
            h->aad_len = start;
            h->ct_b64 = data + start + 3;
            h->ct_b64_len = vlen - 3;
            h->have_ct = 1;
            // Everything after ct= must be whitespace; extra lines are junk.
            size_t q = end;
            if (q < pos && q < len && data[q] == '\n') q++;
            while (q < len &&
                   (data[q] == '\n' || data[q] == '\r' ||
                    data[q] == ' ' || data[q] == '\t'))
                q++;
            if (q != len) {
                set_err(err, cap, "trailing data after encrypted store");
                return -1;
            }
            break;
        }
        if (h->have_ct) {
            set_err(err, cap, "data after ct field in encrypted store");
            return -1;
        }
        if (vlen >= 4 && memcmp(data + start, "kdf=", 4) == 0) {
            if (h->have_kdf || vlen - 4 != strlen(AT_KDF) ||
                memcmp(data + start + 4, AT_KDF, strlen(AT_KDF)) != 0) {
                set_err(err, cap, "unsupported KDF in encrypted store");
                return -1;
            }
            h->have_kdf = 1;
        } else if (vlen >= 5 && memcmp(data + start, "iter=", 5) == 0) {
            if (h->have_iter ||
                parse_u64_digits(data + start + 5, vlen - 5, &h->iter) != 0) {
                set_err(err, cap, "invalid KDF iterations in encrypted store");
                return -1;
            }
            h->have_iter = 1;
        } else if (vlen >= 5 && memcmp(data + start, "salt=", 5) == 0) {
            unsigned char *tmp = NULL;
            size_t tlen = 0;
            if (h->have_salt ||
                b64_decode(data + start + 5, vlen - 5, &tmp, &tlen) != 0 ||
                tlen != AT_SALT_LEN) {
                free(tmp);
                set_err(err, cap, "invalid salt in encrypted store");
                return -1;
            }
            memcpy(h->salt, tmp, AT_SALT_LEN);
            free(tmp);
            h->have_salt = 1;
        } else if (vlen >= 6 && memcmp(data + start, "nonce=", 6) == 0) {
            unsigned char *tmp = NULL;
            size_t tlen = 0;
            if (h->have_nonce ||
                b64_decode(data + start + 6, vlen - 6, &tmp, &tlen) != 0 ||
                tlen != AT_NONCE_LEN) {
                free(tmp);
                set_err(err, cap, "invalid nonce in encrypted store");
                return -1;
            }
            memcpy(h->nonce, tmp, AT_NONCE_LEN);
            free(tmp);
            h->have_nonce = 1;
        } else {
            set_err(err, cap, "unknown field in encrypted store header");
            return -1;
        }
    }
    if (first || !h->have_kdf || !h->have_iter || !h->have_salt ||
        !h->have_nonce || !h->have_ct) {
        set_err(err, cap, "incomplete encrypted store header");
        return -1;
    }
    return 0;
}

// Read only enough of an existing envelope to reuse its salt and iteration
// count on the next save (avoids re-deriving a fresh key on every update).
static void peek_existing_salt(const char *path,
                               unsigned char salt[AT_SALT_LEN], int *iter,
                               int *found) {
    *found = 0;
    if (!path || !*path) return;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    char buf[512];
    size_t n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    if (!kl_atrest_is_envelope(buf, n)) return;
    // Append sentinel line ending for the parser if the snippet was truncated.
    // Fixed fields total < 200 bytes, so a complete header fits in buf.
    EnvHeader h;
    char e[64];
    if (parse_envelope(buf, n, &h, e, sizeof e) != 0) {
        // The snippet may stop before ct=; parse just the header lines.
        memset(&h, 0, sizeof h);
        size_t pos = 0;
        int first = 1, have_kdf = 0, have_iter = 0, have_salt = 0;
        while (pos < n) {
            size_t start = pos;
            while (pos < n && buf[pos] != '\n') pos++;
            size_t end = pos;
            if (pos < n) pos++; else break;
            if (first) {
                if (end - start != strlen(AT_MAGIC) ||
                    memcmp(buf + start, AT_MAGIC, strlen(AT_MAGIC)) != 0)
                    return;
                first = 0;
                continue;
            }
            size_t vlen = end - start;
            if (vlen >= 5 && memcmp(buf + start, "iter=", 5) == 0 &&
                parse_u64_digits(buf + start + 5, vlen - 5, &h.iter) == 0)
                have_iter = 1;
            else if (vlen >= 5 && memcmp(buf + start, "salt=", 5) == 0) {
                unsigned char *tmp = NULL;
                size_t tlen = 0;
                if (b64_decode(buf + start + 5, vlen - 5, &tmp, &tlen) == 0 &&
                    tlen == AT_SALT_LEN) {
                    memcpy(h.salt, tmp, AT_SALT_LEN);
                    have_salt = 1;
                }
                free(tmp);
            } else if (vlen >= 5 && memcmp(buf + start, "kdf=", 5) == 0 &&
                       vlen - 5 == strlen(AT_KDF) &&
                       memcmp(buf + start + 5, AT_KDF, strlen(AT_KDF)) == 0) {
                have_kdf = 1;
            }
            if (have_kdf && have_iter && have_salt) break;
        }
        if (!(first == 0 && have_kdf && have_iter && have_salt)) return;
    }
    memcpy(salt, h.salt, AT_SALT_LEN);
    *iter = h.iter;
    *found = 1;
}

int kl_atrest_encrypt(const char *path, const void *plain, size_t len,
                      char **out, size_t *out_len, char *err, size_t cap) {
    if (out) *out = NULL;
    if (out_len) *out_len = 0;
    if (err && cap) err[0] = 0;
    if (!out || !out_len || (len && !plain)) {
        set_err(err, cap, "invalid encryption argument");
        return -1;
    }
    char pass[AT_PASS_MAX + 1];
    if (resolve_pass(0, 1, pass, err, cap) != 0) return -1;
    unsigned char salt[AT_SALT_LEN], nonce[AT_NONCE_LEN];
    int iter = AT_ITER, found = 0;
    peek_existing_salt(path, salt, &iter, &found);
    if (!found) {
        if (kl_random_bytes(salt, sizeof salt) != 0 ||
            kl_random_bytes(nonce, sizeof nonce) != 0) {
            wipe(pass, sizeof pass);
            set_err(err, cap, "cannot obtain random bytes for encryption");
            return -1;
        }
    } else if (kl_random_bytes(nonce, sizeof nonce) != 0) {
        wipe(pass, sizeof pass);
        set_err(err, cap, "cannot obtain random bytes for encryption");
        return -1;
    }
    unsigned char key[AT_KEY_LEN];
    if (derive_key(pass, salt, iter, key) != 0) {
        wipe(pass, sizeof pass);
        set_err(err, cap, "invalid KDF parameters");
        return -1;
    }
    wipe(pass, sizeof pass);

    char *salt_b64 = b64_encode(salt, sizeof salt);
    char *nonce_b64 = b64_encode(nonce, sizeof nonce);
    if (!salt_b64 || !nonce_b64) {
        free(salt_b64); free(nonce_b64);
        wipe(key, sizeof key);
        set_err(err, cap, "out of memory");
        return -1;
    }
    KlBuf head = {0};
    int hbad = kl_buf_addf(&head,
                           "%s\nkdf=%s\niter=%d\nsalt=%s\nnonce=%s\n",
                           AT_MAGIC, AT_KDF, iter, salt_b64, nonce_b64) != 0;
    free(salt_b64);
    free(nonce_b64);
    if (hbad || head.n > (1u << 20)) {
        kl_buf_free(&head);
        wipe(key, sizeof key);
        set_err(err, cap, "out of memory");
        return -1;
    }
    if (len > SIZE_MAX - AT_TAG_LEN) {
        kl_buf_free(&head);
        wipe(key, sizeof key);
        set_err(err, cap, "plaintext too large");
        return -1;
    }
    unsigned char *ct = malloc(len + AT_TAG_LEN);
    if (!ct) {
        kl_buf_free(&head);
        wipe(key, sizeof key);
        set_err(err, cap, "out of memory");
        return -1;
    }
    aead_seal(key, nonce, (const unsigned char *)head.p, head.n,
              (const unsigned char *)plain, len, ct);
    wipe(key, sizeof key);
    char *ct_b64 = b64_encode(ct, len + AT_TAG_LEN);
    wipe(ct, len + AT_TAG_LEN);
    free(ct);
    if (!ct_b64) {
        kl_buf_free(&head);
        set_err(err, cap, "out of memory");
        return -1;
    }
    KlBuf env = {0};
    int bad = kl_buf_add(&env, head.p, head.n) ||
              kl_buf_s(&env, "ct=") ||
              kl_buf_s(&env, ct_b64) ||
              kl_buf_c(&env, '\n');
    free(ct_b64);
    kl_buf_free(&head);
    if (bad) {
        kl_buf_free(&env);
        set_err(err, cap, "out of memory");
        return -1;
    }
    *out = env.p;
    *out_len = env.n;
    return 0;
}

int kl_atrest_decode(const char *path, const void *in, size_t len,
                     char **out, size_t *out_len, int *was_encrypted,
                     char *err, size_t cap) {
    if (out) *out = NULL;
    if (out_len) *out_len = 0;
    if (was_encrypted) *was_encrypted = 0;
    if (err && cap) err[0] = 0;
    if (!out || !out_len || (len && !in)) {
        set_err(err, cap, "invalid decryption argument");
        return -1;
    }
    if (!kl_atrest_is_envelope(in, len)) {
        char *copy = malloc(len + 1);
        if (!copy) {
            set_err(err, cap, "out of memory");
            return -1;
        }
        if (len) memcpy(copy, in, len);
        copy[len] = 0;
        *out = copy;
        *out_len = len;
        return 0;
    }
    EnvHeader h;
    char herr[160] = "";
    if (parse_envelope((const char *)in, len, &h, herr, sizeof herr) != 0) {
        if (err && cap) snprintf(err, cap, "%s", herr);
        return -1;
    }
    unsigned char *ct = NULL;
    size_t ct_len = 0;
    if (b64_decode(h.ct_b64, h.ct_b64_len, &ct, &ct_len) != 0 ||
        ct_len < AT_TAG_LEN) {
        free(ct);
        set_err(err, cap, "invalid ciphertext in encrypted store");
        return -1;
    }
    char pass[AT_PASS_MAX + 1];
    if (resolve_pass(1, 0, pass, err, cap) != 0) {
        wipe(ct, ct_len);
        free(ct);
        return -1;
    }
    unsigned char key[AT_KEY_LEN];
    if (derive_key(pass, h.salt, h.iter, key) != 0) {
        wipe(pass, sizeof pass);
        wipe(ct, ct_len);
        free(ct);
        set_err(err, cap, "invalid KDF parameters in encrypted store");
        return -1;
    }
    wipe(pass, sizeof pass);
    size_t plen = ct_len - AT_TAG_LEN;
    unsigned char *plain = malloc(plen + 1);
    if (!plain) {
        wipe(key, sizeof key);
        wipe(ct, ct_len);
        free(ct);
        set_err(err, cap, "out of memory");
        return -1;
    }
    int rc = aead_open(key, h.nonce, (const unsigned char *)in, h.aad_len,
                       ct, ct_len, plain);
    wipe(key, sizeof key);
    wipe(ct, ct_len);
    free(ct);
    if (rc != 0) {
        wipe(plain, plen + 1);
        free(plain);
        if (err && cap)
            snprintf(err, cap,
                     "cannot decrypt %s: wrong passphrase or corrupted data",
                     path && *path ? path : "store");
        return -1;
    }
    plain[plen] = 0;
    *out = (char *)plain;
    *out_len = plen;
    if (was_encrypted) *was_encrypted = 1;
    return 0;
}

// ---- per-line records for append-only journals ----------------------------

typedef struct {
    int iter;
    unsigned char salt[AT_SALT_LEN];
    unsigned char nonce[AT_NONCE_LEN];
    const char *ct_b64;
    size_t ct_len;
    size_t aad_len;
} LineEnv;

static int line_parse_header(const char *line, size_t len, LineEnv *h) {
    memset(h, 0, sizeof *h);
    if (!line) return -1;
    const char *end = line + len;
    while (end > line &&
           (end[-1] == '\n' || end[-1] == '\r' ||
            end[-1] == ' ' || end[-1] == '\t'))
        end--;
    size_t m = strlen(AT_LINE_MAGIC);
    if ((size_t)(end - line) <= m || memcmp(line, AT_LINE_MAGIC, m) != 0 ||
        line[m] != ' ')
        return -1;
    const char *p = line + m + 1;
    if ((size_t)(end - p) <= 4 || memcmp(p, "kdf=", 4) != 0) return -1;
    p += 4;
    const char *q = memchr(p, ' ', (size_t)(end - p));
    if (!q || (size_t)(q - p) != strlen(AT_KDF) ||
        memcmp(p, AT_KDF, (size_t)(q - p)) != 0)
        return -1;
    p = q + 1;
    if ((size_t)(end - p) <= 5 || memcmp(p, "iter=", 5) != 0) return -1;
    p += 5;
    q = memchr(p, ' ', (size_t)(end - p));
    if (!q || parse_u64_digits(p, (size_t)(q - p), &h->iter) != 0) return -1;
    p = q + 1;
    if ((size_t)(end - p) <= 5 || memcmp(p, "salt=", 5) != 0) return -1;
    p += 5;
    q = memchr(p, ' ', (size_t)(end - p));
    if (!q) return -1;
    unsigned char *tmp = NULL;
    size_t tl = 0;
    if (b64_decode(p, (size_t)(q - p), &tmp, &tl) != 0 ||
        tl != AT_SALT_LEN) {
        free(tmp);
        return -1;
    }
    memcpy(h->salt, tmp, AT_SALT_LEN);
    free(tmp);
    tmp = NULL;
    p = q + 1;
    if ((size_t)(end - p) <= 6 || memcmp(p, "nonce=", 6) != 0) return -1;
    p += 6;
    q = memchr(p, ' ', (size_t)(end - p));
    if (!q) return -1;
    tl = 0;
    if (b64_decode(p, (size_t)(q - p), &tmp, &tl) != 0 ||
        tl != AT_NONCE_LEN) {
        free(tmp);
        return -1;
    }
    memcpy(h->nonce, tmp, AT_NONCE_LEN);
    free(tmp);
    p = q + 1;
    if ((size_t)(end - p) <= 3 || memcmp(p, "ct=", 3) != 0) return -1;
    h->aad_len = (size_t)(p - line);
    h->ct_b64 = p + 3;
    h->ct_len = (size_t)(end - (p + 3));
    return h->ct_len ? 0 : -1;
}

int kl_atrest_line_encrypt(const char *path, const char *template_line,
                           size_t template_len, const void *plain, size_t len,
                           char **out, size_t *out_len, char *err, size_t cap) {
    if (out) *out = NULL;
    if (out_len) *out_len = 0;
    if (err && cap) err[0] = 0;
    if (!out || !out_len || (len && !plain)) {
        set_err(err, cap, "invalid line encryption argument");
        return -1;
    }
    unsigned char salt[AT_SALT_LEN], nonce[AT_NONCE_LEN];
    int iter = AT_ITER;
    int have_template = 0;
    if (template_line && template_len &&
        kl_atrest_line_is_envelope(template_line, template_len)) {
        LineEnv th;
        if (line_parse_header(template_line, template_len, &th) != 0) {
            set_err(err, cap, "invalid encrypted line template");
            return -1;
        }
        memcpy(salt, th.salt, sizeof salt);
        iter = th.iter;
        have_template = 1;
    }
    if (!have_template && kl_random_bytes(salt, sizeof salt) != 0) {
        set_err(err, cap, "cannot obtain random bytes for encryption");
        return -1;
    }
    if (kl_random_bytes(nonce, sizeof nonce) != 0) {
        set_err(err, cap, "cannot obtain random bytes for encryption");
        return -1;
    }
    char pass[AT_PASS_MAX + 1];
    if (resolve_pass(0, 1, pass, err, cap) != 0) return -1;
    unsigned char key[AT_KEY_LEN];
    if (derive_key(pass, salt, iter, key) != 0) {
        wipe(pass, sizeof pass);
        set_err(err, cap, "invalid KDF parameters");
        return -1;
    }
    wipe(pass, sizeof pass);
    char *salt_b64 = b64_encode(salt, sizeof salt);
    char *nonce_b64 = b64_encode(nonce, sizeof nonce);
    if (!salt_b64 || !nonce_b64) {
        free(salt_b64);
        free(nonce_b64);
        wipe(key, sizeof key);
        set_err(err, cap, "out of memory");
        return -1;
    }
    KlBuf head = {0};
    int hbad = kl_buf_addf(&head, "%s kdf=%s iter=%d salt=%s nonce=%s ",
                           AT_LINE_MAGIC, AT_KDF, iter, salt_b64,
                           nonce_b64) != 0;
    free(salt_b64);
    free(nonce_b64);
    if (hbad || head.n > (1u << 20) || len > SIZE_MAX - AT_TAG_LEN) {
        kl_buf_free(&head);
        wipe(key, sizeof key);
        set_err(err, cap, "out of memory");
        return -1;
    }
    unsigned char *ct = malloc(len + AT_TAG_LEN);
    if (!ct) {
        kl_buf_free(&head);
        wipe(key, sizeof key);
        set_err(err, cap, "out of memory");
        return -1;
    }
    aead_seal(key, nonce, (const unsigned char *)head.p, head.n,
              (const unsigned char *)plain, len, ct);
    wipe(key, sizeof key);
    char *ct_b64 = b64_encode(ct, len + AT_TAG_LEN);
    wipe(ct, len + AT_TAG_LEN);
    free(ct);
    if (!ct_b64) {
        kl_buf_free(&head);
        set_err(err, cap, "out of memory");
        return -1;
    }
    KlBuf env = {0};
    int bad = kl_buf_add(&env, head.p, head.n) ||
              kl_buf_s(&env, "ct=") ||
              kl_buf_s(&env, ct_b64) ||
              kl_buf_c(&env, '\n');
    free(ct_b64);
    kl_buf_free(&head);
    if (bad) {
        kl_buf_free(&env);
        set_err(err, cap, "out of memory");
        return -1;
    }
    (void)path;
    *out = env.p;
    *out_len = env.n;
    return 0;
}

int kl_atrest_line_decode(const char *path, const char *line, size_t len,
                          char **out, size_t *out_len, int *was_encrypted,
                          char *err, size_t cap) {
    if (out) *out = NULL;
    if (out_len) *out_len = 0;
    if (was_encrypted) *was_encrypted = 0;
    if (err && cap) err[0] = 0;
    if (!out || !out_len || (len && !line)) {
        set_err(err, cap, "invalid line decryption argument");
        return -1;
    }
    if (!kl_atrest_line_is_envelope(line, len)) {
        char *copy = malloc(len + 1);
        if (!copy) {
            set_err(err, cap, "out of memory");
            return -1;
        }
        if (len) memcpy(copy, line, len);
        copy[len] = 0;
        *out = copy;
        *out_len = len;
        return 0;
    }
    LineEnv h;
    if (line_parse_header(line, len, &h) != 0) {
        set_err(err, cap, "invalid encrypted line record");
        return -1;
    }
    unsigned char *ct = NULL;
    size_t ct_len = 0;
    if (b64_decode(h.ct_b64, h.ct_len, &ct, &ct_len) != 0 ||
        ct_len < AT_TAG_LEN) {
        free(ct);
        set_err(err, cap, "invalid ciphertext in encrypted line");
        return -1;
    }
    char pass[AT_PASS_MAX + 1];
    if (resolve_pass(1, 0, pass, err, cap) != 0) {
        wipe(ct, ct_len);
        free(ct);
        return -1;
    }
    unsigned char key[AT_KEY_LEN];
    if (derive_key(pass, h.salt, h.iter, key) != 0) {
        wipe(pass, sizeof pass);
        wipe(ct, ct_len);
        free(ct);
        set_err(err, cap, "invalid KDF parameters in encrypted line");
        return -1;
    }
    wipe(pass, sizeof pass);
    size_t plen = ct_len - AT_TAG_LEN;
    unsigned char *plain = malloc(plen + 1);
    if (!plain) {
        wipe(key, sizeof key);
        wipe(ct, ct_len);
        free(ct);
        set_err(err, cap, "out of memory");
        return -1;
    }
    int rc = aead_open(key, h.nonce, (const unsigned char *)line, h.aad_len,
                       ct, ct_len, plain);
    wipe(key, sizeof key);
    wipe(ct, ct_len);
    free(ct);
    if (rc != 0) {
        wipe(plain, plen + 1);
        free(plain);
        if (err && cap)
            snprintf(err, cap,
                     "cannot decrypt %s: wrong passphrase or corrupted data",
                     path && *path ? path : "line");
        return -1;
    }
    plain[plen] = 0;
    *out = (char *)plain;
    *out_len = plen;
    if (was_encrypted) *was_encrypted = 1;
    return 0;
}

int kl_atrest_should_encrypt(const char *path) {
    if (kl_atrest_explicit_configured() || g_session_set) return 1;
    return kl_atrest_file_is_encrypted(path) == 1;
}

// Sensitive stores must stay private to the owner. Older builds and fixtures
// may have created a store with a looser mode; tighten it on first read so a
// plaintext store never stays group/world readable.
static void tighten_store_mode(const char *path) {
#if !defined(_WIN32)
    int mode = 0;
    if (path && *path && kl_file_mode(path, &mode) == 0 && (mode & 0077))
        (void)kl_file_chmod(path, 0600);
#else
    (void)path;
#endif
}

int kl_atrest_read_file(const char *path, size_t plain_max, int nofollow,
                        char **out, size_t *len, char *err, size_t cap) {
    if (out) *out = NULL;
    if (len) *len = 0;
    if (err && cap) err[0] = 0;
    if (plain_max > SIZE_MAX / 2 - 4096) {
        set_err(err, cap, "file limit too large");
        return -1;
    }
    tighten_store_mode(path);
    size_t enc_max = KL_ATREST_FILE_MAX(plain_max);
    char *raw = NULL;
    size_t raw_len = 0;
    int rc = kl_file_read_all(path, enc_max, nofollow, &raw, &raw_len,
                              err, cap);
    if (rc != 0) return rc;
    char *plain = NULL;
    size_t plen = 0;
    char derr[256] = "";
    if (kl_atrest_decode(path, raw, raw_len, &plain, &plen, NULL,
                         derr, sizeof derr) != 0) {
        free(raw);
        if (err && cap) snprintf(err, cap, "%s", derr);
        return -1;
    }
    free(raw);
    if (plen > plain_max) {
        wipe(plain, plen);
        free(plain);
        if (err && cap) snprintf(err, cap, "file too large");
        return -1;
    }
    *out = plain;
    *len = plen;
    return 0;
}

int kl_atrest_write_file(const char *path, const void *plain, size_t len,
                         int mode, int force_mode, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    int enc = force_mode == 1 ? 0 : force_mode == 2 ? 1
                                                      : kl_atrest_should_encrypt(path);
    if (!enc)
        return kl_write_file_atomic_bytes(path, plain, len, mode, err, cap);
    char *env = NULL;
    size_t env_len = 0;
    char eerr[256] = "";
    if (kl_atrest_encrypt(path, plain, len, &env, &env_len, eerr,
                          sizeof eerr) != 0) {
        if (err && cap) snprintf(err, cap, "%s", eerr);
        return -1;
    }
    int rc = kl_write_file_atomic_bytes(path, env, env_len, mode, err, cap);
    wipe(env, env_len);
    free(env);
    return rc;
}

int kl_atrest_convert_file(const char *path, int encrypt, size_t plain_max,
                           int *changed, char *err, size_t cap) {
    if (changed) *changed = 0;
    if (err && cap) err[0] = 0;
    if (!path || !*path) {
        set_err(err, cap, "invalid store path");
        return -1;
    }
    if (!kl_file_exists(path)) return 0;
    tighten_store_mode(path);
    size_t enc_max = KL_ATREST_FILE_MAX(plain_max);
    char *raw = NULL;
    size_t raw_len = 0;
    if (kl_file_read_all(path, enc_max, 0, &raw, &raw_len, err, cap) != 0) {
        if (err && cap && !err[0])
            snprintf(err, cap, "cannot read %s", path);
        return -1;
    }
    char *plain = NULL;
    size_t plen = 0;
    int was_enc = 0;
    char derr[256] = "";
    if (kl_atrest_decode(path, raw, raw_len, &plain, &plen, &was_enc,
                         derr, sizeof derr) != 0) {
        free(raw);
        if (err && cap) snprintf(err, cap, "%s", derr);
        return -1;
    }
    free(raw);
    if (plen > plain_max) {
        wipe(plain, plen);
        free(plain);
        set_err(err, cap, "store file is too large");
        return -1;
    }
    int rc = 0;
    if (encrypt && !was_enc) {
        rc = kl_atrest_write_file(path, plain, plen, 0600, 2, err, cap);
        if (rc == 0 && changed) *changed = 1;
    } else if (!encrypt && was_enc) {
        rc = kl_atrest_write_file(path, plain, plen, 0600, 1, err, cap);
        if (rc == 0 && changed) *changed = 1;
    }
    wipe(plain, plen);
    free(plain);
    return rc;
}

// ---- self-test -------------------------------------------------------------

int kl_crypto_selftest(char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    unsigned char dk[32];
    // PBKDF2-HMAC-SHA256 known-answer vectors (password "password", salt "salt").
    pbkdf2_sha256("password", 8, (const unsigned char *)"salt", 4, 1, dk);
    if (!have_hex(dk, "120fb6cffcf8b32c43e7225256c4f837"
                       "a86548c92ccc35480805987cb70be17b")) {
        set_err(err, cap, "PBKDF2 c=1 vector failed");
        return -1;
    }
    pbkdf2_sha256("password", 8, (const unsigned char *)"salt", 4, 2, dk);
    if (!have_hex(dk, "ae4d0c95af6b46d32d0adff928f06dd0"
                       "2a303f8ef3c251dfd6e2d85a95474c43")) {
        set_err(err, cap, "PBKDF2 c=2 vector failed");
        return -1;
    }
    // RFC 8439 §2.8.2 ChaCha20-Poly1305 AEAD test vector.
    static const unsigned char key[32] = {
        0x80, 0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
        0x88, 0x89, 0x8a, 0x8b, 0x8c, 0x8d, 0x8e, 0x8f,
        0x90, 0x91, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,
        0x98, 0x99, 0x9a, 0x9b, 0x9c, 0x9d, 0x9e, 0x9f,
    };
    static const unsigned char nonce[12] = {
        0x07, 0x00, 0x00, 0x00, 0x40, 0x41,
        0x42, 0x43, 0x44, 0x45, 0x46, 0x47,
    };
    static const unsigned char aad[12] = {
        0x50, 0x51, 0x52, 0x53, 0xc0, 0xc1,
        0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7,
    };
    static const char pt[] =
        "Ladies and Gentlemen of the class of '99: If I could offer you only "
        "one tip for the future, sunscreen would be it.";
    static const char expect_hex[] =
        "d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d6"
        "3dbea45e8ca9671282fafb69da92728b1a71de0a9e060b2905d6a5b67ecd3b36"
        "92ddbd7f2d778b8c9803aee328091b58fab324e4fad675945585808b4831d7bc"
        "3ff4def08e4b7a9de576d26586cec64b6116"
        "1ae10b594f09e26a7e902ecbd0600691";
    size_t ptlen = sizeof pt - 1;
    unsigned char *ct = malloc(ptlen + AT_TAG_LEN);
    unsigned char *back = malloc(ptlen + 1);
    if (!ct || !back) {
        free(ct); free(back);
        set_err(err, cap, "out of memory in crypto self-test");
        return -1;
    }
    aead_seal(key, nonce, aad, sizeof aad,
              (const unsigned char *)pt, ptlen, ct);
    size_t exp_len = strlen(expect_hex) / 2;
    int ok = exp_len == ptlen + AT_TAG_LEN && have_hex(ct, expect_hex);
    if (ok) {
        ok = aead_open(key, nonce, aad, sizeof aad, ct,
                       ptlen + AT_TAG_LEN, back) == 0 &&
             memcmp(back, pt, ptlen) == 0;
    }
    if (ok) {
        ct[0] ^= 1;
        ok = aead_open(key, nonce, aad, sizeof aad, ct,
                       ptlen + AT_TAG_LEN, back) != 0;
    }
    free(ct);
    free(back);
    if (!ok) {
        set_err(err, cap, "ChaCha20-Poly1305 RFC 8439 vector failed");
        return -1;
    }
    return 0;
}
