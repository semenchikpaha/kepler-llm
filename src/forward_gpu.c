// forward_gpu.c — the whole decode step chained on the device.
//
// Everything (attention included) stays in VRAM; the only host traffic per
// token is the embedding in, the position scalar and the logits out. The
// launch sequence is captured into a CUDA graph once and replayed per token,
// which removes the per-launch driver overhead (~380 launches/token).
#include "clocksub.h"
#include "forward.h"
#include "gpu_ops.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <time.h>

static double now_ms(void) { return kllm_now_ms(); }

#define DPTR(p) ((unsigned long long)(p))

// KLLM_PROF=2: sync after every stage and attribute wall time (disables graphs).
static double prof_ms[8];
static int prof_on;
enum { P_ATTN, P_FFN, P_GGEMV, P_GOPS, P_NORM, P_HEAD, P_N };
static const char *pname[P_N] = { "attn_add", "ffn_down", "proj_gemv", "gdn_ops", "norm_elt", "head" };
static double _pt;
#define PMARK(c) do { if (prof_on) { gpu_stream_sync(); double _t1 = now_ms(); \
    prof_ms[c] += _t1 > _pt ? _t1 - _pt : 0; _pt = _t1; } } while (0)

// FFN of one layer on the CPU. Used by the priority loader when the layer's
// attention/GDN fits on the device but its FFN did not. The hidden state is
// already in d_x (attention residual applied); we round-trip E floats, run the
// three host GEMVs and upload the result.
static void ffn_cpu(QwModel *m, QwGpu *G, int il) {
    const QwHparams *h = &m->hp;
    const int E = h->n_embd, F = h->n_ff;
    QwLayer *L = &m->layers[il];
    static float *x, *xn, *fg, *fu, *y;
    static int capE, capF;
    if (capE < E) { free(x); free(xn); free(y); x = malloc((size_t)E * 4);
                    xn = malloc((size_t)E * 4); y = malloc((size_t)E * 4);
                    capE = (x && xn && y) ? E : 0; }
    if (capF < F) { free(fg); free(fu); fg = malloc((size_t)F * 4);
                    fu = malloc((size_t)F * 4); capF = (fg && fu) ? F : 0; }
    if (!x || !xn || !y || !fg || !fu) return;
    gpu_stream_sync();
    if (gpu_mem_d2h(x, G->d_x, (size_t)E * 4)) return;

    double ss = 0;
    for (int i = 0; i < E; i++) ss += (double)x[i] * x[i];
    float inv = 1.0f / sqrtf((float)(ss / E) + h->eps);
    for (int i = 0; i < E; i++) xn[i] = x[i] * inv * (L->post_attention_norm ? L->post_attention_norm[i] : 1.0f);

    qf_gemv_cpu(&L->w_ffn_gate, xn, fg);
    qf_gemv_cpu(&L->w_ffn_up, xn, fu);
    for (int i = 0; i < F; i++) fg[i] = (fg[i] / (1.0f + expf(-fg[i]))) * fu[i];
    qf_gemv_cpu(&L->w_ffn_down, fg, y);
    for (int i = 0; i < E; i++) x[i] += y[i];
    gpu_mem_h2d(G->d_x, x, (size_t)E * 4);
}

