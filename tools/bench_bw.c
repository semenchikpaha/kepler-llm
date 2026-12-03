// bench_bw.c — calibrate the real memory ceiling of this card.
// A device-to-device copy moves 2*N bytes (one read + one write), which is the
// apples-to-apples figure against a bandwidth-bound GEMV.
#include "clocksub.h"
#include "gpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
static double now_ms(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec*1000.0+t.tv_nsec/1e6;}
int main(void) {
    if (gpu_init()) { fprintf(stderr, "gpu_init: %s\n", gpu_last_error()); return 1; }
    size_t mb[] = { 64, 128, 256 };
    for (size_t i = 0; i < sizeof mb / sizeof mb[0]; i++) {
        size_t n = mb[i] << 20;
        unsigned long long a, b;
        if (gpu_mem_alloc(n, &a) || gpu_mem_alloc(n, &b)) { fprintf(stderr, "%s\n", gpu_last_error()); return 1; }
        float *host = calloc(n, 1);
        for (size_t j = 0; j < n / 4; j++) host[j] = (float)(j & 255) * 0.01f;
        gpu_mem_h2d(a, host, n);
        free(host);
        gpu_mem_copy(b, a, n); gpu_ctx_sync();
        double best = 1e30;
        for (int r = 0; r < 5; r++) {
            double t0 = now_ms();
            for (int k = 0; k < 3; k++) gpu_mem_copy(b, a, n);
            gpu_ctx_sync();
            double ms = kllm_dt_ms(t0) / 3;
            if (ms < best) best = ms;
        }
        printf("%4zu MB  copy %7.2f ms  %5.1f GB/s (read+write)\n", mb[i], best, 2.0 * (double)n / (best * 1e6));
        gpu_mem_free(a); gpu_mem_free(b);
    }
    return 0;
}
