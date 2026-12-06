// sampler.h — token sampling: repetition penalty, min-heap candidate window,
// temperature / top-k / min-p / top-p, splitmix64 RNG.
//
// The vocabulary is ~248k tokens; sorting all of it per token costs ~20 ms.
// Instead we keep only a candidate window (at least 1024 entries) in a min-heap
// and sort just that, which is cheap compared to one forward pass.
#ifndef KLLM_SAMPLER_H
#define KLLM_SAMPLER_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    float temp;            // <= 0 => greedy (argmax after penalty)
    int   top_k;           // <= 0 => whole candidate window (max(top_k,1024))
    float top_p;           // <= 0 or >= 1 => disabled
    float min_p;           // <= 0 => disabled
    float repeat_penalty;  // <= 1 => disabled
    int   repeat_last;     // history window for the penalty, e.g. 64
    // Optional sparse additive bias: logit[bias_ids[k]] += bias_vals[k].
    // Applied before candidate selection, so a large positive bias can lift a
    // token into the top-k window. Points to caller-owned arrays.
    const int   *bias_ids;
    const float *bias_vals;
    int   n_bias;
    uint64_t seed;
} SampleParams;

void sp_defaults(SampleParams *p);

// Pick one token id from `logits[n]`. `logits` is not modified.
// `hist`/`n_hist` may be NULL/0 (no repetition penalty). `rng` is the
// splitmix64 state; pass the same pointer across steps for a stream.
int sp_sample(const float *logits, int n, const int *hist, int n_hist,
              const SampleParams *p, uint64_t *rng);

// Same, but only ids with allow[i] != 0 may be picked. Used by the JSON
// grammar, which masks every token that would break the document.
int sp_sample_allow(const float *logits, int n, const int *hist, int n_hist,
                    const SampleParams *p, uint64_t *rng, const unsigned char *allow);

// splitmix64 step and a uniform float in [0,1).
uint64_t sp_splitmix64(uint64_t *state);
float    sp_rng_f32(uint64_t *state);

#ifdef __cplusplus
}
#endif

#endif
