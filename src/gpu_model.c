// gpu_model.c — upload weights and scratch buffers for the resident forward.
#include "gpu_model.h"
#include "gpu_ops.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

static int up(GpuTensor *g, const QTensor *t, const char *name) {
    if (gpu_upload(g, t)) {
        fprintf(stderr, "upload %s: %s\n", name, gpu_last_error());
        return -1;
    }
    return 0;
}

static int upf(unsigned long long *dst, const float *src, size_t n, const char *name) {
    if (gpu_ops_alloc(n * 4, dst)) { fprintf(stderr, "alloc %s: %s\n", name, gpu_last_error()); return -1; }
    if (getenv("KLLM_DBG_UP")) fprintf(stderr, "[up] %-12s n=%zu dst=%llx src=%p\n", name, n, *dst, (void*)src);
    if (gpu_mem_h2d(*dst, src, n * 4)) { fprintf(stderr, "h2d %s: %s\n", name, gpu_last_error()); return -1; }
    return 0;
}

// Upload a small matrix that the kernels consume as plain fp32. GGUF may store
// it quantized (ssm_alpha/ssm_beta are Q8_0 in some 2B files), so dequantize
// on the host when there is no f32 side buffer.
static int upf_tensor(unsigned long long *dst, const QTensor *t, const char *name) {
    size_t n = (size_t)t->M * t->K;
    if (t->fmt == QF_F32 && t->f32) return upf(dst, t->f32, n, name);
    float *buf = malloc(n * 4);
    float *row = malloc((size_t)t->K * 4);
    if (!buf || !row) { free(buf); free(row); return -1; }
    for (int r = 0; r < t->M; r++) {
        qf_row_f32(t, r, row);
        memcpy(buf + (size_t)r * t->K, row, (size_t)t->K * 4);
    }
    int rc = upf(dst, buf, n, name);
    free(buf); free(row);
    return rc;
}

// Fused ssm_beta_alpha stores rows as [beta0, alpha0, beta1, alpha1, ...],
// i.e. row 2r is beta and 2r+1 is alpha (CPU forward reads ba[2*hh]=beta).
// The GDN kernel wants two separate contiguous [R][K] matrices, so split the
// interleaved rows here (works for both the quantized v64 layout and the
// f32 fallback built in model.c).
static int upf_ba_split(unsigned long long *da, unsigned long long *db,
                        const QTensor *t, int n_group, const char *name) {
    int VH = t->M / 2, K = t->K;
    if (VH * 2 != t->M || VH <= 0 || K <= 0) return -1;
    int rep = (n_group > 0 && VH % n_group == 0) ? VH / n_group : 1;
    float *alpha = malloc((size_t)VH * K * 4);
    float *beta  = malloc((size_t)VH * K * 4);
    float *row   = malloc((size_t)K * 4);
    if (!alpha || !beta || !row) { free(alpha); free(beta); free(row); return -1; }
    for (int j = 0; j < VH / rep; j++) {
        int base = j * 2 * rep;
        for (int r = 0; r < rep; r++) {
            int v = j * rep + r;
            qf_row_f32(t, base + r, row);
            memcpy(beta + (size_t)v * K, row, (size_t)K * 4);
            qf_row_f32(t, base + rep + r, row);
            memcpy(alpha + (size_t)v * K, row, (size_t)K * 4);
        }
    }
    int rc = upf(da, alpha, (size_t)VH * K, name) ||
             upf(db, beta, (size_t)VH * K, name);
    free(alpha); free(beta); free(row);
    return rc;
}


// The launch config per weight shape is a table (include/launch_plan.h); see
// that file for why it is not measured at load time on this card.
static void install_launch_plan(void) {
    gpu_clear_shapes();
    int n = gpu_apply_launch_plan();
    if (getenv("KLLM_DBG_CFG")) fprintf(stderr, "[cfg] launch plan: %d shape(s)\n", n);
}

