// op_registry.c — the built-in operation contract table.
#include "op_registry.h"

#include <string.h>

#define QF_ALL_MASK ((1u << QF_Q4) | (1u << QF_Q4K) | (1u << QF_Q5K) | \
                     (1u << QF_Q6K) | (1u << QF_Q8) | (1u << QF_F32))

static const KllmOpInfo k_ops[] = {
    // ---- LLM building blocks -------------------------------------------
    {
        "gemv", KLLM_OP_FAMILY_LLM,
        "y[M] = W[M,K] * x[K], scalar or batched rows",
        "qf_gemv_cpu_ref / qf_gemv_cpu_b_pre",
        "gemv",
        KLLM_OP_F_CPU_REF | KLLM_OP_F_CPU_FAST | KLLM_OP_F_GPU_PTX |
        KLLM_OP_F_QUANT,
        QF_ALL_MASK,
        "quantised matrix-vector; default candidate ptx-gemv"
    },
    {
        "gemm_f32", KLLM_OP_FAMILY_LLM,
        "C[m,n] = A[m,k] * B[k,n] (nn) or B[n,k]^T (nt)",
        "gemm_f32_nn / gemm_f32_nt",
        "onnx.ptx",
        KLLM_OP_F_CPU_REF | KLLM_OP_F_CPU_FAST | KLLM_OP_F_GPU_PTX,
        0,
        "shared fp32 GEMM for ONNX MatMul, vision projections and attention"
    },
    {
        "rmsnorm", KLLM_OP_FAMILY_LLM,
        "out = x / sqrt(mean(x^2) + eps) * w",
        "kl_rmsnorm_row",
        "gpu_ops",
        KLLM_OP_F_CPU_REF | KLLM_OP_F_GPU_PTX,
        0,
        "device kernel also covers batched rows and add+rmsnorm fusion"
    },
    {
        "rope", KLLM_OP_FAMILY_LLM,
        "rotary position embedding (NEOX and interleaved variants)",
        "kl_rope_neox",
        "gpu_ops",
        KLLM_OP_F_CPU_REF | KLLM_OP_F_GPU_PTX | KLLM_OP_F_FUSED,
        0,
        "fused into attn_prep and vision qkv_rope on the device"
    },
    {
        "silu_mul", KLLM_OP_FAMILY_LLM,
        "out = silu(gate) * up",
        "kl_silu_f",
        "gpu_ops",
        KLLM_OP_F_CPU_REF | KLLM_OP_F_GPU_PTX | KLLM_OP_F_FUSED,
        0,
        "gated FFN activation"
    },
    {
        "argmax", KLLM_OP_FAMILY_LLM,
        "index of the maximum f32 value, lowest index on ties",
        "sampler.c",
        "gpu_ops",
        KLLM_OP_F_CPU_REF | KLLM_OP_F_GPU_PTX,
        0,
        "greedy token selection"
    },

    // ---- attention -----------------------------------------------------
    {
        "attention", KLLM_OP_FAMILY_ATTN,
        "scaled dot-product attention with RoPE and KV append",
        "forward_cpu.c",
        "gpu_ops",
        KLLM_OP_F_CPU_REF | KLLM_OP_F_CPU_FAST | KLLM_OP_F_GPU_PTX |
        KLLM_OP_F_FUSED,
        0,
        "dense causal attention; decode/prefill device kernels fuse RoPE+KV write"
    },
    {
        "paged_attention", KLLM_OP_FAMILY_ATTN,
        "attention over KvPool page tables (f32 or packed q8 rows)",
        "paged_attention_cpu / paged_attention_q8_cpu",
        "gpu_ops",
        KLLM_OP_F_CPU_REF | KLLM_OP_F_GPU_PTX,
        0,
        "page-table decode/prep kernels for multi-sequence serving"
    },

    // ---- gated delta-net ----------------------------------------------
    {
        "conv_silu", KLLM_OP_FAMILY_GDN,
        "causal depthwise conv over the ring history followed by SiLU",
        "forward_cpu.c",
        "gpu_ops",
        KLLM_OP_F_CPU_REF | KLLM_OP_F_GPU_PTX | KLLM_OP_F_FUSED,
        0,
        "single-token and batched device variants"
    },
    {
        "gdn", KLLM_OP_FAMILY_GDN,
        "gated delta-net recurrent state update with decay and beta",
        "forward_cpu.c / gpu_ops_gdn_host",
        "gpu_ops",
        KLLM_OP_F_CPU_REF | KLLM_OP_F_CPU_FAST | KLLM_OP_F_GPU_PTX |
        KLLM_OP_F_FUSED,
        0,
        "decode fusion combines conv_silu and prep in one launch"
    },
    {
        "l2norm", KLLM_OP_FAMILY_GDN,
        "per-head L2 normalisation over q/k groups",
        "forward_cpu.c",
        "gpu_ops",
        KLLM_OP_F_CPU_REF | KLLM_OP_F_GPU_PTX,
        0,
        "single-token and batched device variants"
    },

    // ---- generic tensor operations ------------------------------------
    {
        "layernorm", KLLM_OP_FAMILY_ONNX,
        "LayerNormalization with optional gamma/beta broadcast",
        "backend_ops cpu_layernorm_f64/f32",
        "onnx.ptx",
        KLLM_OP_F_CPU_REF | KLLM_OP_F_CPU_FAST | KLLM_OP_F_GPU_PTX,
        0,
        "both f64-moment and f32-moment host variants are preserved"
    },
    {
        "softmax", KLLM_OP_FAMILY_ONNX,
        "Softmax / LogSoftmax along one axis",
        "backend_ops cpu_softmax_f64/f32",
        "onnx.ptx",
        KLLM_OP_F_CPU_REF | KLLM_OP_F_CPU_FAST | KLLM_OP_F_GPU_PTX,
        0,
        "host f64 path and device row kernel"
    },
    {
        "gelu", KLLM_OP_FAMILY_ONNX,
        "exact erf GELU over n elements",
        "backend_ops cpu_gelu",
        "onnx.ptx",
        KLLM_OP_F_CPU_REF | KLLM_OP_F_GPU_PTX,
        0,
        "vision kernel and ONNX activation"
    },
    {
        "add", KLLM_OP_FAMILY_ONNX,
        "elementwise y = a + b",
        "backend_ops cpu_add",
        "onnx.ptx",
        KLLM_OP_F_CPU_REF | KLLM_OP_F_CPU_FAST | KLLM_OP_F_GPU_PTX,
        0,
        "shared by ONNX Add and residual connections"
    },
    {
        "conv", KLLM_OP_FAMILY_ONNX,
        "1-D Conv / ConvTranspose with groups, stride, dilation and padding",
        "onnx_exec.c",
        "onnx.ptx",
        KLLM_OP_F_CPU_REF | KLLM_OP_F_GPU_PTX,
        0,
        "speech frontends and acoustic encoders"
    },
    {
        "matmul_integer", KLLM_OP_FAMILY_ONNX,
        "int8 matmul with zero points and row/column sums",
        "onnx_exec.c",
        "onnx.ptx",
        KLLM_OP_F_CPU_REF | KLLM_OP_F_GPU_PTX | KLLM_OP_F_QUANT,
        0,
        "ONNX MatMulInteger; format-agnostic int8 inputs"
    },
    {
        "dynamic_quantize_linear", KLLM_OP_FAMILY_ONNX,
        "u8 DynamicQuantizeLinear with scale and zero point",
        "onnx_exec.c",
        "onnx.ptx",
        KLLM_OP_F_CPU_REF | KLLM_OP_F_GPU_PTX,
        0,
        "feeds MatMulInteger on quantised speech graphs"
    },
};
#define K_OP_N ((int)(sizeof k_ops / sizeof k_ops[0]))

int kllm_op_count(void) { return K_OP_N; }

const KllmOpInfo *kllm_op_at(int i) {
    return i >= 0 && i < K_OP_N ? &k_ops[i] : NULL;
}

const KllmOpInfo *kllm_op_find(const char *id) {
    if (!id || !*id) return NULL;
    for (int i = 0; i < K_OP_N; i++)
        if (!strcmp(k_ops[i].id, id)) return &k_ops[i];
    return NULL;
}

const char *kllm_op_family_name(KllmOpFamily family) {
    switch (family) {
        case KLLM_OP_FAMILY_LLM:  return "llm";
        case KLLM_OP_FAMILY_ATTN: return "attn";
        case KLLM_OP_FAMILY_GDN:  return "gdn";
        case KLLM_OP_FAMILY_ONNX: return "onnx";
        default:                  return "unknown";
    }
}
