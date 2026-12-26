// test_qwen3_dense.c — synthetic dense qwen3 GGUF (no output gate, CPU path).
//
// Dense qwen3 differs from the qwen35 hybrid: every layer is full attention,
// attn_q has compact H*D rows (no per-head gate), there is no ssm.* metadata,
// rope.dimension_count may be omitted, the second norm is ffn_norm.weight and
// there is no attention output gate (identity). This builds a tiny F32 model
// on disk and checks loader, no-gate attention, CPU forward, batched prefill,
// state snapshot round-trip and the planner's CPU-only classification.
#include "model.h"
#include "forward.h"
#include "qfmt.h"
#include "gpu.h"
#include "gpu_model.h"
#include "config.h"
#include "kl_platform.h"
#include "test_util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

typedef struct { const char *name; int nd; uint64_t dims[2]; uint32_t type; size_t bytes, off; } T;
static int fails;

static void w8(FILE *f, uint64_t v) { fwrite(&v, 8, 1, f); }
static void w4(FILE *f, uint32_t v) { fwrite(&v, 4, 1, f); }
static void wstr(FILE *f, const char *s) { uint64_t n = strlen(s); w8(f, n); fwrite(s, 1, n, f); }
static void wkv_u32(FILE *f, const char *k, uint32_t v) { wstr(f, k); w4(f, 4); w4(f, v); }
static void wkv_f32(FILE *f, const char *k, float v) { wstr(f, k); w4(f, 6); fwrite(&v, 4, 1, f); }
static void wkv_str(FILE *f, const char *k, const char *v) { wstr(f, k); w4(f, 8); wstr(f, v); }
static size_t align32(size_t n) { return (n + 31) & ~(size_t)31; }

static void write_pattern(FILE *f, int M, int K, int seed) {
    for (int r = 0; r < M; r++)
        for (int c = 0; c < K; c++) {
            float v = 0.015f * (float)(((r * 7 + c * 3 + seed * 11) % 19) - 9);
            fwrite(&v, 4, 1, f);
        }
}

static void write_vec(FILE *f, int n, float val) {
    for (int i = 0; i < n; i++) fwrite(&val, 4, 1, f);
}

static void check(int ok, const char *what) {
    printf("  %s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) fails++;
}

static void make_fixture_opts(char *path, size_t cap, int llama) {
    enum { E = 128, F = 256, V = 8, HD = 32, NH = 4, NKV = 2 };
    enum { QD = NH * HD, KD = NKV * HD };
    const char *arch = llama ? "llama" : "qwen3";
    if (kl_temp_file_create(llama ? "kllm_llama_dense" : "kllm_qwen3_dense",
                            ".gguf", path, cap, NULL, 0) != 0) return;
    FILE *f = fopen(path, "wb");
    if (!f) return;
    T t[16]; int n = 0;
#define ADD_T(name_, nd_, d0, d1, M_, K_, seed_) do { \
        T *x = &t[n++]; x->name = name_; x->nd = nd_; x->dims[0] = d0; \
        if (nd_ > 1) { x->dims[1] = d1; } x->type = 0; \
        x->bytes = (size_t)(M_) * (K_) * 4; x->off = 0; (void)(seed_); \
    } while (0)
    ADD_T("token_embd.weight",            2, E,  V,  V, E,  1);
    ADD_T("output.weight",                2, E,  V,  V, E,  2);
    ADD_T("output_norm.weight",           1, E,  0,  1, E,  3);
    ADD_T("blk.0.attn_norm.weight",       1, E,  0,  1, E,  4);
    ADD_T("blk.0.ffn_norm.weight",        1, E,  0,  1, E,  5);
    ADD_T("blk.0.attn_q.weight",          2, E,  QD, QD, E, 6);
    ADD_T("blk.0.attn_k.weight",          2, E,  KD, KD, E, 7);
    ADD_T("blk.0.attn_v.weight",          2, E,  KD, KD, E, 8);
    ADD_T("blk.0.attn_output.weight",     2, QD, E,  E, QD, 9);
    if (!llama) {
        ADD_T("blk.0.attn_q_norm.weight", 1, HD, 0,  1, HD, 10);
        ADD_T("blk.0.attn_k_norm.weight", 1, HD, 0,  1, HD, 11);
    }
    ADD_T("blk.0.ffn_gate.weight",        2, E,  F,  F, E,  12);
    ADD_T("blk.0.ffn_up.weight",          2, E,  F,  F, E,  13);
    ADD_T("blk.0.ffn_down.weight",        2, F,  E,  E, F,  14);
#undef ADD_T
    size_t cur = 0;
    for (int i = 0; i < n; i++) {
        t[i].off = cur;
        cur = align32(cur + t[i].bytes);
    }
    fwrite("GGUF", 1, 4, f);
    w4(f, 3); w8(f, (uint64_t)n); w8(f, llama ? 8 : 9);
    char kbuf[64];
    wkv_str(f, "general.architecture", arch);
#define KV32(nm_, val_) do { snprintf(kbuf, sizeof kbuf, "%s.%s", arch, nm_); \
                             wkv_u32(f, kbuf, (uint32_t)(val_)); } while (0)
