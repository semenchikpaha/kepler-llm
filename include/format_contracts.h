// format_contracts.h — cold-path descriptions of weight, activation and KV
// formats. These are three separate contracts: a weight format says how a
// matrix is stored, an activation format says how a vector is quantised for a
// dot product, and a KV format says how one cache row is laid out. The hot
// path still executes specialised kernels; this table is for validation,
// diagnostics and future kernel-provider manifests.
#ifndef KLLM_FORMAT_CONTRACTS_H
#define KLLM_FORMAT_CONTRACTS_H

#include "qfmt.h"
#include "kv_fmt.h"

typedef enum {
    KLLM_FMT_WEIGHT = 0,
    KLLM_FMT_ACT,
    KLLM_FMT_KV,
    KLLM_FMT_KIND_N
} KllmFormatKind;

// Activation storage codes used by the CPU batched path (qf_act_prep).
enum {
    KLLM_ACT_F32 = 0,   // plain fp32 activations (reference and GPU path)
    KLLM_ACT_Q8_32,     // int8 per 32 values + f32 scale + per-16 sums
    KLLM_ACT_Q8_K256,   // int8 per 256 values + f32 scale + 8 int16 sums
    KLLM_ACT_N
};

#define KLLM_FMT_F_CPU_REF    (1u << 0)
#define KLLM_FMT_F_GPU_KERNEL (1u << 1)
#define KLLM_FMT_F_PACKED     (1u << 2)
#define KLLM_FMT_F_HAS_MIN    (1u << 3)
#define KLLM_FMT_F_BLOCKED    (1u << 4)

typedef struct {
    const char *id;          // stable id, e.g. "Q4_K", "q8_K256", "q6_0"
    KllmFormatKind kind;
    int code;                // qfmt_t / KLLM_ACT_* / KV_*
    int ggml_type;           // primary GGUF type, or -1
    int block_vals;          // values per source/encoded block
    int block_bytes;         // source/encoded bytes per block
    int internal_block_vals; // values per engine storage block
    int internal_block_bytes;// engine storage bytes per internal block
    int scale_bytes;         // scale/min bytes per internal block
    unsigned flags;
    const char *note;
} KllmFormatInfo;

int kllm_format_count(void);
const KllmFormatInfo *kllm_format_at(int i);
const char *kllm_format_kind_name(KllmFormatKind kind);
const KllmFormatInfo *kllm_format_find(KllmFormatKind kind, const char *id);
const KllmFormatInfo *kllm_format_for_weight(qfmt_t f);
const KllmFormatInfo *kllm_format_for_ggml(int ggml_type);
const KllmFormatInfo *kllm_format_for_act(int code);
const KllmFormatInfo *kllm_format_for_kv(int code);

#endif
