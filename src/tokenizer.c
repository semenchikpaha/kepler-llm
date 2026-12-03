// tokenizer.c — byte-level BPE encoder for Qwen GGUF files.
//
// Two stages, mirroring llama.cpp's qwen35 path:
//   1. split text into pieces with the qwen35 pre-tokenizer (ported from
//      llama.cpp unicode_regex_split_custom_qwen35), using the generated
//      Unicode category ranges in unicode_flags.h;
//   2. byte-level BPE over each piece using the merge list from the GGUF.
//
// The merge and vocabulary strings in the file are stored in GPT-2 "byte-level
// unicode" form (space -> U+0120 etc.). They are decoded back to raw bytes once
// at load time, so BPE works on bytes and needs no per-encode mapping.
#include "tokenizer.h"
#include "unicode_flags.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define TB_MAX_SPECIAL 128

typedef struct {
    uint64_t key;      // (a << 32) | b
    int rank;
    int mid;           // merged token id
} MergeEnt;

struct Tokenizer {
    int n_vocab;
    unsigned char **tok;   // decoded token bytes
    int *tok_len;
    int *tok_type;
    int eos, bos, unk, pad;
    int add_bos;

    // vocab hash: bytes -> id
    int *vtab;             // power-of-two table of ids+1, 0 = empty
    uint32_t vmask;

    // merges hash
    MergeEnt *mtab;
    uint32_t mmask;

    // special tokens (type >= 3), longest first
    int n_spec;
    int spec_id[TB_MAX_SPECIAL];
    unsigned char *spec_text[TB_MAX_SPECIAL];
    int spec_len[TB_MAX_SPECIAL];
};

// ---- byte-level unicode map (GPT-2) --------------------------------------
static int16_t b2u[256];       // byte -> codepoint
static int32_t u2b[65536];     // codepoint (BMP only, enough for the map) -> byte

static void init_byte_maps(void) {
    static int done;
    if (done) return;
    for (int i = 0; i < 65536; i++) u2b[i] = -1;
    int n = 0;
    for (int b = 0; b < 256; b++) {
        int ok = (b >= '!' && b <= '~') || (b >= 0xA1 && b <= 0xAC) || (b >= 0xAE && b <= 0xFF);
        int cp;
        if (ok) cp = b;
        else { cp = 256 + n; n++; }
        b2u[b] = (int16_t)cp;
        u2b[cp] = b;
    }
    done = 1;
}

// ---- UTF-8 ---------------------------------------------------------------
static int utf8_decode(const unsigned char *s, int len, int *pos, uint32_t *out) {
    if (*pos >= len) return 0;
    unsigned char c = s[*pos];
    uint32_t cp; int extra;
    if (c < 0x80) { cp = c; extra = 0; }
    else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; extra = 1; }
    else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; extra = 2; }
    else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; extra = 3; }
    else { cp = c; extra = 0; }   // invalid byte: pass through
    if (*pos + extra >= len) extra = len - *pos - 1;
    for (int i = 1; i <= extra; i++) {
        unsigned char cc = s[*pos + i];
        if ((cc & 0xC0) != 0x80) { extra = i - 1; break; }
        cp = (cp << 6) | (cc & 0x3F);
    }
    *pos += extra + 1;
    *out = cp;
    return extra + 1;
}

static int utf8_encode(uint32_t cp, unsigned char *out) {
    if (cp < 0x80) { out[0] = (unsigned char)cp; return 1; }
    if (cp < 0x800) { out[0] = 0xC0 | (cp >> 6); out[1] = 0x80 | (cp & 0x3F); return 2; }
    if (cp < 0x10000) { out[0] = 0xE0 | (cp >> 12); out[1] = 0x80 | ((cp >> 6) & 0x3F); out[2] = 0x80 | (cp & 0x3F); return 3; }
    out[0] = 0xF0 | (cp >> 18); out[1] = 0x80 | ((cp >> 12) & 0x3F);
    out[2] = 0x80 | ((cp >> 6) & 0x3F); out[3] = 0x80 | (cp & 0x3F);
    return 4;
}

// ---- hashing -------------------------------------------------------------
static uint64_t hash_bytes(const unsigned char *s, int n) {
    uint64_t h = 1469598103934665603ULL;
    for (int i = 0; i < n; i++) { h ^= s[i]; h *= 1099511628211ULL; }
    return h;
}