QwGpu *qw_gpu_new(QwModel *m, int max_t) { return qw_gpu_new_layers(m, max_t, 0); }

static QwGpu *qw_gpu_new_impl(QwModel *m, int max_t, int il0, int core_mode,
                              const unsigned char *ffn_gpu);

// ---- exact VRAM accounting ------------------------------------------------
//
// The config planner works from GGUF file bytes, but the GPU does not hold the
// file layout: quantised tensors are repacked (Q6_K expands to one byte per
// weight, Q4_K/Q5_K get a packed scale+min word per block, every row is
// padded to QF_PAD). On a 2 GB card that difference is several whole layers,
// so the split has to be planned from the same numbers gpu_upload() actually
// asks cuMemAlloc for. These two helpers mirror gpu_upload()/qw_gpu_new_layers()
// and must be kept in sync with them.

// Batched prefill runs one attention block per query row, so the score stage
// needs a row per row. Cap the whole scratch at 8 MB and remember how many rows
// fit; longer prompts are decoded in groups of this size.
static int attn_ng(int nhead, int max_t) {
    size_t spb = (size_t)nhead * (size_t)(max_t > 0 ? max_t : 1) * 4;
    int ng = (int)((8u << 20) / (spb ? spb : 1));
    if (ng < 1) ng = 1;
    if (ng > 64) ng = 64;
    return ng;
}

static void gpu_kv_types(const QwHparams *h, int *kk, int *vv) {
    const char *ev;
    int k = (ev = getenv("KLLM_KV_K")) ? atoi(ev) : 1;
    int v = (ev = getenv("KLLM_KV_V")) ? atoi(ev) : 1;
    if (k != 0) k = 1;                   // K is never quantized below q8
    if (v < 0 || v > 2) v = 1;
    if (k == 0) v = 0;                   // f16 K only pairs with f16 V
    else if (v == 0) v = 1;
    // q4 V kernel maps one warp to one 32-value block; only hd=256.
    if (v == 2 && (h->head_dim != 256 || h->head_dim % 32)) v = 1;
    *kk = k; *vv = v;
}

static size_t qt_gpu_bytes(const QTensor *t) {
    if (!t || t->M <= 0 || t->K <= 0) return 0;
    if (t->fmt == QF_F32) return (size_t)t->Mp * t->K * 4;
    size_t nb = (size_t)t->nb;
    size_t sc = (size_t)t->Mp * nb * (t->mn ? 4 : 2);
    size_t qb = (t->fmt == QF_Q4 || t->fmt == QF_Q4K)
              ? (size_t)t->Mp * nb * 16 : (size_t)t->Mp * t->K;
    return sc + qb;
}

// Bytes after KLLM_HEAD_Q4: QF_Q4 has one fp16 scale and 16 packed bytes per 32.
static size_t qt_q4_bytes(const QTensor *t) {
    if (!t || t->M <= 0 || t->K <= 0) return 0;
    size_t Mp = (size_t)((t->M + QF_PAD - 1) / QF_PAD * QF_PAD);
    size_t nb = (size_t)(t->K / 32);
    return Mp * nb * (2 + 16);
}

// Experimental per-tensor byte diet. KLLM_DIET_Q4 is a comma-separated list
// of tensor classes to requantise into Q4_0 on the GPU only (the CPU copy and
// CPU fallback keep their original format): ffn_gate, ffn_up, ffn_down,
// attn_qkv, attn_gate, ssm_out. Used to measure the speed/quality trade-off of
// individual matrices; the default is empty.
static int diet_q4(const char *name) {
    const char *e = getenv("KLLM_DIET_Q4");
    if (!e || !*e) return 0;
    size_t n = strlen(name);
    for (const char *p = e; *p; ) {
        const char *q = strchr(p, ',');
        size_t len = q ? (size_t)(q - p) : strlen(p);
        if (len == n && !strncmp(p, name, n)) return 1;
        if (!q) break;
        p = q + 1;
    }
    return 0;
}

