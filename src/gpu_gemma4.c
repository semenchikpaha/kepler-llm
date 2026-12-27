// gpu_gemma4.c — see include/gpu_gemma4.h.
//
// The GPU holds the quantised attention and FFN matrices of a suffix (or all)
// of the Gemma 4 layers plus, when VRAM allows, the tied token embedding used
// as the LM head. The huge per-layer token embedding table is still looked up
// through the host mmap and never uploaded: it is only read one row per token.
#include "gpu_gemma4.h"
#include "gpu.h"
#include "qfmt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    GpuTensor wq, wk, wv, wo;
    GpuTensor gate, up, down;
    int ready;
    size_t bytes;
} Gm4GpuLayer;

struct Gm4Gpu {
    Gm4Model *m;
    int n_layer;
    int n_ready;
    size_t bytes;
    Gm4GpuLayer *layers;
    GpuTensor head;
    int has_head;
};

// Same accounting gpu_upload() asks cuMemAlloc for (see qt_gpu_bytes in
// gpu_model.c): padded rows, packed scale+min for K-quants, 16 bytes per block
// for Q4/Q4_K. Keep in sync with gpu_upload().
static size_t qt_gpu_bytes(const QTensor *t) {
    if (!t || t->M <= 0 || t->K <= 0) return 0;
    if (t->fmt == QF_F32) return (size_t)t->Mp * (size_t)t->K * 4;
    size_t nb = (size_t)t->nb;
    size_t sc = (size_t)t->Mp * nb * (t->mn ? 4 : 2);
    size_t qb = (t->fmt == QF_Q4 || t->fmt == QF_Q4K)
              ? (size_t)t->Mp * nb * 16 : (size_t)t->Mp * (size_t)t->K;
    return sc + qb;
}

static int qt_present(const QTensor *t) {
    return t && t->M > 0 && t->K > 0 &&
           (t->fmt == QF_F32 ? t->f32 != NULL : t->q != NULL);
}

static void gt_free(GpuTensor *gt) {
    if (!gt) return;
    // gpu_upload() can fail after allocating the scales but before setting
    // ready; free every live pointer rather than trusting the flag.
    if (gt->s) gpu_mem_free(gt->s);
    if (gt->mn && gt->mn != gt->s) gpu_mem_free(gt->mn);
    if (gt->q) gpu_mem_free(gt->q);
    memset(gt, 0, sizeof *gt);
}

static int gt_upload(GpuTensor *gt, const QTensor *t) {
    if (gpu_upload(gt, t) != 0) {
        gt_free(gt);
        return -1;
    }
    return 0;
}

static void layer_free(Gm4GpuLayer *L) {
    if (!L) return;
    gt_free(&L->wq); gt_free(&L->wk); gt_free(&L->wv); gt_free(&L->wo);
    gt_free(&L->gate); gt_free(&L->up); gt_free(&L->down);
    L->ready = 0;
    L->bytes = 0;
}

static size_t layer_bytes(const Gm4Layer *L) {
    size_t b = qt_gpu_bytes(&L->wq) + qt_gpu_bytes(&L->wo) +
               qt_gpu_bytes(&L->ffn_gate) + qt_gpu_bytes(&L->ffn_up) +
               qt_gpu_bytes(&L->ffn_down);
    if (L->has_kv) b += qt_gpu_bytes(&L->wk) + qt_gpu_bytes(&L->wv);
    return b;
}

static int layer_upload(Gm4GpuLayer *G, const Gm4Layer *L) {
    if (qt_present(&L->wq) && gt_upload(&G->wq, &L->wq)) goto fail;
    if (L->has_kv) {
        if (qt_present(&L->wk) && gt_upload(&G->wk, &L->wk)) goto fail;
        if (qt_present(&L->wv) && gt_upload(&G->wv, &L->wv)) goto fail;
    }
    if (qt_present(&L->wo) && gt_upload(&G->wo, &L->wo)) goto fail;
    if (qt_present(&L->ffn_gate) && gt_upload(&G->gate, &L->ffn_gate)) goto fail;
    if (qt_present(&L->ffn_up) && gt_upload(&G->up, &L->ffn_up)) goto fail;
    if (qt_present(&L->ffn_down) && gt_upload(&G->down, &L->ffn_down)) goto fail;
    return 0;
fail:
    layer_free(G);
    return -1;
}

