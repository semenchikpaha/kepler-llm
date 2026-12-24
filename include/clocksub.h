// clocksub.h — monotonic milliseconds, subtract-clamped.
//
// CLOCK_MONOTONIC is per-thread on this kernel: now_ms() called from a thread
// other than the one that sampled t0 can return a value smaller than t0, and
// (now - t0) then wraps to ~2^64 (seen as a "0.000 ms" best config that wins
// every comparison). Always measure a delta, never compare two samples.
// The clock itself comes from the platform seam (kl_mono_ms).
#ifndef KLLM_CLOCKSUB_H
#define KLLM_CLOCKSUB_H
#include "kl_platform.h"
static inline double kllm_now_ms(void) {
    return (double)kl_platform_mono_ms();
}
static inline double kllm_dt_ms(double t0) {
    double d = kllm_now_ms() - t0;
    return d > 0 ? d : 0.0;
}
// Integer-millisecond equivalent for deadlines and timeouts.
static inline long long kllm_mono_ms(void) {
    return kl_platform_mono_ms();
}
#endif