static size_t qt_plan_bytes(const QTensor *t, const char *name) {
    if (t && t->fmt != QF_F32 && diet_q4(name)) return qt_q4_bytes(t);
    return qt_gpu_bytes(t);
}

static int up_maybe_q4(GpuTensor *dst, QTensor *src, const char *name) {
    if (!diet_q4(name) || src->fmt == QF_F32) return up(dst, src, name);
    QTensor q4;
    if (qf_requant_q4(&q4, src)) return 1;
    int rc = up(dst, &q4, name);
    if (!rc) fprintf(stderr, "[diet] %s %s -> Q4_0\n", name, qf_name(src->fmt));
    qf_free(&q4);
    return rc;
}

size_t qw_gpu_layer_ffn_bytes(const QwModel *m, int il, int max_t) {
    if (!m || il < 0 || il >= m->hp.n_layer) return 0;
    const QwLayer *L = &m->layers[il];
    return qt_plan_bytes(&L->w_ffn_gate, "ffn_gate") +
           qt_plan_bytes(&L->w_ffn_up, "ffn_up") +
           qt_plan_bytes(&L->w_ffn_down, "ffn_down");
}

size_t qw_gpu_layer_core_bytes(const QwModel *m, int il, int max_t) {
    return qw_gpu_layer_bytes(m, il, max_t) - qw_gpu_layer_ffn_bytes(m, il, max_t);
}

size_t qw_gpu_layer_bytes(const QwModel *m, int il, int max_t) {
    if (!m || il < 0 || il >= m->hp.n_layer) return 0;
    const QwHparams *h = &m->hp;
    const QwLayer *L = &m->layers[il];
    const int E = h->n_embd;
    const int KD = h->ssm_d_state, VH = h->ssm_dt_rank;
    const int CD = KD * h->ssm_n_group * 2 + h->ssm_d_inner;
    size_t b = 0;
    b += qw_gpu_layer_ffn_bytes(m, il, max_t);
    b += (size_t)E * 4 * 2;                    // attn_norm + post_norm
    if (L->is_recr) {
        b += qt_plan_bytes(&L->wqkv, "attn_qkv") +
             qt_plan_bytes(&L->wgate, "attn_gate") +
             qt_plan_bytes(&L->w_ssm_out, "ssm_out");
        b += (size_t)VH * KD * KD * 4;         // delta-net state
        b += (size_t)(h->ssm_conv_kernel - 1) * CD * 4;
        b += (size_t)KD * 4;                   // ssm_norm
        b += (size_t)h->ssm_conv_kernel * CD * 4;
        b += (size_t)VH * 4 * 2;               // ssm_dt, ssm_a
        b += (size_t)L->w_ba.M * L->w_ba.K * 4; // alpha + beta, split
    } else {
        b += qt_gpu_bytes(&L->wq) + qt_gpu_bytes(&L->wk) +
             qt_gpu_bytes(&L->wv) + qt_gpu_bytes(&L->wo);
        b += (size_t)h->head_dim * 4 * 2;      // q_norm, k_norm
        int kk, vv; gpu_kv_types(h, &kk, &vv);
        size_t row = (size_t)max_t * h->n_head_kv * h->head_dim;
        size_t kb = kk == 0 ? row * 2 : row;
        size_t vb = vv == 0 ? row * 2 : vv == 1 ? row : (row + 1) / 2;
        size_t sbytes = (size_t)max_t * h->n_head_kv * 4;
        size_t vsbytes = sbytes * (vv == 2 ? (size_t)(h->head_dim / 32) : 1);
        int nch = (max_t + 127) / 128;
        size_t pbytes = (size_t)nch * h->n_head * h->head_dim * 4;
        size_t mbytes = (size_t)nch * h->n_head * 2 * 4;
        b += kb + vb;
        if (kk) b += sbytes + pbytes + mbytes;
        if (vv) b += vsbytes;
    }
    return b;
}