// decode a byte-level unicode token string into raw bytes
static int decode_bl(const char *s, unsigned char **out) {
    int n = (int)strlen(s);
    unsigned char *b = malloc((size_t)n + 4);
    if (!b) return -1;
    int o = 0, p = 0;
    while (p < n) {
        uint32_t cp;
        utf8_decode((const unsigned char *)s, n, &p, &cp);
        if (cp < 65536 && u2b[cp] >= 0) b[o++] = (unsigned char)u2b[cp];
        else o += utf8_encode(cp, b + o);
    }
    b[o] = 0;   // callers also hash these bytes as C strings
    *out = b;
    return o;
}

// ---- load ----------------------------------------------------------------
static void vtab_insert(Tokenizer *t, const unsigned char *s, int n, int id);
static int tok_id_len(const Tokenizer *t, const unsigned char *s, int n);

Tokenizer *tok_load(GgufFile *g) {
    if (!g) return NULL;
    init_byte_maps();
    const char *model = gguf_str(g, "tokenizer.ggml.model");
    if (!model || strcmp(model, "gpt2")) {
        fprintf(stderr, "tokenizer: unsupported model %s\n", model ? model : "(none)");
        return NULL;
    }
    GgufKV *kt = gguf_kv(g, "tokenizer.ggml.tokens");
    GgufKV *km = gguf_kv(g, "tokenizer.ggml.merges");
    if (!kt || !km || kt->type != 9 || kt->arr_type != 8) {
        fprintf(stderr, "tokenizer: missing token/merges arrays\n");
        return NULL;
    }
    Tokenizer *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->n_vocab = (int)kt->arr_n;
    t->tok = calloc((size_t)t->n_vocab, sizeof *t->tok);
    t->tok_len = calloc((size_t)t->n_vocab, sizeof *t->tok_len);
    t->tok_type = calloc((size_t)t->n_vocab, sizeof *t->tok_type);
    if (!t->tok || !t->tok_len || !t->tok_type) { tok_free(t); return NULL; }

    uint64_t nt = 0;
    uint32_t *types = gguf_arr_u32(g, "tokenizer.ggml.token_type", &nt);

    uint32_t vsz = 1;
    while (vsz < (uint32_t)t->n_vocab * 2u) vsz <<= 1;
    t->vtab = calloc(vsz, sizeof *t->vtab);
    t->vmask = vsz - 1;

    for (int i = 0; i < t->n_vocab; i++) {
        const char *s = kt->arr_str[i];
        int n = decode_bl(s, &t->tok[i]);
        if (n < 0) { tok_free(t); return NULL; }
        t->tok_len[i] = n;
        t->tok_type[i] = types && (uint64_t)i < nt ? (int)types[i] : 1;
        vtab_insert(t, t->tok[i], n, i);
    }

    // merges
    uint32_t msz = 1;
    while (msz < (uint32_t)km->arr_n * 2u) msz <<= 1;
    t->mtab = calloc(msz, sizeof *t->mtab);
    t->mmask = msz - 1;
    int nskip = 0;
    for (uint64_t r = 0; r < km->arr_n; r++) {
        const char *s = km->arr_str[r];
        const char *sp = strchr(s, ' ');
        if (!sp) { nskip++; continue; }
        char left[512], right[512];
        int ln = (int)(sp - s), rn = (int)strlen(sp + 1);
        if (ln >= (int)sizeof left || rn >= (int)sizeof right) { nskip++; continue; }
        memcpy(left, s, ln); left[ln] = 0;
        memcpy(right, sp + 1, rn + 1);
        unsigned char *lb, *rb; char *join;
        int lbl = decode_bl(left, &lb), rbl = decode_bl(right, &rb);
        join = malloc((size_t)(lbl + rbl) + 1);
        memcpy(join, lb, lbl); memcpy(join + lbl, rb, rbl); join[lbl + rbl] = 0;
        int a = tok_id(t, (const char *)lb);      // re-uses the vocab hash on raw bytes
        int b = tok_id(t, (const char *)rb);
        int m = tok_id(t, join);
        free(lb); free(rb); free(join);
        if (a < 0 || b < 0 || m < 0) { nskip++; continue; }
        uint64_t key = ((uint64_t)(uint32_t)a << 32) | (uint32_t)b;
        uint32_t h = (uint32_t)(key * 0x9E3779B97F4A7C15ULL >> 40) & t->mmask;
        while (t->mtab[h].key && t->mtab[h].key != key + 1) h = (h + 1) & t->mmask;
        // key stored as key+1 so 0 means empty
        if (!t->mtab[h].key) {
            t->mtab[h].key = key + 1;
            t->mtab[h].rank = (int)r;
            t->mtab[h].mid = m;
        }
    }
    if (nskip) fprintf(stderr, "tokenizer: %d merges skipped\n", nskip);

    // specials
    for (int i = 0; i < t->n_vocab && t->n_spec < TB_MAX_SPECIAL; i++) {
        if (t->tok_type[i] >= 3 && t->tok_len[i] > 0) {
            t->spec_id[t->n_spec] = i;
            t->spec_text[t->n_spec] = t->tok[i];
            t->spec_len[t->n_spec] = t->tok_len[i];
            t->n_spec++;
        }
    }
    // longest first so the scan is greedy
    for (int i = 0; i < t->n_spec; i++)
        for (int j = i + 1; j < t->n_spec; j++)
            if (t->spec_len[j] > t->spec_len[i]) {
                int ti = t->spec_id[i]; unsigned char *tt = t->spec_text[i]; int tl = t->spec_len[i];
                t->spec_id[i] = t->spec_id[j]; t->spec_text[i] = t->spec_text[j]; t->spec_len[i] = t->spec_len[j];
                t->spec_id[j] = ti; t->spec_text[j] = tt; t->spec_len[j] = tl;
            }

    uint32_t v = 0;
    t->eos = gguf_u32(g, "tokenizer.ggml.eos_token_id", &v) == 0 ? (int)v : -1;
    t->bos = gguf_u32(g, "tokenizer.ggml.bos_token_id", &v) == 0 ? (int)v : -1;
    t->unk = gguf_u32(g, "tokenizer.ggml.unknown_token_id", &v) == 0 ? (int)v : -1;
    t->pad = gguf_u32(g, "tokenizer.ggml.padding_token_id", &v) == 0 ? (int)v : -1;
    GgufKV *kb = gguf_kv(g, "tokenizer.ggml.add_bos_token");
    t->add_bos = kb ? (int)kb->v.u : 0;
    return t;
}

