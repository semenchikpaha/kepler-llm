// test_embed.c — the embedding path must agree across backends.
//
// Same prompt, same model: CPU-only, full GPU, and a hybrid split should give
// the same mean-pooled direction. The vector is also checked to be finite and
// L2-normalised.
#include "runtime.h"
#include "kl_platform.h"
#include "test_model.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>

static double cosine(const float *a, const float *b, int n, double *na, double *nb) {
    double dot = 0, aa = 0, bb = 0;
    for (int i = 0; i < n; i++) { dot += (double)a[i]*b[i]; aa += (double)a[i]*a[i]; bb += (double)b[i]*b[i]; }
    *na = sqrt(aa); *nb = sqrt(bb);
    return (aa > 0 && bb > 0) ? dot / sqrt(aa * bb) : 0;
}

typedef struct { float *v; int dim; int gpu; int ok; } Emb;

static Emb run(const char *path, const char *env_cpu, const char *env_gl,
               const int *ids, int n) {
    Emb e = {0};
    if (env_cpu) kl_env_set("KLLM_CPU", env_cpu); else kl_env_set("KLLM_CPU", NULL);
    if (env_gl) kl_env_set("KLLM_GPU_LAYERS", env_gl); else kl_env_set("KLLM_GPU_LAYERS", NULL);
    Runtime *rt = rt_new(path, 1024);
    if (!rt) return e;
    e.gpu = rt_gpu_active(rt);
    e.v = malloc(8192 * sizeof(float));
    e.dim = rt_embed(rt, ids, n, e.v, 8192);
    e.ok = e.dim > 0;
    rt_free(rt);
    return e;
}

int main(int argc, char **argv) {
    const char *path = test_model_path(argc, argv);
    if (kl_file_readable(path)) { printf("  SKIP (no model at %s)\n", path); return 0; }

    // Encode once with a throwaway CPU runtime.
    kl_env_set("KLLM_CPU", "1");
    kl_env_set("KLLM_GPU_LAYERS", NULL);
    Runtime *rt = rt_new(path, 1024);
    if (!rt) { printf("  SKIP (load failed)\n"); return 0; }
    const char *text = "The quick brown fox jumps over the lazy dog.";
    int ids[64];
    int n = rt_encode(rt, text, ids, 64);
    int vocab = rt_n_vocab(rt);
    rt_free(rt);
    if (n <= 0) { printf("  SKIP (encode failed)\n"); return 0; }

    Emb cpu = run(path, "1", NULL, ids, n);
    Emb gpu = run(path, NULL, NULL, ids, n);
    Emb hyb = run(path, NULL, "12", ids, n);

    int fails = 0;
    if (!cpu.ok) { printf("  FAIL cpu embed\n"); fails++; }
    else {
        double na = 0, nn = 0;
        double c = cosine(cpu.v, cpu.v, cpu.dim, &na, &nn);
        printf("  cpu: dim=%d norm=%.6f cos=%.6f\n", cpu.dim, na, c);
        if (fabs(na - 1.0) > 1e-3) { printf("  FAIL cpu norm\n"); fails++; }
        for (int i = 0; i < cpu.dim; i++)
            if (!isfinite(cpu.v[i])) { printf("  FAIL non-finite\n"); fails++; break; }
    }
    (void)vocab;

    struct { const char *name; Emb *e; double need; } cmp[] = {
        { "gpu", &gpu, 0.995 }, { "hybrid 12", &hyb, 0.990 },
    };
    for (int k = 0; k < 2; k++) {
        if (!cpu.ok || !cmp[k].e->ok) { printf("  SKIP %s (backend unavailable)\n", cmp[k].name); continue; }
        double na, nb;
        double c = cosine(cpu.v, cmp[k].e->v, cpu.dim, &na, &nb);
        int ok = c >= cmp[k].need;
        printf("  %-10s dim=%d cos_vs_cpu=%.8f %s\n", cmp[k].name, cmp[k].e->dim, c, ok ? "OK" : "FAIL");
        if (!ok) fails++;
    }

    free(cpu.v); free(gpu.v); free(hyb.v);
    printf("  embedding: %s\n", fails ? "FAIL" : "OK");
    return fails ? 1 : 0;
}
