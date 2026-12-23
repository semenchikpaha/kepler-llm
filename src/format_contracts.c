// format_contracts.c — the built-in format contract table.
#include "format_contracts.h"
#include <string.h>

static const KllmFormatInfo k_formats[] = {
    // ---- weight formats -------------------------------------------------
    {
        "Q4_0", KLLM_FMT_WEIGHT, QF_Q4, GG_Q4_0,
        32, 18, 32, 18, 2,
        KLLM_FMT_F_CPU_REF | KLLM_FMT_F_GPU_KERNEL | KLLM_FMT_F_PACKED,
        "fp16 scale + 4-bit nibbles"
    },
    {
        "Q4_K", KLLM_FMT_WEIGHT, QF_Q4K, GG_Q4_K,
        256, 144, 32, 20, 4,
        KLLM_FMT_F_CPU_REF | KLLM_FMT_F_GPU_KERNEL | KLLM_FMT_F_PACKED |
        KLLM_FMT_F_HAS_MIN,
        "fp16 scale/min + 4-bit nibbles; GGML Q4_1 also repacks here"
    },
    {
        "Q5_K", KLLM_FMT_WEIGHT, QF_Q5K, GG_Q5_K,
        256, 176, 32, 36, 4,
        KLLM_FMT_F_CPU_REF | KLLM_FMT_F_GPU_KERNEL | KLLM_FMT_F_PACKED |
        KLLM_FMT_F_HAS_MIN,
        "fp16 scale/min + 8-bit values (0..31)"
    },
    {
        "Q6_K", KLLM_FMT_WEIGHT, QF_Q6K, GG_Q6_K,
        256, 210, 16, 18, 2,
        KLLM_FMT_F_CPU_REF | KLLM_FMT_F_GPU_KERNEL | KLLM_FMT_F_PACKED,
        "fp16 scale per 16 + signed 8-bit values"
    },
    {
        "Q8_0", KLLM_FMT_WEIGHT, QF_Q8, GG_Q8_0,
        32, 34, 32, 34, 2,
        KLLM_FMT_F_CPU_REF | KLLM_FMT_F_GPU_KERNEL | KLLM_FMT_F_PACKED,
        "fp16 scale + signed 8-bit values"
    },
    {
        "F32", KLLM_FMT_WEIGHT, QF_F32, GG_F32,
        1, 4, 1, 4, 0,
        KLLM_FMT_F_CPU_REF,
        "host fp32; F16/BF16 convert here; GPU matrices must be quantised"
    },

    // ---- activation formats --------------------------------------------
    {
        "f32", KLLM_FMT_ACT, KLLM_ACT_F32, -1,
        1, 4, 1, 4, 0,
        KLLM_FMT_F_CPU_REF | KLLM_FMT_F_GPU_KERNEL,
        "plain fp32 activations for reference and GPU kernels"
    },
    {
        "q8_32", KLLM_FMT_ACT, KLLM_ACT_Q8_32, -1,
        32, 32, 32, 32, 4,
        KLLM_FMT_F_CPU_REF | KLLM_FMT_F_PACKED,
        "CPU batched int8 per 32 + f32 scale + per-16 sums"
    },
    {
        "q8_K256", KLLM_FMT_ACT, KLLM_ACT_Q8_K256, -1,
        256, 256, 256, 256, 4,
        KLLM_FMT_F_CPU_REF | KLLM_FMT_F_PACKED,
        "CPU K-quant int8 per 256 + f32 scale + 8 int16 group sums"
    },

    // ---- KV cache formats ----------------------------------------------
    {
        "f16", KLLM_FMT_KV, KV_F16, -1,
        32, 64, 32, 64, 0,
        KLLM_FMT_F_CPU_REF | KLLM_FMT_F_GPU_KERNEL,
        "f16 K and V; row = head_dim * 2 bytes"
    },
    {
        "q8", KLLM_FMT_KV, KV_Q8, -1,
        32, 32, 32, 32, 0,
        KLLM_FMT_F_CPU_REF | KLLM_FMT_F_GPU_KERNEL | KLLM_FMT_F_PACKED,
        "int8 + one f32 scale per (token, kv head) row"
    },
    {
        "q4_0", KLLM_FMT_KV, KV_Q4, -1,
        32, 16, 32, 16, 4,
        KLLM_FMT_F_CPU_REF | KLLM_FMT_F_GPU_KERNEL | KLLM_FMT_F_PACKED |
        KLLM_FMT_F_BLOCKED,
        "packed 4-bit V + f32 scale per 32; head_dim=256 only"
    },
    {
        "q6_0", KLLM_FMT_KV, KV_Q6, -1,
        32, 24, 32, 24, 4,
        KLLM_FMT_F_CPU_REF | KLLM_FMT_F_GPU_KERNEL | KLLM_FMT_F_PACKED |
        KLLM_FMT_F_BLOCKED,
        "packed 6-bit K/V + f32 scale per 32; head_dim=256 only"
    },
};
#define K_FORMAT_N ((int)(sizeof k_formats / sizeof k_formats[0]))

int kllm_format_count(void) { return K_FORMAT_N; }

const KllmFormatInfo *kllm_format_at(int i) {
    return i >= 0 && i < K_FORMAT_N ? &k_formats[i] : NULL;
}

const char *kllm_format_kind_name(KllmFormatKind kind) {
    switch (kind) {
        case KLLM_FMT_WEIGHT: return "weight";
        case KLLM_FMT_ACT:    return "activation";
        case KLLM_FMT_KV:     return "kv";
        default:              return "unknown";
    }
}

const KllmFormatInfo *kllm_format_find(KllmFormatKind kind, const char *id) {
    if (!id || !*id) return NULL;
    for (int i = 0; i < K_FORMAT_N; i++)
        if (k_formats[i].kind == kind && !strcmp(k_formats[i].id, id))
            return &k_formats[i];
    return NULL;
}

const KllmFormatInfo *kllm_format_for_weight(qfmt_t f) {
    for (int i = 0; i < K_FORMAT_N; i++)
        if (k_formats[i].kind == KLLM_FMT_WEIGHT && k_formats[i].code == (int)f)
            return &k_formats[i];
    return NULL;
}

const KllmFormatInfo *kllm_format_for_ggml(int ggml_type) {
    switch (ggml_type) {
        case GG_Q4_0: return kllm_format_for_weight(QF_Q4);
        case GG_Q4_1:
        case GG_Q4_K: return kllm_format_for_weight(QF_Q4K);
        case GG_Q5_K: return kllm_format_for_weight(QF_Q5K);
        case GG_Q6_K: return kllm_format_for_weight(QF_Q6K);
        case GG_Q8_0: return kllm_format_for_weight(QF_Q8);
        case GG_F32:
        case GG_F16:
        case GG_BF16: return kllm_format_for_weight(QF_F32);
        default:      return NULL;
    }
}

const KllmFormatInfo *kllm_format_for_act(int code) {
    for (int i = 0; i < K_FORMAT_N; i++)
        if (k_formats[i].kind == KLLM_FMT_ACT && k_formats[i].code == code)
            return &k_formats[i];
    return NULL;
}

const KllmFormatInfo *kllm_format_for_kv(int code) {
    for (int i = 0; i < K_FORMAT_N; i++)
        if (k_formats[i].kind == KLLM_FMT_KV && k_formats[i].code == code)
            return &k_formats[i];
    return NULL;
}