#define KV32F(nm_, val_) do { snprintf(kbuf, sizeof kbuf, "%s.%s", arch, nm_); \
                              wkv_f32(f, kbuf, (val_)); } while (0)
    KV32("embedding_length", E);
    KV32("block_count", 1);
    KV32("feed_forward_length", F);
    KV32("attention.head_count", NH);
    KV32("attention.head_count_kv", NKV);
    if (!llama) KV32("attention.key_length", HD);
    KV32F("rope.freq_base", 10000.0f);
    KV32F("attention.layer_norm_rms_epsilon", 1e-6f);
#undef KV32
#undef KV32F
    for (int i = 0; i < n; i++) {
        wstr(f, t[i].name);
        w4(f, (uint32_t)t[i].nd);
        for (int d = 0; d < t[i].nd; d++) w8(f, t[i].dims[d]);
        w4(f, t[i].type);
        w8(f, (uint64_t)t[i].off);
    }
    long hdr = ftell(f);
    int pad = (int)(align32((size_t)hdr) - (size_t)hdr);
    for (int i = 0; i < pad; i++) fputc(0, f);
    long dstart = ftell(f);
    for (int i = 0; i < n; i++) {
        while (ftell(f) < dstart + (long)t[i].off) fputc(0, f);
        const char *nm = t[i].name;
        if (strstr(nm, "_norm.weight")) write_vec(f, (int)(t[i].bytes / 4), 1.0f);
        else if (!strcmp(nm, "token_embd.weight")) write_pattern(f, V, E, 1);
        else if (!strcmp(nm, "output.weight")) write_pattern(f, V, E, 2);
        else if (!strcmp(nm, "blk.0.attn_q.weight")) write_pattern(f, QD, E, 6);
        else if (!strcmp(nm, "blk.0.attn_k.weight")) write_pattern(f, KD, E, 7);
        else if (!strcmp(nm, "blk.0.attn_v.weight")) write_pattern(f, KD, E, 8);
        else if (!strcmp(nm, "blk.0.attn_output.weight")) write_pattern(f, E, QD, 9);
        else if (!strcmp(nm, "blk.0.ffn_gate.weight")) write_pattern(f, F, E, 12);
        else if (!strcmp(nm, "blk.0.ffn_up.weight")) write_pattern(f, F, E, 13);
        else if (!strcmp(nm, "blk.0.ffn_down.weight")) write_pattern(f, E, F, 14);
        else write_vec(f, (int)(t[i].bytes / 4), 0.0f);
    }
    fclose(f);
}

static double cosine(const float *a, const float *b, size_t n, double *maxd) {
    double dot = 0, na = 0, nb = 0, md = 0;
    for (size_t i = 0; i < n; i++) {
        dot += (double)a[i] * b[i];
        na += (double)a[i] * a[i];
        nb += (double)b[i] * b[i];
        double d = fabs((double)a[i] - b[i]);
        if (d > md) md = d;
    }
    if (maxd) *maxd = md;
    return (na > 0 && nb > 0) ? dot / sqrt(na * nb) : 0.0;
}