size_t qw_gpu_shared_bytes(const QwModel *m, int max_t) {
    if (!m) return 0;
    const QwHparams *h = &m->hp;
    const int E = h->n_embd, F = h->n_ff;
    const int KD = h->ssm_d_state, VH = h->ssm_dt_rank;
    const int CD = KD * h->ssm_n_group * 2 + h->ssm_d_inner;
    const int VEC = E > h->ssm_d_inner ? E : h->ssm_d_inner;
    size_t b = 0;
    const char *hq4 = getenv("KLLM_HEAD_Q4");
    // Only the matrix that acts as the LM head is uploaded. For a tied model
    // that is token_embd; for an untied one it is output.weight, and the
    // embedding row still comes from the host, so token_embd is never needed
    // on the GPU.
    if (m->has_output) b += qt_gpu_bytes(&m->output);
    else b += (hq4 && atoi(hq4)) ? qt_q4_bytes(&m->tok_embd)
                                 : qt_gpu_bytes(&m->tok_embd);
    b += (size_t)E * 4;                        // output_norm
    b += (size_t)max_t * h->n_rot * 4;         // rope
    b += 4;                                    // pos
    b += (size_t)attn_ng(h->n_head, max_t) * h->n_head * max_t * 4; // scores
    b += (size_t)(E + E + E + CD + CD + h->ssm_d_inner + VEC + F + F + VH + VH +
                  2 * h->n_head_kv * h->head_dim + h->n_vocab) * 4; // per-token scratch
    b += 8;                                    // argmax pair
    // gpu_alloc_xy(max_k, max_m): largest K and Mlog among resident tensors.
    size_t mk = (size_t)(F > E ? F : E), mm = (size_t)h->n_vocab;
    b += (mk + mm) * 4;
    return b;
}

QwGpu *qw_gpu_new_layers(QwModel *m, int max_t, int il0) {
    return qw_gpu_new_impl(m, max_t, il0, 0, NULL);
}

QwGpu *qw_gpu_new_core(QwModel *m, int max_t, const unsigned char *ffn_gpu) {
    return qw_gpu_new_impl(m, max_t, 0, 1, ffn_gpu);
}