// Launch one decode step. No host reads, no sync: safe to capture in a graph.
static void emit_token(QwModel *m, QwGpu *G, int with_head) {
    const QwHparams *h = &m->hp;
    const int E = h->n_embd, F = h->n_ff;
    const int H = h->n_head, KVH = h->n_head_kv, D = h->head_dim;
    const int KD = h->ssm_d_state, VH = h->ssm_dt_rank;
    const int KEYD = KD * h->ssm_n_group;
    const int CD = KD * h->ssm_n_group * 2 + h->ssm_d_inner;
    const float eps = h->eps;

    if (prof_on) { gpu_stream_sync(); _pt = now_ms(); }
    for (int il = G->il0; il < h->n_layer; il++) {
        QwLayer *L = &m->layers[il];
        QwGpuLayer *GL = &G->layers[il];

        gpu_ops_rmsnorm(G->d_x, GL->d_attn_norm, G->d_xn, E, eps);

        if (L->is_recr) {
            gpu_gemv_dev(&GL->wqkv, G->d_xn, G->d_qkv_raw);
            gpu_gemv_dev(&GL->wgate, G->d_xn, G->d_z);
            PMARK(P_GGEMV);
            gpu_ops_conv_silu(G->d_qkv, G->d_qkv_raw, GL->d_conv1d, GL->d_conv_state, CD);
            gpu_ops_gdn_prep(GL->d_w_alpha, GL->d_w_beta, G->d_xn, GL->d_dt,
                             GL->d_ssm_a, G->d_decay, G->d_bt, VH, E);
            gpu_ops_l2norm(G->d_qkv, KD, h->ssm_n_group, eps);
            gpu_ops_l2norm(G->d_qkv + (unsigned long long)KEYD * 4, KD, h->ssm_n_group, eps);
            PMARK(P_GOPS);
            gpu_ops_gdn_dev(DPTR(G->gdn_state[il]),
                            G->d_qkv, G->d_qkv + (unsigned long long)KEYD * 4,
                            G->d_qkv + (unsigned long long)2 * KEYD * 4,
                            G->d_decay, G->d_bt, KD, VH, h->ssm_n_group, G->d_out);
            gpu_ops_gated_rmsnorm(G->d_out, G->d_z, GL->d_ssm_norm, VH, KD, eps);
            gpu_gemv_dev(&GL->w_ssm_out, G->d_out, G->d_attn);
            PMARK(P_GGEMV);
        } else {
            // [q_0..q_{H-1}|gate_0..gate_{H-1}] out of the deinterleaved wq;
            // the attention kernels form the sigmoid gate themselves.
            unsigned long long dqg = G->d_qkv;
            unsigned long long dkk = G->d_k;
            unsigned long long dvv = G->d_v;
            gpu_gemv_dev(&GL->wq, G->d_xn, dqg);
            gpu_gemv_dev(&GL->wk, G->d_xn, dkk);
            gpu_gemv_dev(&GL->wv, G->d_xn, dvv);
            if (G->kv_ktype == 0) {
                gpu_ops_attn_prep(dqg, dkk, dvv, G->d_kcache[il], G->d_vcache[il],
                                  GL->d_q_norm, GL->d_k_norm, G->d_rope,
                                  G->d_pos, D, h->n_rot, H, KVH, eps);
            } else {
                gpu_ops_attn_prep_q8(dqg, dkk, dvv, G->d_kcache[il], G->d_kscale[il],
                                     G->d_vcache[il], G->d_vscale[il],
                                     GL->d_q_norm, GL->d_k_norm, G->d_rope,
                                     G->d_pos, D, h->n_rot, H, KVH, G->kv_vtype, eps);
            }
            PMARK(P_GGEMV);
            if (G->kv_ktype == 0) {
                gpu_ops_attn_decode(dqg, G->d_kcache[il], G->d_vcache[il], G->d_out,
                                    G->d_scores, G->d_pos, D, KVH, H / KVH, H, G->max_t,
                                    1.0f / sqrtf((float)D));
            } else if (getenv("KLLM_KV_NOSPLIT")) {
                gpu_ops_attn_decode_q8(dqg, G->d_kcache[il], G->d_kscale[il],
                                       G->d_vcache[il], G->d_vscale[il], G->d_out,
                                       G->d_scores, G->d_pos, D, KVH, H / KVH, H, G->max_t,
                                       G->kv_vtype, 1.0f / sqrtf((float)D));
            } else {
                gpu_ops_attn_decode_split_q8(dqg, G->d_kcache[il], G->d_kscale[il],
                                             G->d_vcache[il], G->d_vscale[il],
                                             G->d_apart[il], G->d_aml[il], G->d_out,
                                             G->d_pos, D, KVH, H / KVH, H, G->max_t,
                                             G->kv_vtype, 1.0f / sqrtf((float)D), G->kv_chunk);
            }
            PMARK(P_GOPS);
            gpu_gemv_dev(&GL->wo, G->d_out, G->d_attn);
            PMARK(P_GGEMV);
        }
        gpu_ops_add(G->d_x, G->d_x, G->d_attn, E);
        PMARK(P_ATTN);

        gpu_ops_rmsnorm(G->d_x, GL->d_post_norm, G->d_xn, E, eps);
        if (GL->ffn_ready) {
            gpu_gemv_dev(&GL->w_ffn_gate, G->d_xn, G->d_fg);
            gpu_gemv_dev(&GL->w_ffn_up, G->d_xn, G->d_fu);
            PMARK(P_GGEMV);
            gpu_ops_silu_mul(G->d_fg, G->d_fu, F);
            PMARK(P_GOPS);
            gpu_gemv_dev(&GL->w_ffn_down, G->d_fg, G->d_attn);
            gpu_ops_add(G->d_x, G->d_x, G->d_attn, E);
        } else {
            ffn_cpu(m, G, il);
        }
        PMARK(P_FFN);
    }

    if (with_head) {
        gpu_ops_rmsnorm(G->d_x, G->d_output_norm, G->d_xn, E, eps);
        GpuTensor *head = G->has_output ? &G->out_head : &G->tok_embd;
        gpu_gemv_dev(head, G->d_xn, G->d_logits);
        gpu_ops_argmax(G->d_logits, G->d_arg_val, G->d_arg_idx, h->n_vocab);
        PMARK(P_HEAD);
    }
}

