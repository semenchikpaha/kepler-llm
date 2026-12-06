// bench_bw.c — calibrate the real memory ceiling of this card.
// A device-to-device copy moves 2*N bytes (one read + one write), which is the
// apples-to-apples figure against a bandwidth-bound GEMV.
#include "clocksub.h"
#include "gpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static double now_ms(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec*1000.0+t.tv_nsec/1e6;}

// Verify the destination of the copy, not the return code. A no-op or a
// silently corrupt transfer still returns CUDA_SUCCESS and would otherwise
// report a plausible bandwidth (nvdriver PR #482).
static int verify_copy(unsigned long long dev, size_t n, size_t mb) {
    const size_t chunk = 4u << 20;
    float *out = malloc(chunk);
    if (!out) return -1;
    size_t bad = 0;
    for (size_t off = 0; off < n; off += chunk) {
        size_t len = n - off < chunk ? n - off : chunk;
        if (gpu_mem_d2h(out, dev + off, len)) { free(out); return -1; }
        for (size_t j = 0; j < len / 4; j++) {
            size_t idx = (off / 4 + j) & 255;
            float want = (float)idx * 0.01f;
            if (out[j] != want) {
                if (bad < 4)
                    fprintf(stderr, "  verify: %zu MB + %zu: got %.6g want %.6g\n",
                            mb, off + j * 4, out[j], want);
                bad++;
            }
        }
    }
    free(out);
    if (bad) { fprintf(stderr, "%4zu MB copy CORRUPT: %zu bad floats\n", mb, bad); return -1; }
    return 0;
}

int main(void) {
    if (gpu_init()) { fprintf(stderr, "gpu_init: %s\n", gpu_last_error()); return 1; }
    size_t mb[] = { 64, 128, 256 };
    for (size_t i = 0; i < sizeof mb / sizeof mb[0]; i++) {
        size_t n = mb[i] << 20;
        unsigned long long a, b;
        if (gpu_mem_alloc(n, &a) || gpu_mem_alloc(n, &b)) { fprintf(stderr, "%s\n", gpu_last_error()); return 1; }
        float *host = calloc(n, 1);
        if (!host) { fprintf(stderr, "out of host memory\n"); return 1; }
        for (size_t j = 0; j < n / 4; j++) host[j] = (float)(j & 255) * 0.01f;
        if (gpu_mem_h2d(a, host, n)) { fprintf(stderr, "h2d: %s\n", gpu_last_error()); return 1; }
        free(host);
        if (gpu_mem_copy(b, a, n)) { fprintf(stderr, "copy: %s\n", gpu_last_error()); return 1; }
        gpu_ctx_sync();
        if (verify_copy(b, n, mb[i])) return 2;
        double best = 1e30;
        for (int r = 0; r < 5; r++) {
            double t0 = now_ms();
            for (int k = 0; k < 3; k++) gpu_mem_copy(b, a, n);
            gpu_ctx_sync();
            double ms = kllm_dt_ms(t0) / 3;
            if (ms < best) best = ms;
        }
        if (verify_copy(b, n, mb[i])) return 2;
        printf("%4zu MB  copy %7.2f ms  %5.1f GB/s (read+write)\n", mb[i], best, 2.0 * (double)n / (best * 1e6));
        gpu_mem_free(a); gpu_mem_free(b);
    }
    return 0;
}