static void check_no_gate(QwModel *m) {
    QwHparams *hp = &m->hp;
    const int H = hp->n_head, KVH = hp->n_head_kv, D = hp->head_dim;
    const int n = H * D;
    float *q = calloc((size_t)n, 4);
    float *qg = calloc((size_t)2 * n, 4);
    float *kk = calloc((size_t)KVH * D, 4), *vv = calloc((size_t)KVH * D, 4);
    float *on = calloc((size_t)n, 4), *og = calloc((size_t)n, 4);
    for (int i = 0; i < n; i++) {
        float v = 0.05f * (float)(((i * 7) % 11) - 5) + 0.01f;
        q[i] = v; qg[i] = v;
    }
    for (int i = 0; i < KVH * D; i++) {
        kk[i] = 0.03f * (float)(((i * 3) % 7) - 3);
        vv[i] = 1.0f + 0.01f * (float)(i % 13);
    }
    QwState *s1 = qw_state_new(m, 2), *s2 = qw_state_new(m, 2);
    hp->output_gate_type = QW_GATE_NONE;
    qw_attn_decode(m, s1, 0, 0, q, kk, vv, on);
    hp->output_gate_type = QW_GATE_SIGMOID;   // zero gate -> sigmoid(0)=0.5
    qw_attn_decode(m, s2, 0, 0, qg, kk, vv, og);
    hp->output_gate_type = QW_GATE_NONE;
    double maxv = 0, maxerr = 0;
    for (int i = 0; i < n; i++) {
        if (fabsf(on[i]) > maxv) maxv = fabsf(on[i]);
        double e = fabs((double)og[i] - 0.5 * (double)on[i]);
        if (e > maxerr) maxerr = e;
    }
    check(maxv > 1e-4 && maxerr < 1e-5, "no-gate attention is identity (sigmoid(0) scale check)");
    free(q); free(qg); free(kk); free(vv); free(on); free(og);
    qw_state_free(s1, m); qw_state_free(s2, m);
}

static void check_forward(QwModel *m) {
    const int E = m->hp.n_embd, L = m->hp.n_layer;
    const int toks[] = { 1, 2, 3, 2 };
    const int B = (int)(sizeof toks / sizeof toks[0]);
    QwState *sa = qw_state_new(m, 16), *sb = qw_state_new(m, 16);
    float *ha = calloc((size_t)B * E, 4), *hb = calloc((size_t)B * E, 4);
    for (int j = 0; j < B; j++)
        qw_forward_cpu_part(m, sa, toks[j], j, ha + (size_t)j * E, L);
    qw_forward_cpu_part_batch(m, sb, toks, B, 0, hb, L);
    double md = 0, cs = cosine(ha, hb, (size_t)B * E, &md);
    check(cs > 0.99999 && md < 1e-3, "batched prefill matches token-by-token CPU hidden states");

    // Snapshot round-trip: a fresh state restored from layer bytes gives the
    // same next-token logits as the state it was copied from.
    size_t rec = 0, kv = 0;
    size_t tot = qw_state_layer_bytes(m, 0, 16, &rec, &kv);
    check(rec == 0 && kv > 0 && tot == kv, "dense layer snapshot has KV bytes and zero recurrent bytes");
    unsigned char *buf = malloc(kv ? kv : 1), *rbuf = malloc(rec ? rec : 1);
    qw_state_copy_out(sa, m, 0, 16, rbuf, buf);
    QwState *sc = qw_state_new(m, 16);
    qw_state_copy_in(sc, m, 0, 16, rbuf, buf);
    // qf_gemv_f32 writes the padded row count (output.Mp), not just n_vocab.
    size_t lrow = (size_t)m->output.Mp;
    float *la = calloc(lrow, 4), *lc = calloc(lrow, 4);
    qw_forward(m, sa, 4, B, la);
    qw_forward(m, sc, 4, B, lc);
    double lmd = 0;
    cosine(la, lc, lrow, &lmd);
    check(lmd == 0.0, "snapshot restore reproduces next-token logits");

    // A dense model has no recurrent state; reset must be safe and a repeated
    // step must keep producing identical finite logits.
    float *ld = calloc(lrow, 4);
    qw_state_reset(sa, m);
    qw_forward(m, sa, 4, B, ld);
    double dmd = 0;
    cosine(la, ld, lrow, &dmd);
    int fin = 1;
    for (size_t i = 0; i < lrow; i++)
        if (!isfinite(la[i]) || !isfinite(ld[i])) fin = 0;
    check(dmd == 0.0 && fin, "state reset is safe and dense logits stay finite/deterministic");
    free(buf); free(rbuf); free(ha); free(hb); free(la); free(lc); free(ld);
    qw_state_free(sa, m); qw_state_free(sb, m); qw_state_free(sc, m);
}