// Shared step: run/capture the token graph, then copy out exactly what the
// caller asked for. Greedy decoding transfers 4 bytes instead of n_vocab*4.
static int run_step_x(QwModel *m, QwGpu *G, int token, const float *xsrc, int pos,
                      float *logits, int *tok_out, int with_head) {
    const QwHparams *h = &m->hp;
    const int E = h->n_embd;
    double _t0 = now_ms();

    static float *xh;
    static int pos_src;
    static int no_graph = -1;
    if (!xh) xh = malloc((size_t)m->hp.n_embd * 4);
    if (no_graph < 0) {
        no_graph = getenv("KLLM_NOGRAPH") != NULL;
        const char *pv = getenv("KLLM_PROF");
        if (pv && atoi(pv) >= 2) { prof_on = 1; no_graph = 1; }
    }
    // A CPU FFN inside the chain does host round-trips, which cannot be
    // captured into a CUDA graph, so that mode always runs eagerly.
    if (!G->ffn_all) no_graph = 1;

    if (xsrc) {
        gpu_mem_h2d_async(G->d_x, xsrc, (size_t)E * 4);
    } else {
        qw_embed_row(m, token, xh);
        gpu_mem_h2d_async(G->d_x, xh, (size_t)E * 4);
    }
    pos_src = pos;
    gpu_mem_h2d_async(G->d_pos, &pos_src, 4);

    int slot = with_head ? 0 : 1;
    if (no_graph) {
        emit_token(m, G, with_head);
    } else {
        if (!gpu_graph_active_slot(slot)) {
            if (gpu_capture_begin_slot(slot)) {
                // Capture needs its own stream; the per-shape tuner may have
                // made that impossible in this context. Fall back to eager
                // launches (a few % slower) instead of dying.
                static int warned;
                if (!warned) { warned = 1; fprintf(stderr, "graphs unavailable; running eagerly\n"); }
                no_graph = 1;
                emit_token(m, G, with_head);
            } else if ((emit_token(m, G, with_head), 0) || gpu_capture_end_slot(slot)) {
                // Instantiation can fail when the weights leave only a few MB
                // free (a 21/24-layer split on a 2 GB card is one example).
                // Capture records work without executing it, so the state is
                // unchanged; rerun this step eagerly instead of dying.
                static int warned;
                if (!warned) {
                    warned = 1;
                    fprintf(stderr, "capture: %s; running eagerly\n", gpu_last_error());
                }
                no_graph = 1;
                emit_token(m, G, with_head);
            }
        }
        if (!no_graph && gpu_graph_launch_slot(slot)) {
            fprintf(stderr, "graph: %s\n", gpu_last_error());
            exit(1);
        }
    }
    if (logits) gpu_mem_d2h_async(logits, G->d_logits, (size_t)h->n_vocab * 4);
    if (tok_out) gpu_mem_d2h_async(tok_out, G->d_arg_idx, 4);
    gpu_stream_sync();

    if (getenv("KLLM_PROF") && !prof_on)
        fprintf(stderr, "[gpu] token %.2f ms\n", kllm_dt_ms(_t0));
    if (prof_on) {
        double tot = 0;
        for (int i = 0; i < P_N; i++) tot += prof_ms[i];
        fprintf(stderr, "[gpu] %.2f ms/token |", kllm_dt_ms(_t0));
        for (int i = 0; i < P_N; i++) {
            fprintf(stderr, " %s=%.2f(%.0f%%)", pname[i], prof_ms[i], 100.0 * prof_ms[i] / tot);
            prof_ms[i] = 0;
        }
        fprintf(stderr, "\n");
    }
    return 0;
}

