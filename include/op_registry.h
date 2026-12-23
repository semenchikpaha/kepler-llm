// op_registry.h — cold-path contracts for the engine's operation families.
//
// This is metadata, not a dispatcher: the hot path still calls compiled
// kernels directly (qf_gemv_cpu, gpu_ops_*, og_*). The table says which
// operations exist, what their semantics and CPU reference are, which trusted
// device pack implements them, and which weight formats a quantised operation
// accepts. Kernel manifests, diagnostics and future providers reference these
// ids instead of inventing their own names.
#ifndef KLLM_OP_REGISTRY_H
#define KLLM_OP_REGISTRY_H

#include "qfmt.h"

typedef enum {
    KLLM_OP_FAMILY_LLM = 0,   // transformer/LLM building blocks
    KLLM_OP_FAMILY_ATTN,      // dense and paged attention
    KLLM_OP_FAMILY_GDN,       // gated delta-net recurrent path
    KLLM_OP_FAMILY_ONNX,      // generic tensor ops used by speech/vision/LLM
    KLLM_OP_FAMILY_N
} KllmOpFamily;

#define KLLM_OP_F_CPU_REF  (1u << 0)  // scalar/double CPU reference exists
#define KLLM_OP_F_CPU_FAST (1u << 1)  // tuned CPU implementation exists
#define KLLM_OP_F_GPU_PTX  (1u << 2)  // device kernel launched from a PTX pack
#define KLLM_OP_F_QUANT    (1u << 3)  // accepts quantised weight formats
#define KLLM_OP_F_FUSED    (1u << 4)  // fuses several source operations

typedef struct {
    const char *id;              // stable lowercase id used by manifests
    KllmOpFamily family;
    const char *semantics;       // short mathematical description
    const char *cpu_ref;         // CPU reference entry point/file, or NULL
    const char *gpu_pack;        // trusted device pack/provider, or NULL
    unsigned flags;
    unsigned weight_fmt_mask;    // bit (1u << qfmt_t); 0 unless QUANT
    const char *note;
} KllmOpInfo;

int kllm_op_count(void);
const KllmOpInfo *kllm_op_at(int i);
// Exact match on id, or NULL.
const KllmOpInfo *kllm_op_find(const char *id);
const char *kllm_op_family_name(KllmOpFamily family);

#endif