void tok_free(Tokenizer *t) {
    if (!t) return;
    if (t->tok) for (int i = 0; i < t->n_vocab; i++) free(t->tok[i]);
    free(t->tok); free(t->tok_len); free(t->tok_type);
    free(t->vtab); free(t->mtab);
    free(t);
}

static void vtab_insert(Tokenizer *t, const unsigned char *s, int n, int id) {
    uint64_t h = hash_bytes(s, n);
    uint32_t i = (uint32_t)h & t->vmask;
    while (t->vtab[i] && t->vtab[i] != id + 1) i = (i + 1) & t->vmask;
    t->vtab[i] = id + 1;
}

int tok_id(const Tokenizer *t, const char *s) {
    int n = (int)strlen(s);
    return tok_id_len(t, (const unsigned char *)s, n);
}

int tok_id_len(const Tokenizer *t, const unsigned char *s, int n) {
    uint64_t h = hash_bytes(s, n);
    uint32_t i = (uint32_t)h & t->vmask;
    while (t->vtab[i]) {
        int id = t->vtab[i] - 1;
        if (t->tok_len[id] == n && !memcmp(t->tok[id], s, (size_t)n)) return id;
        i = (i + 1) & t->vmask;
    }
    return -1;
}

int tok_piece(const Tokenizer *t, int id, char *buf, int bufsz) {
    if (id < 0 || id >= t->n_vocab) return -1;
    int n = t->tok_len[id];
    if (n >= bufsz) n = bufsz - 1;
    if (n > 0) memcpy(buf, t->tok[id], (size_t)n);
    if (bufsz > 0) buf[n] = 0;
    return n;
}

int tok_token_bytes(const Tokenizer *t, int id, const unsigned char **out) {
    if (!t || id < 0 || id >= t->n_vocab) return -1;
    if (out) *out = t->tok[id];
    return t->tok_len[id];
}