static int run_step(QwModel *m, QwGpu *G, int token, int pos,
                    float *logits, int *tok_out, int with_head) {
    return run_step_x(m, G, token, NULL, pos, logits, tok_out, with_head);
}

void qw_forward_gpu_suffix(QwModel *m, QwGpu *g, const float *x, int pos, float *logits) {
    if (g && g->full_ready) run_step_x(m, g, 0, x, pos, logits, NULL, 1);
}

void qw_forward_gpu_suffix_prefill(QwModel *m, QwGpu *g, const float *x, int pos) {
    if (g && g->full_ready) run_step_x(m, g, 0, x, pos, NULL, NULL, 0);
}

int qw_forward_gpu_suffix_greedy(QwModel *m, QwGpu *g, const float *x, int pos) {
    if (!g || !g->full_ready) return -1;
    int tok = -1;
    run_step_x(m, g, 0, x, pos, NULL, &tok, 1);
    return tok;
}

// Prompt prefill: same step without the LM head (its logits are only needed
// for the last prompt token). Saves the whole n_vocab GEMV per token.
void qw_forward_gpu_prefill(QwModel *m, QwState *st, QwGpu *G, int token, int pos) {
    if (!G || !G->full_ready) {
        static float *tmp; static int cap;
        if (!st) return;
        if (cap < m->hp.n_vocab) { free(tmp); tmp = malloc((size_t)m->hp.n_vocab * 4); cap = m->hp.n_vocab; }
        if (tmp) qw_forward(m, st, token, pos, tmp);
        return;
    }
    run_step(m, G, token, pos, NULL, NULL, 0);
}

void qw_forward_gpu(QwModel *m, QwState *st, QwGpu *G, int token, int pos, float *logits) {
    if (!G || !G->full_ready) { if (st) qw_forward(m, st, token, pos, logits); return; }
    run_step(m, G, token, pos, logits, NULL, 1);
}

int qw_forward_gpu_greedy(QwModel *m, QwState *st, QwGpu *G, int token, int pos) {
    if (!G || !G->full_ready) {
        if (!st) return -1;
        float *l = malloc((size_t)m->hp.n_vocab * 4);
        qw_forward(m, st, token, pos, l);
        int bi = 0;
        for (int i = 1; i < m->hp.n_vocab; i++) if (l[i] > l[bi]) bi = i;
        free(l);
        return bi;
    }
    int tok = -1;
    run_step(m, G, token, pos, NULL, &tok, 1);
    return tok;
}

// ---- chunked prompt prefill ------------------------------------------------
// B tokens at a time so one weight pass serves B rows: the quantized
// projections consume [B][K] and produce [B][M]. Everything inherently
// sequential per token (conv ring, GDN scan, KV append + attention) still runs
// token by token, in order, so the recurrent state stays exact.
// Prefill batch width. B=4 register-batched kernels measured slower than B=2 on
// this card (63-register cap spills accumulators), but the shared-memory tiles
// (gen_gemm_smem.py) keep x out of registers and B=6 is the sweet spot: one
// weight pass per 6 tokens, lmem=8 bytes/lane. Narrower batches stay correct via
// the same fallback path.
#define BB_CAP 6
typedef struct {
    int cap;
    unsigned long long x, xn, attn, qkv_raw, qkv, z, out, fg, fu, decay, bt, q, k, v;
    size_t dx, dxn, dattn, dqr, dq, dz, dout, dfg, dfu, ddec, dbt, dqq, dkk, dvv;
} BatchBuf;
static BatchBuf BB;

// Runtime batch width for A/B measurements; defaults to the compiled cap.
static int bb_cap(void) {
    static int c = -1;
    if (c < 0) {
        const char *v = getenv("KLLM_GBATCH_B");
        int n = v ? atoi(v) : 0;
        c = (n >= 1 && n <= BB_CAP) ? n : BB_CAP;
    }
    return c;
}

static void bb_release(void) {
    gpu_ops_free(BB.x); gpu_ops_free(BB.xn); gpu_ops_free(BB.attn);
    gpu_ops_free(BB.qkv_raw); gpu_ops_free(BB.qkv); gpu_ops_free(BB.z);
    gpu_ops_free(BB.out); gpu_ops_free(BB.fg); gpu_ops_free(BB.fu);
    gpu_ops_free(BB.decay); gpu_ops_free(BB.bt);
    gpu_ops_free(BB.q); gpu_ops_free(BB.k); gpu_ops_free(BB.v);
    memset(&BB, 0, sizeof BB);
}

