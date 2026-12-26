// kv_fmt.h — one description of the KV cache storage formats.
//
// The planner, the GPU allocator, the snapshot code and runtime accounting all
// need the same row size, scale size and fallback rules. Keeping them here
// stops those three copies from drifting when a format is added.
#ifndef KEPLER_KV_FMT_H
#define KEPLER_KV_FMT_H

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

// Storage codes shared by KLLM_KV_K / kv_type and the GPU kernels.
enum {
    KV_F16 = 0,   // f16 K and V
    KV_Q8  = 1,   // int8, one f32 per (token, kv head) per cache
    KV_Q4  = 2,   // packed 4-bit V, one f32 per 32 values
    KV_Q6  = 3    // packed 6-bit, one f32 per 32 values (K and V independent)
};

// Config string -> storage code (unknown values fall back to q8).
static inline int kv_code(const char *s) {
    if (!strcmp(s, "f16")) return KV_F16;
    if (!strcmp(s, "q4_0")) return KV_Q4;
    if (!strcmp(s, "q6_0")) return KV_Q6;
    return KV_Q8;
}

// Config spelling of a storage code (unknown values spell as q8_0).
static inline const char *kv_name(int code) {
    switch (code) {
        case KV_F16: return "f16";
        case KV_Q4:  return "q4_0";
        case KV_Q6:  return "q6_0";
        default:     return "q8_0";
    }
}

// Packed formats index one warp per 32-value block; the kernels are only
// built for head_dim=256, so anything else falls back to q8 at runtime.
static inline int kv_block_supported(size_t head_dim) {
    return head_dim == 256;
}

// Bytes for one (token, kv head) row of one cache.
static inline size_t kv_row_bytes(int kind, size_t head_dim) {
    switch (kind) {
        case KV_F16: return head_dim * 2;
        case KV_Q4:  return (head_dim + 1) / 2;
        case KV_Q6:  return head_dim * 3 / 4;
        default:     return head_dim;          // q8
    }
}

// Scale bytes for one (token, kv head) row of one cache.
static inline size_t kv_scale_bytes(int kind, size_t head_dim) {
    switch (kind) {
        case KV_F16: return 0;
        case KV_Q4:
        case KV_Q6:  return 4 * (head_dim / 32);
        default:     return 4;                 // q8, one per (token, head)
    }
}

// Paged KV pools use a single packed row per token: f32 rows hold
// [n_kv_head][head_dim] floats; q8 rows hold n_kv_head f32 scales followed by
// n_kv_head*head_dim int8 values, padded to 4 bytes. Shared by the paged
// model path and the CPU paged-attention reference so the two cannot drift.
enum {
    KV_PAGED_F32 = 0,
    KV_PAGED_Q8  = 1
};

// Bytes of one paged KV row, or 0 for invalid geometry/overflow.
static inline size_t kv_paged_row_bytes(int paged_kind, size_t n_kv_head,
                                        size_t head_dim) {
    if (!n_kv_head || !head_dim) return 0;
    if (n_kv_head > (size_t)-1 / head_dim) return 0;
    const size_t data = n_kv_head * head_dim;
    if (paged_kind == KV_PAGED_F32) {
        if (data > (size_t)-1 / sizeof(float)) return 0;
        return data * sizeof(float);
    }
    if (paged_kind != KV_PAGED_Q8) return 0;
    if (n_kv_head > (size_t)-1 / sizeof(float)) return 0;
    const size_t scales = n_kv_head * sizeof(float);
    if (data > (size_t)-1 - scales) return 0;
    const size_t raw = scales + data;
    if (raw > (size_t)-1 - 3) return 0;
    return (raw + 3) & ~(size_t)3;
}

// Apply the pairing and hardware fallbacks the GPU path uses. The inputs are
// storage codes; the outputs are the codes actually allocated.
static inline void kv_normalize(int *kk, int *vv, size_t head_dim) {
    int k = *kk, v = *vv;
    if (k != KV_F16 && k != KV_Q6) k = KV_Q8;      // K is f16, q8 or q6
    if (v < KV_F16 || v > KV_Q6) v = KV_Q8;
    if (k == KV_F16) v = KV_F16;                   // f16 K only pairs with f16 V
    else if (v == KV_F16) v = KV_Q8;
    // K and V are stored independently: q6 K does not force q6 V, and V may
    // stay q8/q4 next to a q6 K cache. The packed kernels only support
    // head_dim 256, so each side falls back on its own.
    if (!kv_block_supported(head_dim)) {
        if (k == KV_Q6) k = KV_Q8;
        if (v == KV_Q4 || v == KV_Q6) v = KV_Q8;
    }
    *kk = k; *vv = v;
}

// Effective KV formats for a Qwen-family model from KLLM_KV_K/V. Explicit
// environment codes win; otherwise dense Qwen3 (all layers full attention, no
// GDN) defaults to f16. Its 28 full-attention layers amplify the per-row q8
// quantization error beyond the quality bar, while the hybrid Qwen3.5 keeps
// the q8 default (few full-attention layers, head_dim 256).
static inline void kv_formats_for_qwen(int dense_qwen3, size_t head_dim,
                                       int *kk, int *vv) {
    const char *ek = getenv("KLLM_KV_K"), *ev = getenv("KLLM_KV_V");
    int def = dense_qwen3 ? KV_F16 : KV_Q8;
    int k = (ek && *ek) ? atoi(ek) : def;
    int v = (ev && *ev) ? atoi(ev) : def;
    kv_normalize(&k, &v, head_dim);
    *kk = k; *vv = v;
}

#endif