static void check_gpu_forward(QwModel *m, QwGpu *g) {
    const int E = m->hp.n_embd, L = m->hp.n_layer, V = m->hp.n_vocab;
    const int toks[] = { 1, 2, 3, 2 };
    const int B = (int)(sizeof toks / sizeof toks[0]);
    const size_t lrow = (size_t)m->output.Mp;
    QwGpuState *gs = qw_gpu_state_new(m, g, 64);
    check(gs != NULL, "GPU state allocates for dense qwen3 compact Q");
    if (!gs) return;

    // CPU reference for the same prefix + next token.
    QwState *ref = qw_state_new(m, 64);
    float *h = calloc((size_t)B * E, 4);
    float *lr = calloc(lrow, 4), *ld = calloc(lrow, 4), *lb = calloc(lrow, 4);
    for (int j = 0; j < B; j++)
        qw_forward_cpu_part(m, ref, toks[j], j, h + (size_t)j * E, L);
    qw_forward(m, ref, 4, B, lr);

    // Token-by-token GPU decode (gate_type=2 q8 KV path), then the next
    // token's logits compared against the CPU reference above.
    for (int j = 0; j < B; j++)
        qw_forward_gpu(m, NULL, g, gs, toks[j], j, lb);
    qw_forward_gpu(m, NULL, g, gs, 4, B, ld);
    double dmd = 0, dcs = cosine(ld, lr, V, &dmd);
    printf("    decode: cos=%.8f maxdiff=%.4f\n", dcs, dmd);
    check(dcs > 0.9999 && dmd < 0.1, "GPU token-by-token decode matches CPU logits");

    // Batched GPU prefill of the same prefix, then decode the next token.
    qw_gpu_state_reset(gs, m);
    qw_forward_gpu_prefill_batch(m, NULL, g, gs, toks, B, 0);
    qw_forward_gpu(m, NULL, g, gs, 4, B, lb);
    double bmd = 0, bcs = cosine(lb, lr, V, &bmd);
    printf("    prefill: cos=%.8f maxdiff=%.4f\n", bcs, bmd);
    check(bcs > 0.9999 && bmd < 0.1, "GPU batched prefill matches CPU logits");
    double xmd = 0, xcs = cosine(ld, lb, V, &xmd);
    printf("    decode-vs-prefill: cos=%.8f maxdiff=%.4f\n", xcs, xmd);
    check(xmd < 0.2, "GPU batched prefill matches token-by-token GPU decode");

    free(h); free(lr); free(ld); free(lb);
    qw_state_free(ref, m);
    qw_gpu_state_free(gs);
}