static int bb_ensure(const QwHparams *h) {
    const int E = h->n_embd, F = h->n_ff;
    const int H = h->n_head, KVH = h->n_head_kv, D = h->head_dim;
    const int KD = h->ssm_d_state, VH = h->ssm_dt_rank;
    const int KEYD = KD * h->ssm_n_group;
    const int CD = KEYD * 2 + h->ssm_d_inner;
    // GDN writes one vector per value head (ssm_d_inner); attention writes
    // n_embd. 4B has 4096 vs 2560, so KEYD (grouped q/k) is too small.
    size_t dx = E, dxn = E, dattn = E, dqr = CD, dq = CD, dz = h->ssm_d_inner,
           dout = E > h->ssm_d_inner ? E : h->ssm_d_inner,
           dfg = F, dfu = F, ddec = VH, dbt = VH,
           dqq = (size_t)H * D * 2, dkk = (size_t)KVH * D, dvv = (size_t)KVH * D;
    if (BB.cap == BB_CAP && BB.dx == dx && BB.dz == dz && BB.dqq == dqq &&
        BB.dkk == dkk && BB.dvv == dvv && BB.dout == dout && BB.dfg == dfg) return 0;
    bb_release();
    if (gpu_ops_alloc(dx * 4 * BB_CAP, &BB.x) ||
        gpu_ops_alloc(dxn * 4 * BB_CAP, &BB.xn) ||
        gpu_ops_alloc(dattn * 4 * BB_CAP, &BB.attn) ||
        gpu_ops_alloc(dqr * 4 * BB_CAP, &BB.qkv_raw) ||
        gpu_ops_alloc(dq * 4 * BB_CAP, &BB.qkv) ||
        gpu_ops_alloc(dz * 4 * BB_CAP, &BB.z) ||
        gpu_ops_alloc(dout * 4 * BB_CAP, &BB.out) ||
        gpu_ops_alloc(dfg * 4 * BB_CAP, &BB.fg) ||
        gpu_ops_alloc(dfu * 4 * BB_CAP, &BB.fu) ||
        gpu_ops_alloc(ddec * 4 * BB_CAP, &BB.decay) ||
        gpu_ops_alloc(dbt * 4 * BB_CAP, &BB.bt) ||
        gpu_ops_alloc(dqq * 4 * BB_CAP, &BB.q) ||
        gpu_ops_alloc(dkk * 4 * BB_CAP, &BB.k) ||
        gpu_ops_alloc(dvv * 4 * BB_CAP, &BB.v)) {
        bb_release();
        return -1;
    }
    BB.cap = BB_CAP;
    BB.dx = dx; BB.dxn = dxn; BB.dattn = dattn; BB.dqr = dqr; BB.dq = dq;
    BB.dz = dz; BB.dout = dout; BB.dfg = dfg; BB.dfu = dfu;
    BB.ddec = ddec; BB.dbt = dbt; BB.dqq = dqq; BB.dkk = dkk; BB.dvv = dvv;
    return 0;
}