static QwGpu *qw_gpu_new_impl(QwModel *m, int max_t, int il0, int core_mode,
                              const unsigned char *ffn_gpu) {
    QwGpu *g = calloc(1, sizeof *g);
    if (!g) return NULL;
    const QwHparams *h = &m->hp;
    const int E = h->n_embd, F = h->n_ff;
    const int KD = h->ssm_d_state, VH = h->ssm_dt_rank;
    const int KEYD = KD * h->ssm_n_group;
    const int CD = KD * h->ssm_n_group * 2 + h->ssm_d_inner;
    g->n_layer = h->n_layer;
    if (il0 < 0) il0 = 0;
    if (il0 > h->n_layer) il0 = h->n_layer;
    g->il0 = il0;
    g->core_mode = core_mode;
    g->ffn_all = 1;
    g->max_t = max_t;
    g->max_m = g->max_k = 0;
    // KV formats come from the config through the environment (0=f16, 1=q8, 2=q4).
    int kk, vv; gpu_kv_types(h, &kk, &vv);
    if (vv == 2)
        fprintf(stderr, "[kv] warning: kv_v=q4_0 is real 4-bit (SNR ~19.7 dB on "
                        "this model's V); quality degrades, especially on small "
                        "models. Use kv_v=q8_0 unless memory forces q4.\n");
    g->kv_ktype = kk; g->kv_vtype = vv;
    // 128 keys per split-K block: 4 KB of shared memory, so 8 blocks fit per SM
    // (16 KB limited occupancy to 3 and was 2.3x slower).
    g->kv_chunk = 128;
    g->kv_nchunk = (max_t + g->kv_chunk - 1) / g->kv_chunk;

    if (gpu_ops_init()) { fprintf(stderr, "gpu_ops_init: %s\n", gpu_last_error()); goto fail; }
    if (getenv("KLLM_DBG_MEM")) {
        unsigned long long fr = 0, tot = 0; gpu_mem_info(&fr, &tot);
        fprintf(stderr, "[mem] after ops init: free %llu MB\n", fr >> 20);
    }

    // Opt-in byte diet for the tied LM head. The embedding row itself is read
    // from the host (`qw_embed_row`), so this GPU tensor is only ever streamed
    // as the head: a Q4_0 copy halves its bytes and frees ~143 MB of VRAM at
    // the cost of a small logit error (measured in docs/state.md).
    //
    // An untied model uses output.weight as the head and still reads embedding
    // rows from the host, so its token_embd is never uploaded at all.
    const char *hq4 = getenv("KLLM_HEAD_Q4");
    if (!m->has_output) {
        if (hq4 && atoi(hq4)) {
            QTensor q4;
            if (qf_requant_q4(&q4, &m->tok_embd)) {
                fprintf(stderr, "requant LM head: out of memory\n");
                goto fail;
            }
            int rc = up(&g->tok_embd, &q4, "LM head->Q4");
            qf_free(&q4);
            if (rc) goto fail;
            fprintf(stderr, "[diet] tied LM head requantised %s -> Q4_0\n",
                    qf_name(m->tok_embd.fmt));
        } else if (up(&g->tok_embd, &m->tok_embd, "token_embd")) goto fail;
        if (g->tok_embd.Mlog > g->max_m) g->max_m = g->tok_embd.Mlog;
        if (g->tok_embd.K > g->max_k) g->max_k = g->tok_embd.K;
        if (getenv("KLLM_DBG_MEM")) {
            unsigned long long fr = 0, tot = 0; gpu_mem_info(&fr, &tot);
            fprintf(stderr, "[mem] after tok_embd: free %llu MB\n", fr >> 20);
        }
    }
    if (m->has_output) {
        if (up(&g->out_head, &m->output, "output")) goto fail;
        g->has_output = 1;
        if (g->out_head.Mlog > g->max_m) g->max_m = g->out_head.Mlog;
        if (g->out_head.K > g->max_k) g->max_k = g->out_head.K;
    }
    if (upf(&g->d_output_norm, m->output_norm, E, "output_norm")) goto fail;

    // RoPE cos/sin table, one row per position
    {
        size_t n = (size_t)max_t * h->n_rot;
        float *tab = malloc(n * 4);
        int half = h->n_rot / 2;
        for (int t = 0; t < max_t; t++)
            for (int i = 0; i < half; i++) {
                float th = powf(h->freq_base, -2.0f * i / h->n_rot);
                tab[(size_t)t * h->n_rot + i] = cosf(t * th);
                tab[(size_t)t * h->n_rot + half + i] = sinf(t * th);
            }
        int bad = gpu_ops_alloc(n * 4, &g->d_rope);
        if (!bad) bad = gpu_mem_h2d(g->d_rope, tab, n * 4);
        free(tab);
        if (bad) { fprintf(stderr, "rope table: %s\n", gpu_last_error()); goto fail; }
    }
    if (gpu_ops_alloc(4, &g->d_pos)) {
        fprintf(stderr, "pos scalar: %s\n", gpu_last_error()); goto fail;
    }
    // f16 decode still materialises one score row per query head; the q8
    // decode keeps its running stats in registers. Batched prefill needs one
    // row per query token, so size for attn_ng of them.
    g->attn_ng = attn_ng(h->n_head, max_t);
    if (gpu_ops_alloc((size_t)g->attn_ng * (size_t)h->n_head * (size_t)max_t * 4, &g->d_scores)) {
        fprintf(stderr, "score scratch: %s\n", gpu_last_error()); goto fail;
    }

    for (int il = core_mode ? 0 : il0; il < h->n_layer; il++) {
        QwLayer *L = &m->layers[il];
        QwGpuLayer *G = &g->layers[il];
        int want_ffn = core_mode ? (ffn_gpu && ffn_gpu[il]) : 1;
        if (want_ffn) {
            GpuTensor *mats[] = { &G->w_ffn_gate, &G->w_ffn_up, &G->w_ffn_down };
            QTensor *src[] = { &L->w_ffn_gate, &L->w_ffn_up, &L->w_ffn_down };
            const char *names[] = { "ffn_gate", "ffn_up", "ffn_down" };
            for (int i = 0; i < 3; i++) {
                if (up_maybe_q4(mats[i], src[i], names[i])) goto fail;
                if (mats[i]->Mlog > g->max_m) g->max_m = mats[i]->Mlog;
                if (mats[i]->K > g->max_k) g->max_k = mats[i]->K;
            }
            G->ffn_ready = 1;
        } else {
            g->ffn_all = 0;
        }
        if (upf(&G->d_attn_norm, L->attn_norm, E, "attn_norm") ||
            upf(&G->d_post_norm, L->post_attention_norm, E, "post_norm")) goto fail;

        if (L->is_recr) {
            if (up_maybe_q4(&G->wqkv, &L->wqkv, "attn_qkv") ||
                up_maybe_q4(&G->wgate, &L->wgate, "attn_gate") ||
                up_maybe_q4(&G->w_ssm_out, &L->w_ssm_out, "ssm_out")) goto fail;
            GpuTensor *mm[] = { &G->wqkv, &G->wgate, &G->w_ssm_out };
            for (int i = 0; i < 3; i++) {
                if (mm[i]->Mlog > g->max_m) g->max_m = mm[i]->Mlog;
                if (mm[i]->K > g->max_k) g->max_k = mm[i]->K;
            }
            size_t sbytes = (size_t)VH * KD * KD * 4;
            float *zero = calloc(1, sbytes);
            int bad = gpu_ops_alloc(sbytes, (unsigned long long*)&g->gdn_state[il]);
            if (!bad) bad = gpu_mem_h2d((unsigned long long)(uintptr_t)g->gdn_state[il], zero, sbytes);
            free(zero);
            if (bad) { fprintf(stderr, "gdn state %d: %s\n", il, gpu_last_error()); goto fail; }

            size_t cbytes = (size_t)(h->ssm_conv_kernel - 1) * CD * 4;
            float *czero = calloc(1, cbytes);
            int cbad = gpu_ops_alloc(cbytes, &G->d_conv_state);
            if (!cbad) cbad = gpu_mem_h2d(G->d_conv_state, czero, cbytes);
            free(czero);
            if (cbad) { fprintf(stderr, "conv state %d: %s\n", il, gpu_last_error()); goto fail; }

            if (upf(&G->d_ssm_norm, L->ssm_norm, KD, "ssm_norm") ||
                upf(&G->d_conv1d, L->conv1d, (size_t)h->ssm_conv_kernel * CD, "conv1d") ||
                upf(&G->d_dt, L->ssm_dt, VH, "ssm_dt") ||
                upf(&G->d_ssm_a, L->ssm_a, VH, "ssm_a") ||
                upf_ba_split(&G->d_w_alpha, &G->d_w_beta, &L->w_ba,
                             h->ssm_n_group, "w_ba")) goto fail;
        } else {
            // For dense (F32) exports wq.f32_il holds the interleaved GGUF
            // order, which is what the attention kernels expect.
            if (up(&G->wq, &L->wq, "attn_q") || up(&G->wk, &L->wk, "attn_k") ||
                up(&G->wv, &L->wv, "attn_v") || up(&G->wo, &L->wo, "attn_output")) goto fail;
            GpuTensor *mm[] = { &G->wq, &G->wk, &G->wv, &G->wo };
            for (int i = 0; i < 4; i++) {
                if (mm[i]->Mlog > g->max_m) g->max_m = mm[i]->Mlog;
                if (mm[i]->K > g->max_k) g->max_k = mm[i]->K;
            }
            if (upf(&G->d_q_norm, L->q_norm, h->head_dim, "q_norm") ||
                upf(&G->d_k_norm, L->k_norm, h->head_dim, "k_norm")) goto fail;
            size_t row = (size_t)max_t * h->n_head_kv * h->head_dim;
            size_t kb = kk == 0 ? row * 2 : row;
            size_t vb = vv == 0 ? row * 2 : vv == 1 ? row : (row + 1) / 2;
            size_t sbytes = (size_t)max_t * h->n_head_kv * 4;
            size_t vsbytes = sbytes * (vv == 2 ? (size_t)(h->head_dim / 32) : 1);
            size_t pbytes = (size_t)g->kv_nchunk * h->n_head * h->head_dim * 4;
            size_t mbytes = (size_t)g->kv_nchunk * h->n_head * 2 * 4;
            if (gpu_ops_alloc(kb, &g->d_kcache[il]) || gpu_ops_alloc(vb, &g->d_vcache[il]) ||
                (kk != 0 && gpu_ops_alloc(sbytes, &g->d_kscale[il])) ||
                (vv != 0 && gpu_ops_alloc(vsbytes, &g->d_vscale[il])) ||
                (kk != 0 && gpu_ops_alloc(pbytes, &g->d_apart[il])) ||
                (kk != 0 && gpu_ops_alloc(mbytes, &g->d_aml[il]))) {
                fprintf(stderr, "kv cache %d: %s\n", il, gpu_last_error()); goto fail;
            }
        }
        G->ready = 1;
    }

    // per-token scratch
    struct { unsigned long long *p; size_t n; const char *name; } bufs[] = {
        { &g->d_x, E, "x" }, { &g->d_xn, E, "xn" }, { &g->d_attn, E, "attn" },
        { &g->d_qkv_raw, CD, "qkv_raw" }, { &g->d_qkv, CD, "qkv" },
        { &g->d_z, h->ssm_d_inner, "z" },
        // The GDN path writes one vector per value head (ssm_dt_rank * d_state
        // = ssm_d_inner), the attention path one per query head (n_embd). On
        // 4B these differ (4096 vs 2560); KEYD only covers the grouped q/k.
        { &g->d_out, h->n_embd > h->ssm_d_inner ? h->n_embd : h->ssm_d_inner, "out" },
        { &g->d_k, (size_t)h->n_head_kv * h->head_dim, "k" },
        { &g->d_v, (size_t)h->n_head_kv * h->head_dim, "v" },
        { &g->d_fg, F, "fg" }, { &g->d_fu, F, "fu" },
        { &g->d_decay, VH, "decay" }, { &g->d_bt, VH, "bt" },
        { &g->d_logits, (size_t)h->n_vocab, "logits" },
    };
    for (size_t i = 0; i < sizeof bufs / sizeof bufs[0]; i++)
        if (gpu_ops_alloc(bufs[i].n * 4, bufs[i].p)) {
            fprintf(stderr, "alloc %s: %s\n", bufs[i].name, gpu_last_error()); goto fail;
        }
    if (gpu_ops_alloc(4, &g->d_arg_val) || gpu_ops_alloc(4, &g->d_arg_idx)) {
        fprintf(stderr, "alloc argmax: %s\n", gpu_last_error()); goto fail;
    }

    if (gpu_alloc_xy(g->max_k, g->max_m)) {
        fprintf(stderr, "gpu_alloc_xy(%d,%d): %s\n", g->max_k, g->max_m, gpu_last_error());
        goto fail;
    }

    // Per-shape launch configs from include/launch_plan.h. Skipped with
    // KLLM_CFG_SHAPE=off (per-format defaults only).
    g->full_ready = 1;
    {
        const char *off = getenv("KLLM_CFG_SHAPE");
        if (!off || strcmp(off, "off")) install_launch_plan();
    }
    return g;
fail:
    qw_gpu_free(g);
    return NULL;
}