int main(void) {
    char path[512];
    make_fixture_opts(path, sizeof path, 0);
    if (!kl_file_readable(path)) { printf("FAIL fixture create\n"); return 1; }
    QwModel m;
    if (qw_load(&m, path)) { printf("FAIL qw_load dense qwen3\n"); kl_file_remove(path, NULL, 0); return 1; }
    QwHparams *hp = &m.hp;
    check(hp->has_gdn == 0 && hp->output_gate_type == QW_GATE_NONE,
          "dense qwen3 has no GDN and identity gate activation");
    check(hp->n_rot == hp->head_dim, "missing rope.dimension_count falls back to head_dim");
    check(hp->n_layer == 1 && m.layers[0].is_recr == 0, "all layers are full attention");
    check(m.layers[0].wq.M == hp->n_head * hp->head_dim &&
          m.layers[0].wq.K == hp->n_embd, "attn_q loaded compact H*D rows");
    check(m.layers[0].wq.raw_il == NULL && m.layers[0].wq.f32_il == NULL,
          "compact attn_q has no interleaved gate copy");
    check(m.has_output && qw_head_matrix(&m) == &m.output, "untied output head is used");

    KeplerConfig kc; kc_defaults(&kc); kc.ctx = 64;
    KcPlan pl;
    int prc = kc_plan_meta(path, &kc, &pl);
    check(prc == 0 && pl.supported && !pl.cpu_only && !strcmp(pl.arch, "qwen3") &&
          pl.n_layer_full == 1 && pl.n_layer_recr == 0 && pl.state_bytes == 0,
          "planner accepts dense qwen3 as GPU-capable all-attention");
    // Dense qwen3 defaults to f16 KV (28 full-attention layers amplify q8
    // per-row scales); an explicit q8 config stays opt-in and halves the KV.
    KeplerConfig kq8 = kc;
    kq8.kv_explicit = 1;
    KcPlan pl8;
    int pr8 = kc_plan_meta(path, &kq8, &pl8);
    check(!strcmp(pl.kv_k, "f16") && !strcmp(pl.kv_v, "f16") &&
          pr8 == 0 && !strcmp(pl8.kv_k, "q8_0") && !strcmp(pl8.kv_v, "q8_0") &&
          pl8.kv_bytes * 16 < pl.kv_bytes * 10,
          "planner defaults dense qwen3 KV to f16 and honors explicit q8");

    // gate_type 2 (compact Q, no output gate) is wired through the GPU
    // attention kernels; when a driver is present upload must succeed.
    if (gpu_init() == 0) {
        QwGpu *g = qw_gpu_new(&m, 64);
        check(g != NULL, "GPU upload accepts dense qwen3 compact Q");
        if (g) {
            check_gpu_forward(&m, g);
            qw_gpu_free(g);
        }
    }

    check_no_gate(&m);
    check_forward(&m);
    qw_free(&m);
    kl_file_remove(path, NULL, 0);

    char lpath[512];
    make_fixture_opts(lpath, sizeof lpath, 1);
    if (!kl_file_readable(lpath)) { printf("FAIL llama fixture create\n"); return 1; }
    QwModel lm;
    if (qw_load(&lm, lpath)) {
        printf("FAIL qw_load dense llama\n");
        kl_file_remove(lpath, NULL, 0);
        return 1;
    }
    QwHparams *lhp = &lm.hp;
    check(lhp->has_gdn == 0 && lhp->output_gate_type == QW_GATE_NONE,
          "dense llama has no GDN and identity gate activation");
    check(lhp->head_dim == lhp->n_embd / lhp->n_head &&
          lhp->n_rot == lhp->head_dim,
          "llama defaults missing key_length to n_embd/n_head and rope dim to head_dim");
    check(lm.layers[0].q_norm == NULL && lm.layers[0].k_norm == NULL,
          "optional llama q/k norm tensors may be omitted");
    check(lm.layers[0].is_recr == 0 &&
          lm.layers[0].wq.M == lhp->n_head * lhp->head_dim &&
          lm.layers[0].wq.K == lhp->n_embd,
          "llama loads compact full-attention layer");
    KeplerConfig kl; kc_defaults(&kl); kl.ctx = 64;
    KcPlan lpl;
    int lrc = kc_plan_meta(lpath, &kl, &lpl);
    check(lrc == 0 && lpl.supported && lpl.cpu_only &&
          !strcmp(lpl.arch, "llama") && lpl.n_layer_full == 1 &&
          lpl.n_layer_recr == 0 && lpl.state_bytes == 0 &&
          !strcmp(lpl.kv_k, "f16") && !strcmp(lpl.kv_v, "f16"),
          "planner accepts llama as CPU-only all-attention with f16 KV");
    check_no_gate(&lm);
    check_forward(&lm);
    qw_free(&lm);
    kl_file_remove(lpath, NULL, 0);
    printf("%s\n", fails ? "FAILURES" : "dense qwen3 + llama CPU + loader OK");
    return fails ? 1 : 0;
}