int tok_n_vocab(const Tokenizer *t) { return t->n_vocab; }
int tok_eos(const Tokenizer *t) { return t->eos; }
int tok_bos(const Tokenizer *t) { return t->bos; }
int tok_unk(const Tokenizer *t) { return t->unk; }
int tok_add_bos(const Tokenizer *t) { return t->add_bos; }

int tok_is_eog(const Tokenizer *t, int id) {
    if (id == t->eos) return 1;
    // <|im_end|> / <|endoftext|> may not be marked eos in remapped vocabs.
    // Only control (token_type >= 3) tokens count: Qwen3.5 GGUFs contain
    // literal vocabulary entries "<|endoftext|>" / "<|end|>" (type 1), and one
    // of them is the single most likely token after a ChatML <think> block, so
    // stopping on spelling alone ended every chat turn after zero tokens.
    if (id < 0 || id >= t->n_vocab || t->tok_type[id] < 3) return 0;
    const char *s = (const char *)t->tok[id];
    int n = t->tok_len[id];
    static const char *names[] = { "<|im_end|>", "<|endoftext|>", "<|end|>" };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        int m = (int)strlen(names[i]);
        if (n == m && !memcmp(s, names[i], (size_t)m)) return 1;
    }
    return 0;
}

// ---- pre-tokenizer (ported from llama.cpp unicode_regex_split_custom_qwen35)
typedef struct { unsigned char *s; int len; } Span;

static void span_push(Span **v, int *n, int *cap, const unsigned char *s, int len) {
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 16; *v = realloc(*v, (size_t)*cap * sizeof **v); }
    (*v)[*n].s = (unsigned char *)s;
    (*v)[*n].len = len;
    (*n)++;
}

static int pre_split(const unsigned char *s, int len, Span **out) {
    int cap = len + 1;
    uint32_t *cp = malloc((size_t)cap * sizeof *cp);
    int *off = malloc((size_t)(cap + 1) * sizeof *off);
    int n = 0, p = 0;
    while (p < len) {
        int o = p;
        utf8_decode(s, len, &p, &cp[n]);
        off[n] = o;
        n++;
    }
    off[n] = len;
#define F(i) ((i) < n ? uf_flags(cp[i]) : 0)
#define C(i) ((i) < n ? cp[i] : 0xFFFFFFFFu)
    int nc = 0, sc = 0;
    Span *spans = NULL;
    int pos = 0;
    while (pos < n) {
        uint32_t c = C(pos);
        int f = F(pos);
        int start = pos;
        if (c == '\'' && pos + 1 < n) {
            uint32_t c1 = C(pos + 1) | 32;
            if (c1 == 's' || c1 == 't' || c1 == 'm' || c1 == 'd') {
                pos += 2;
                span_push(&spans, &nc, &sc, s + off[start], off[pos] - off[start]);
                continue;
            }
            if (pos + 2 < n) {
                uint32_t c2 = C(pos + 2) | 32;
                if ((c1 == 'r' && c2 == 'e') || (c1 == 'v' && c2 == 'e') || (c1 == 'l' && c2 == 'l')) {
                    pos += 3;
                    span_push(&spans, &nc, &sc, s + off[start], off[pos] - off[start]);
                    continue;
                }
            }
        }
        if (!(c == '\r' || c == '\n' || (f & 4))) {
            if ((f & 1) || (f & 2) || (F(pos + 1) & 2) || (F(pos + 1) & 1)) {
                pos++;
                while ((F(pos) & 1) || (F(pos) & 2)) pos++;
                span_push(&spans, &nc, &sc, s + off[start], off[pos] - off[start]);
                continue;
            }
        }
        if (f & 4) {
            pos++;
            span_push(&spans, &nc, &sc, s + off[start], off[pos] - off[start]);
            continue;
        }
        // optional space + run of non-space/non-letter/non-mark/non-number
        int f2 = (c == ' ') ? F(pos + 1) : f;
        if (!(f2 & 8) && !(f2 & 1) && !(f2 & 2) && !(f2 & 4) && f) {
            pos += (c == ' ');
            while (pos < n) {
                int g = F(pos);
                if ((g & 8) || (g & 1) || (g & 2) || (g & 4) || !g) break;
                pos++;
            }
            while (C(pos) == '\r' || C(pos) == '\n') pos++;
            span_push(&spans, &nc, &sc, s + off[start], off[pos] - off[start]);
            continue;
        }
        int nws = 0, last_rn = 0;
        while (pos + nws < n && (F(pos + nws) & 8)) {
            uint32_t c2 = C(pos + nws);
            if (c2 == '\r' || c2 == '\n') last_rn = pos + nws + 1;
            nws++;
        }
        if (last_rn > 0) {
            pos = last_rn;
            span_push(&spans, &nc, &sc, s + off[start], off[pos] - off[start]);
            continue;
        }
        if (nws > 1 && pos + nws < n) {
            pos += nws - 1;
            span_push(&spans, &nc, &sc, s + off[start], off[pos] - off[start]);
            continue;
        }
        if (nws > 0) {
            pos += nws;
            span_push(&spans, &nc, &sc, s + off[start], off[pos] - off[start]);
            continue;
        }
        pos++;
        span_push(&spans, &nc, &sc, s + off[start], off[pos] - off[start]);
    }
#undef F
#undef C
    free(cp); free(off);
    *out = spans;
    return nc;
}