// Run layers [il_start, n_layer) over `nb` rows already staged in BB.x. This is
// the single batched body shared by full-GPU prefill (il_start=0) and hybrid
// prefill (il_start=g->il0, rows uploaded from the CPU hidden state).
static void prefill_batch_rows(QwModel *m, QwGpu *G, int il_start, int nb, int pos0) {
    const QwHparams *h = &m->hp;
    const int E = h->n_embd, F = h->n_ff;
    const int H = h->n_head, KVH = h->n_head_kv, D = h->head_dim;
    const int KD = h->ssm_d_state, VH = h->ssm_dt_rank;
    const int KEYD = KD * h->ssm_n_group;
    const int CD = KEYD * 2 + h->ssm_d_inner;
    const float eps = h->eps;

    for (int il = il_start; il < h->n_layer; il++) {
        QwLayer *L = &m->layers[il];
        QwGpuLayer *GL = &G->layers[il];

        for (int j = 0; j < nb; j++)
            gpu_ops_rmsnorm(BB.x + (size_t)j * BB.dx * 4, GL->d_attn_norm,
                            BB.xn + (size_t)j * BB.dxn * 4, E, eps);

        if (L->is_recr) {
            gpu_gemv_b_dev(&GL->wqkv, BB.xn, BB.qkv_raw, nb);
            gpu_gemv_b_dev(&GL->wgate, BB.xn, BB.z, nb);
            PMARK(P_GGEMV);
            // One launch per op for the whole chunk. Conv and GDN walk the
            // tokens inside the kernel, so their state stays sequential and
            // exact; prep/l2norm/gated-norm are per-token and use grid.y.
            gpu_ops_conv_silu_n(BB.qkv, BB.qkv_raw, GL->d_conv1d, GL->d_conv_state,
                                CD, nb, (unsigned long long)BB.dqr * 4,
                                (unsigned long long)BB.dq * 4);
            gpu_ops_gdn_prep_n(GL->d_w_alpha, GL->d_w_beta, BB.xn, GL->d_dt,
                               GL->d_ssm_a, BB.decay, BB.bt, VH, E, nb,
                               (unsigned long long)BB.dxn * 4,
                               (unsigned long long)BB.ddec * 4);
            gpu_ops_l2norm_n(BB.qkv, KD, h->ssm_n_group, eps, nb,
                             (unsigned long long)BB.dq * 4);
            gpu_ops_l2norm_n(BB.qkv + (unsigned long long)KEYD * 4, KD,
                             h->ssm_n_group, eps, nb,
                             (unsigned long long)BB.dq * 4);
            gpu_ops_gdn_dev_n(DPTR(G->gdn_state[il]), BB.qkv,
                              BB.qkv + (unsigned long long)KEYD * 4,
                              BB.qkv + (unsigned long long)2 * KEYD * 4,
                              BB.decay, BB.bt, KD, VH, h->ssm_n_group, BB.out,
                              nb, (unsigned long long)BB.dq * 4,
                              (unsigned long long)BB.ddec * 4,
                              (unsigned long long)BB.dout * 4);
            gpu_ops_gated_rmsnorm_n(BB.out, BB.z, GL->d_ssm_norm, VH, KD, eps, nb,
                                    (unsigned long long)BB.dout * 4,
                                    (unsigned long long)BB.dz * 4);
            PMARK(P_GOPS);
            gpu_gemv_b_dev(&GL->w_ssm_out, BB.out, BB.attn, nb);
            PMARK(P_GGEMV);
        } else {
            gpu_gemv_b_dev(&GL->wq, BB.xn, BB.q, nb);
            gpu_gemv_b_dev(&GL->wk, BB.xn, BB.k, nb);
            gpu_gemv_b_dev(&GL->wv, BB.xn, BB.v, nb);
            PMARK(P_GGEMV);
            for (int j = 0; j < nb; j++) {
                int p = pos0 + j;
                gpu_mem_h2d_async(G->d_pos, &p, 4);
                unsigned long long qj = BB.q + (size_t)j * BB.dqq * 4;
                unsigned long long kj = BB.k + (size_t)j * BB.dkk * 4;
                unsigned long long vj = BB.v + (size_t)j * BB.dvv * 4;
                unsigned long long oj = BB.out + (size_t)j * BB.dout * 4;
                if (G->kv_ktype == 0) {
                    gpu_ops_attn_prep(qj, kj, vj, G->d_kcache[il], G->d_vcache[il],
                                      GL->d_q_norm, GL->d_k_norm, G->d_rope,
                                      G->d_pos, D, h->n_rot, H, KVH, eps);
                    gpu_ops_attn_decode(qj, G->d_kcache[il], G->d_vcache[il], oj,
                                        G->d_scores, G->d_pos, D, KVH, H / KVH, H,
                                        G->max_t, 1.0f / sqrtf((float)D));
                } else {
                    gpu_ops_attn_prep_q8(qj, kj, vj, G->d_kcache[il], G->d_kscale[il],
                                         G->d_vcache[il], G->d_vscale[il],
                                         GL->d_q_norm, GL->d_k_norm, G->d_rope,
                                         G->d_pos, D, h->n_rot, H, KVH, G->kv_vtype, eps);
                    gpu_ops_attn_decode_split_q8(qj, G->d_kcache[il], G->d_kscale[il],
                                                 G->d_vcache[il], G->d_vscale[il],
                                                 G->d_apart[il], G->d_aml[il], oj,
                                                 G->d_pos, D, KVH, H / KVH, H, G->max_t,
                                                 G->kv_vtype, 1.0f / sqrtf((float)D),
                                                 G->kv_chunk);
                }
            }
            PMARK(P_GOPS);
            gpu_gemv_b_dev(&GL->wo, BB.out, BB.attn, nb);
            PMARK(P_GGEMV);
        }
        for (int j = 0; j < nb; j++)
            gpu_ops_add(BB.x + (size_t)j * BB.dx * 4, BB.x + (size_t)j * BB.dx * 4,
                        BB.attn + (size_t)j * BB.dattn * 4, E);
        PMARK(P_ATTN);

        for (int j = 0; j < nb; j++)
            gpu_ops_rmsnorm(BB.x + (size_t)j * BB.dx * 4, GL->d_post_norm,
                            BB.xn + (size_t)j * BB.dxn * 4, E, eps);
        PMARK(P_NORM);
        gpu_gemv_b_dev(&GL->w_ffn_gate, BB.xn, BB.fg, nb);
        gpu_gemv_b_dev(&GL->w_ffn_up, BB.xn, BB.fu, nb);
        PMARK(P_GGEMV);
        for (int j = 0; j < nb; j++)
            gpu_ops_silu_mul(BB.fg + (size_t)j * BB.dfg * 4,
                             BB.fu + (size_t)j * BB.dfu * 4, F);
        gpu_gemv_b_dev(&GL->w_ffn_down, BB.fg, BB.attn, nb);
        PMARK(P_FFN);
        for (int j = 0; j < nb; j++)
            gpu_ops_add(BB.x + (size_t)j * BB.dx * 4, BB.x + (size_t)j * BB.dx * 4,
                        BB.attn + (size_t)j * BB.dattn * 4, E);
    }

    if (prof_on) {
        double tot = 0;
        for (int i = 0; i < P_N; i++) tot += prof_ms[i];
        fprintf(stderr, "[prefill] %d tok il0=%d |", nb, il_start);
        for (int i = 0; i < P_N; i++) {
            fprintf(stderr, " %s=%.2f(%.0f%%)", pname[i], prof_ms[i], 100.0 * prof_ms[i] / tot);
            prof_ms[i] = 0;
        }
        fprintf(stderr, "\n");
    }
}

