// gpu_attn.c — the full-attention branch, stage by stage.
//
// Split out of forward_gpu.c so the decode and prefill paths share the same
// prep/decode sequence. The q/k/v projections themselves stay with the caller
// (they are GEMVs, not attention), which also keeps the profile boundaries in
// the same place as before the split.
#include "forward_gpu_internal.h"

// One token: norm+rope+KV append, then the attention read-out into G->d_out.
// KV may be f16 or q8; q8 has a split-kernel variant for long contexts.
void gpu_attn_decode_row(QwModel *m, QwGpu *G, int il) {
    const QwHparams *h = &m->hp;
    const int H = h->n_head, KVH = h->n_head_kv, D = h->head_dim;
    QwGpuLayer *GL = &G->layers[il];
    unsigned long long dqg = G->d_qkv;
    unsigned long long dkk = G->d_k;
    unsigned long long dvv = G->d_v;

    if (G->kv_ktype == 0) {
        gpu_ops_attn_prep(dqg, dkk, dvv, G->d_kcache[il], G->d_vcache[il],
                          GL->d_q_norm, GL->d_k_norm, G->d_rope,
                          G->d_pos, D, h->n_rot, H, KVH, h->eps);
    } else {
        gpu_ops_attn_prep_q8(dqg, dkk, dvv, G->d_kcache[il], G->d_kscale[il],
                             G->d_vcache[il], G->d_vscale[il],
                             GL->d_q_norm, GL->d_k_norm, G->d_rope,
                             G->d_pos, D, h->n_rot, H, KVH, G->kv_vtype, h->eps);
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
}

// `nb` rows already projected into BB.q / BB.k / BB.v. Attention is inherently
// per-token (KV append + read-out), so this stays a short ordered loop; only the
// projections were batched.
void gpu_attn_prefill_rows(QwModel *m, QwGpu *G, int il, int nb, int pos0) {
    const QwHparams *h = &m->hp;
    const int H = h->n_head, KVH = h->n_head_kv, D = h->head_dim;
    QwGpuLayer *GL = &G->layers[il];

    for (int j = 0; j < nb; j++) {
        int p = pos0 + j;
        gpu_mem_h2d_async(G->d_pos, &p, 4);
        unsigned long long qj = gpu_bb.q + (size_t)j * gpu_bb.dqq * 4;
        unsigned long long kj = gpu_bb.k + (size_t)j * gpu_bb.dkk * 4;
        unsigned long long vj = gpu_bb.v + (size_t)j * gpu_bb.dvv * 4;
        unsigned long long oj = gpu_bb.out + (size_t)j * gpu_bb.dout * 4;
        if (G->kv_ktype == 0) {
            gpu_ops_attn_prep(qj, kj, vj, G->d_kcache[il], G->d_vcache[il],
                              GL->d_q_norm, GL->d_k_norm, G->d_rope,
                              G->d_pos, D, h->n_rot, H, KVH, h->eps);
            gpu_ops_attn_decode(qj, G->d_kcache[il], G->d_vcache[il], oj,
                                G->d_scores, G->d_pos, D, KVH, H / KVH, H,
                                G->max_t, 1.0f / sqrtf((float)D));
        } else {
            gpu_ops_attn_prep_q8(qj, kj, vj, G->d_kcache[il], G->d_kscale[il],
                                 G->d_vcache[il], G->d_vscale[il],
                                 GL->d_q_norm, GL->d_k_norm, G->d_rope,
                                 G->d_pos, D, h->n_rot, H, KVH, G->kv_vtype, h->eps);
            gpu_ops_attn_decode_split_q8(qj, G->d_kcache[il], G->d_kscale[il],
                                         G->d_vcache[il], G->d_vscale[il],
                                         G->d_apart[il], G->d_aml[il], oj,
                                         G->d_pos, D, KVH, H / KVH, H, G->max_t,
                                         G->kv_vtype, 1.0f / sqrtf((float)D),
                                         G->kv_chunk);
        }
    }
    PMARK(P_GOPS);
}