// ---- BPE -----------------------------------------------------------------
static int merge_lookup(const Tokenizer *t, int a, int b, int *mid) {
    uint64_t key = ((uint64_t)(uint32_t)a << 32) | (uint32_t)b;
    uint32_t h = (uint32_t)(key * 0x9E3779B97F4A7C15ULL >> 40) & t->mmask;
    while (t->mtab[h].key) {
        if (t->mtab[h].key == key + 1) { *mid = t->mtab[h].mid; return t->mtab[h].rank; }
        h = (h + 1) & t->mmask;
    }
    return -1;
}

static int bpe_piece(const Tokenizer *t, const unsigned char *s, int len, int *out, int max_ids) {
    if (len <= 0) return 0;
    int cap = len + 1;
    int *sym = malloc((size_t)cap * sizeof *sym);
    int n = 0;
    for (int i = 0; i < len; i++) {
        int id = tok_id_len(t, s + i, 1);
        sym[n++] = id >= 0 ? id : t->unk;
        if (sym[n - 1] < 0) { free(sym); return -1; }   // no single-byte token
    }
    while (n > 1) {
        int best = -1, best_pos = -1, best_mid = -1;
        for (int i = 0; i + 1 < n; i++) {
            int mid;
            int r = merge_lookup(t, sym[i], sym[i + 1], &mid);
            if (r >= 0 && (best < 0 || r < best)) { best = r; best_pos = i; best_mid = mid; }
        }
        if (best < 0) break;
        // merge every occurrence of this pair in one pass
        int w = 0;
        for (int i = 0; i < n; ) {
            int mid;
            if (i + 1 < n && merge_lookup(t, sym[i], sym[i + 1], &mid) == best) {
                sym[w++] = best_mid;
                i += 2;
            } else {
                sym[w++] = sym[i++];
            }
        }
        n = w;
    }
    if (n > max_ids) { free(sym); return -1; }
    memcpy(out, sym, (size_t)n * sizeof *out);
    free(sym);
    return n;
}

int tok_encode(const Tokenizer *t, const char *text, int *ids, int max_ids, int parse_special) {
    const unsigned char *s = (const unsigned char *)text;
    int len = (int)strlen(text);
    int nout = 0;
    int p = 0;
    int chunk_start = 0;
    while (p <= len) {
        int matched = -1, mlen = 0;
        if (parse_special && p < len) {
            for (int i = 0; i < t->n_spec; i++) {
                int sl = t->spec_len[i];
                if (sl <= 0 || p + sl > len) continue;
                if (!memcmp(s + p, t->spec_text[i], (size_t)sl)) { matched = t->spec_id[i]; mlen = sl; break; }
            }
        }
        if (matched >= 0 || p == len) {
            // flush plain chunk [chunk_start, p)
            int clen = p - chunk_start;
            if (clen > 0) {
                Span *spans = NULL;
                int ns = pre_split(s + chunk_start, clen, &spans);
                for (int i = 0; i < ns; i++) {
                    int got = bpe_piece(t, spans[i].s, spans[i].len, ids + nout, max_ids - nout);
                    if (got < 0) { free(spans); return -1; }
                    nout += got;
                }
                free(spans);
            }
            if (matched >= 0) {
                if (nout >= max_ids) return -1;
                ids[nout++] = matched;
                p += mlen;
                chunk_start = p;
                continue;
            }
            break;
        }
        p++;
    }
    return nout;
}