// Q8's single-row kernel already uses R=8; a second row folds the accumulator
// plan (B*R=16) and measured slower on v64, while Q4/Q5/Q6 (R=4) gain from
// sharing one weight pass. Decide from the dominant FFN format.
static int gpu_batch_profitable(const QwModel *m) {
    const char *e = getenv("KLLM_GBATCH");
    if (e) return atoi(e) != 0;
    int n = 0, q8 = 0;
    for (int il = 0; il < m->hp.n_layer; il++) {
        const QTensor *t = &m->layers[il].w_ffn_gate;
        if (t->M <= 0) continue;
        n++;
        if (t->fmt == QF_Q8) q8++;
    }
    return !(n && q8 * 2 >= n);
}

void qw_forward_gpu_prefill_batch(QwModel *m, QwState *st, QwGpu *G,
                                  const int *tokens, int n, int pos0) {
    const QwHparams *h = &m->hp;
    const int E = h->n_embd;
    if (n <= 0) return;
    if (getenv("KLLM_PREFILL_NOBATCH") || !gpu_batch_profitable(m) ||
        (G && !G->ffn_all)) {      // A/B and last-resort fallback
        for (int i = 0; i < n; i++) qw_forward_gpu_prefill(m, st, G, tokens[i], pos0 + i);
        return;
    }
    if (!G || !G->full_ready) {
        static float *tmp; static int cap;
        if (!st) return;
        if (cap < h->n_vocab) { free(tmp); tmp = malloc((size_t)h->n_vocab * 4); cap = h->n_vocab; }
        for (int i = 0; i < n; i++) qw_forward(m, st, tokens[i], pos0 + i, tmp);
        return;
    }
    if (bb_ensure(h)) {                 // no scratch: keep the old path working
        for (int i = 0; i < n; i++) qw_forward_gpu_prefill(m, st, G, tokens[i], pos0 + i);
        return;
    }

    static float *xh; static int xcap;
    if (xcap < E) { free(xh); xh = malloc((size_t)E * 4); xcap = E; }
    { const char *pv = getenv("KLLM_PROF");
      if (pv && atoi(pv) >= 2) { prof_on = 1; gpu_stream_sync(); _pt = now_ms(); } }

    int done = 0;
    while (done < n) {
        int nb = n - done; if (nb > bb_cap()) nb = bb_cap();
        // A remainder of 3 is split as 2+1: the batch kernels for B=3 exist
        // only for q4k/q5k/q6k, and a 2+1 tail is never worse than a fallback.
        if (nb == 3) nb = 2;
        for (int j = 0; j < nb; j++) {
            qw_embed_row(m, tokens[done + j], xh);
            gpu_mem_h2d_async(BB.x + (size_t)j * BB.dx * 4, xh, (size_t)E * 4);
        }
        prefill_batch_rows(m, G, 0, nb, pos0 + done);
        done += nb;
    }
}

