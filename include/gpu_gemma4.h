// gpu_gemma4.h — GPU weight residency for the Gemma 4 text backbone.
//
// The Gemma 4 forward keeps its norms, RoPE, attention cache and PLE branch
// on the host, but every quantised matrix-vector product of a resident layer
// (and optionally the tied LM head) runs on the GPU through the existing GEMV
// kernels. Weights are uploaded once per RtModel and shared by all sessions.
#ifndef KLLM_GPU_GEMMA4_H
#define KLLM_GPU_GEMMA4_H

#include "gemma4.h"

typedef struct Gm4Gpu Gm4Gpu;

typedef enum {
    GM4_GPU_NONE = 0,
    GM4_GPU_WQ,
    GM4_GPU_WK,
    GM4_GPU_WV,
    GM4_GPU_WO,
    GM4_GPU_FFN_GATE,
    GM4_GPU_FFN_UP,
    GM4_GPU_FFN_DOWN
} Gm4GpuWeight;

// Upload the largest GPU plan that fits (all layers + the tied LM head when
// it fits, otherwise a tail suffix); KLLM_GPU_LAYERS overrides the layer
// count and 0 disables the GPU. Returns NULL when nothing could be uploaded.
Gm4Gpu *gm4_gpu_new(Gm4Model *m);
void    gm4_gpu_free(Gm4Gpu *g);

int     gm4_gpu_has_layer(const Gm4Gpu *g, int il);
int     gm4_gpu_has_head(const Gm4Gpu *g);
int     gm4_gpu_layer_count(const Gm4Gpu *g);
int     gm4_gpu_partial(const Gm4Gpu *g);
size_t  gm4_gpu_bytes(const Gm4Gpu *g);

// Run one matrix-vector product: on the GPU when layer `il` and matrix `w`
// are resident, otherwise on the CPU with the supplied host tensor.
void gm4_gpu_matvec(Gm4Gpu *g, int il, Gm4GpuWeight w,
                    const QTensor *t, const float *x, float *y);
void gm4_gpu_head_matvec(Gm4Gpu *g, const QTensor *t,
                         const float *x, float *y);

#endif