// Zero the recurrent state buffers (conv ring + delta-net state) so a new
// sequence starts clean. KV cache needs no clearing: attention reads only
// positions below the current one.
void qw_gpu_reset(QwGpu *g, const QwModel *m) {
    if (!g || !m) return;
    const QwHparams *h = &m->hp;
    const int KD = h->ssm_d_state, VH = h->ssm_dt_rank;
    const int CD = KD * h->ssm_n_group * 2 + h->ssm_d_inner;
    size_t sbytes = (size_t)VH * KD * KD * 4;
    size_t cbytes = (size_t)(h->ssm_conv_kernel - 1) * CD * 4;
    size_t bytes = sbytes > cbytes ? sbytes : cbytes;
    float *zero = calloc(1, bytes);
    if (!zero) return;
    for (int il = 0; il < h->n_layer && il < g->n_layer; il++) {
        if (!m->layers[il].is_recr) continue;
        if (g->gdn_state[il])
            gpu_mem_h2d((unsigned long long)(uintptr_t)g->gdn_state[il], zero, sbytes);
        if (g->layers[il].d_conv_state)
            gpu_mem_h2d(g->layers[il].d_conv_state, zero, cbytes);
    }
    free(zero);
}

void qw_gpu_free(QwGpu *g) {
    if (!g) return;
    gpu_free_tensor(&g->tok_embd);
    if (g->has_output) gpu_free_tensor(&g->out_head);
    for (int il = 0; il < g->n_layer; il++) {
        QwGpuLayer *G = &g->layers[il];
        gpu_free_tensor(&G->wqkv); gpu_free_tensor(&G->wgate); gpu_free_tensor(&G->w_ssm_out);
        gpu_free_tensor(&G->wv); gpu_free_tensor(&G->wo);
        gpu_free_tensor(&G->w_ffn_gate); gpu_free_tensor(&G->w_ffn_up); gpu_free_tensor(&G->w_ffn_down);
        gpu_ops_free(G->d_attn_norm); gpu_ops_free(G->d_post_norm);
        gpu_ops_free(G->d_ssm_norm); gpu_ops_free(G->d_conv1d);
        gpu_ops_free(G->d_w_alpha); gpu_ops_free(G->d_w_beta);
        gpu_ops_free(G->d_dt); gpu_ops_free(G->d_ssm_a);
        gpu_ops_free(G->d_q_norm); gpu_ops_free(G->d_k_norm);
        gpu_ops_free(g->d_kcache[il]); gpu_ops_free(g->d_vcache[il]);
        gpu_ops_free(g->d_kscale[il]); gpu_ops_free(g->d_vscale[il]);
        gpu_ops_free(g->d_apart[il]); gpu_ops_free(g->d_aml[il]);
        gpu_ops_free(G->d_conv_state);
        gpu_ops_state_free(g->gdn_state[il]);
    }
    gpu_ops_free(g->d_k); gpu_ops_free(g->d_v);
    gpu_ops_free(g->d_output_norm); gpu_ops_free(g->d_rope); gpu_ops_free(g->d_scores);
    gpu_ops_free(g->d_pos);
    gpu_ops_free(g->d_x); gpu_ops_free(g->d_xn); gpu_ops_free(g->d_attn);
    gpu_ops_free(g->d_qkv_raw); gpu_ops_free(g->d_qkv); gpu_ops_free(g->d_z);
    gpu_ops_free(g->d_out); gpu_ops_free(g->d_fg); gpu_ops_free(g->d_fu);
    gpu_ops_free(g->d_decay); gpu_ops_free(g->d_bt); gpu_ops_free(g->d_logits);
    gpu_ops_free(g->d_arg_val); gpu_ops_free(g->d_arg_idx);
    free(g);
}

void qw_gemv_gpu(QwGpu *g, GpuTensor *t, const float *x, float *y) {
    if (!t || !t->ready) { fprintf(stderr, "gemv on non-resident tensor\n"); return; }
    gpu_gemv_sync(t, x, y);
}