// Hybrid prefill: the CPU prefix already produced `n` hidden states packed as
// hx[j*n_embd ..]. Upload them together and run the GPU suffix batched. This is
// the same arithmetic as the per-token suffix path, only one weight pass per B.
void qw_forward_gpu_suffix_prefill_batch(QwModel *m, QwGpu *G,
                                         const float *hx, int pos0, int n) {
    const int E = m->hp.n_embd;
    if (!G || !G->full_ready || n <= 0) return;
    if (getenv("KLLM_PREFILL_NOBATCH") || !G->ffn_all || bb_ensure(&m->hp)) {
        for (int i = 0; i < n; i++)
            qw_forward_gpu_suffix_prefill(m, G, hx + (size_t)i * E, pos0 + i);
        return;
    }
    int done = 0;
    while (done < n) {
        int nb = n - done; if (nb > bb_cap()) nb = bb_cap();
        if (nb == 3) nb = 2;
        for (int j = 0; j < nb; j++)
            gpu_mem_h2d_async(BB.x + (size_t)j * BB.dx * 4,
                              hx + (size_t)(done + j) * E, (size_t)E * 4);
        prefill_batch_rows(m, G, G->il0, nb, pos0 + done);
        done += nb;
    }
}

// Embeddings: run the same prefill body but hand the unnormalised last hidden
// state of every token back to the host. `tokens` is used when il0==0 (full
// GPU); `hx` is the CPU-prefix output when the model is split.
static void gpu_hidden_chunks(QwModel *m, QwGpu *G, int il_start,
                              const int *tokens, const float *hx,
                              int pos0, int n, float *hout) {
    const int E = m->hp.n_embd;
    int done = 0;
    while (done < n) {
        int nb = n - done; if (nb > bb_cap()) nb = bb_cap();
        if (nb == 3) nb = 2;
        for (int j = 0; j < nb; j++) {
            if (tokens) {
                static float *xh; static int xcap;
                if (xcap < E) { free(xh); xh = malloc((size_t)E * 4); xcap = E; }
                qw_embed_row(m, tokens[done + j], xh);
                gpu_mem_h2d_async(BB.x + (size_t)j * BB.dx * 4, xh, (size_t)E * 4);
            } else {
                gpu_mem_h2d_async(BB.x + (size_t)j * BB.dx * 4,
                                  hx + (size_t)(done + j) * E, (size_t)E * 4);
            }
        }
        prefill_batch_rows(m, G, il_start, nb, pos0 + done);
        if (gpu_mem_d2h(hout + (size_t)done * E, BB.x, (size_t)nb * BB.dx * 4))
            return;
        done += nb;
    }
}

int qw_forward_gpu_hidden_batch(QwModel *m, QwGpu *G, const int *tokens,
                                int n, int pos0, float *hout) {
    if (!G || !G->full_ready || n <= 0) return -1;
    if (!G->ffn_all) {
        const int E = m->hp.n_embd;
        for (int i = 0; i < n; i++) {
            run_step_x(m, G, tokens[i], NULL, pos0 + i, NULL, NULL, 0);
            if (gpu_mem_d2h(hout + (size_t)i * E, G->d_x, (size_t)E * 4)) return -1;
        }
        return 0;
    }
    if (bb_ensure(&m->hp)) return -1;
    gpu_hidden_chunks(m, G, 0, tokens, NULL, pos0, n, hout);
    return 0;
}

int qw_forward_gpu_suffix_hidden_batch(QwModel *m, QwGpu *G, const float *hx,
                                       int pos0, int n, float *hout) {
    if (!G || !G->full_ready || n <= 0) return -1;
    if (!G->ffn_all) {
        const int E = m->hp.n_embd;
        for (int i = 0; i < n; i++) {
            run_step_x(m, G, 0, hx + (size_t)i * E, pos0 + i, NULL, NULL, 0);
            if (gpu_mem_d2h(hout + (size_t)i * E, G->d_x, (size_t)E * 4)) return -1;
        }
        return 0;
    }
    if (bb_ensure(&m->hp)) return -1;
    gpu_hidden_chunks(m, G, G->il0, NULL, hx, pos0, n, hout);
    return 0;
}