Gm4Gpu *gm4_gpu_new(Gm4Model *m) {
    if (!m) return NULL;
    const Gm4Hparams *h = &m->hp;
    if (h->n_layer <= 0 || h->n_layer > GM4_MAX_LAYER) return NULL;
    const char *cpu = getenv("KLLM_CPU");
    if (cpu && *cpu && strcmp(cpu, "0")) return NULL;
    int gl = -1;
    const char *ge = getenv("KLLM_GPU_LAYERS");
    if (ge && *ge) {
        gl = atoi(ge);
        if (gl <= 0) return NULL;
        if (gl > h->n_layer) gl = h->n_layer;
    }
    if (gpu_init() != 0) return NULL;
    gpu_clear_shapes();
    gpu_apply_launch_plan();

    // Scratch for the largest single GEMV the plan can issue.
    int max_k = h->n_embd, max_m = h->n_embd;
    for (int il = 0; il < h->n_layer; il++) {
        const Gm4Layer *L = &m->layers[il];
        if (L->wq.K > max_k) max_k = L->wq.K;
        if (L->wo.K > max_k) max_k = L->wo.K;
        if (L->ffn_down.K > max_k) max_k = L->ffn_down.K;
        if (L->ffn_up.M > max_m) max_m = L->ffn_up.M;
        if (L->wq.M > max_m) max_m = L->wq.M;
    }
    if (h->n_layer > 0 && m->layers[h->n_layer - 1].n_ff > max_m)
        max_m = m->layers[h->n_layer - 1].n_ff;
    if (max_m < h->n_vocab) max_m = h->n_vocab;
    if (gpu_alloc_xy(max_k, max_m) != 0) return NULL;

    unsigned long long free_b = 0, total_b = 0;
    if (gpu_mem_info(&free_b, &total_b) != 0) return NULL;
    (void)total_b;
    unsigned long long margin = 128ull << 20;
    if (free_b <= margin) return NULL;
    unsigned long long budget = free_b - margin;

    Gm4Gpu *g = calloc(1, sizeof *g);
    if (!g) return NULL;
    g->m = m;
    g->n_layer = h->n_layer;
    g->layers = calloc((size_t)h->n_layer, sizeof *g->layers);
    if (!g->layers) { free(g); return NULL; }

    int il0 = h->n_layer;
    if (gl > 0) {
        il0 = h->n_layer - gl;
    } else {
        unsigned long long rem = budget;
        for (int il = h->n_layer - 1; il >= 0; il--) {
            size_t b = layer_bytes(&m->layers[il]);
            if (b == 0 || b > rem) break;
            rem -= b;
            il0 = il;
        }
    }
    for (int il = il0; il < h->n_layer; il++) {
        size_t b = layer_bytes(&m->layers[il]);
        if (b == 0) break;
        if (gl < 0 && b > budget) break;
        if (layer_upload(&g->layers[il], &m->layers[il]) != 0) break;
        g->layers[il].ready = 1;
        g->layers[il].bytes = b;
        g->bytes += b;
        g->n_ready++;
        if (gl < 0) budget = budget > b ? budget - b : 0;
    }

    // The tied LM head runs once per token over the whole vocabulary; upload
    // it when the remaining free VRAM can hold it without crowding layers.
    if (qt_present(&m->tok_embd)) {
        size_t hb = qt_gpu_bytes(&m->tok_embd);
        unsigned long long cur_free = 0;
        if (gpu_mem_info(&cur_free, &total_b) == 0 &&
            cur_free > hb + (64ull << 20)) {
            if (gt_upload(&g->head, &m->tok_embd) == 0) {
                g->has_head = 1;
                g->bytes += hb;
            }
        }
    }

    if (g->n_ready == 0 && !g->has_head) {
        gm4_gpu_free(g);
        return NULL;
    }
    fprintf(stderr, "runtime: gemma4 GPU: %d/%d layers%s (%.1f MB)%s\n",
            g->n_ready, g->n_layer,
            g->n_ready && g->n_ready < g->n_layer ? " (tail suffix)" : "",
            (double)g->bytes / 1048576.0,
            g->has_head ? ", LM head on GPU" : ", LM head on CPU");
    return g;
}

void gm4_gpu_free(Gm4Gpu *g) {
    if (!g) return;
    if (g->layers) {
        for (int il = 0; il < g->n_layer; il++) layer_free(&g->layers[il]);
        free(g->layers);
    }
    if (g->has_head) gt_free(&g->head);
    free(g);
}

int gm4_gpu_has_layer(const Gm4Gpu *g, int il) {
    return g && g->layers && il >= 0 && il < g->n_layer &&
           g->layers[il].ready;
}

int gm4_gpu_has_head(const Gm4Gpu *g) { return g && g->has_head; }

int gm4_gpu_layer_count(const Gm4Gpu *g) { return g ? g->n_ready : 0; }

int gm4_gpu_partial(const Gm4Gpu *g) {
    if (!g) return 0;
    return g->n_ready < g->n_layer || !g->has_head;
}

size_t gm4_gpu_bytes(const Gm4Gpu *g) { return g ? g->bytes : 0; }

static GpuTensor *layer_tensor(Gm4GpuLayer *L, Gm4GpuWeight w) {
    switch (w) {
    case GM4_GPU_WQ: return &L->wq;
    case GM4_GPU_WK: return &L->wk;
    case GM4_GPU_WV: return &L->wv;
    case GM4_GPU_WO: return &L->wo;
    case GM4_GPU_FFN_GATE: return &L->gate;
    case GM4_GPU_FFN_UP: return &L->up;
    case GM4_GPU_FFN_DOWN: return &L->down;
    default: return NULL;
    }
}

void gm4_gpu_matvec(Gm4Gpu *g, int il, Gm4GpuWeight w,
                    const QTensor *t, const float *x, float *y) {
    if (g && g->layers && il >= 0 && il < g->n_layer &&
        g->layers[il].ready) {
        GpuTensor *gt = layer_tensor(&g->layers[il], w);
        if (gt && gt->ready) {
            gpu_gemv_sync(gt, x, y);
            return;
        }
    }
    qf_gemv_cpu(t, x, y);
}

void gm4_gpu_head_matvec(Gm4Gpu *g, const QTensor *t,
                         const float *x, float *y) {
    if (g && g->has_head && g->head.ready) {
        gpu_gemv_sync(&g->head, x, y);
        return;
    }
    qf_gemv_cpu(t, x, y);
}
