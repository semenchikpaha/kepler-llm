// launch_plan.h — which (R,W) each weight shape runs with.
//
// One decode GEMV costs ~ (weight bytes / achievable bandwidth), and the
// achievable bandwidth depends on the shape: a tall matrix (256k-row LM head)
// has more blocks than the 2 SM can use, a short one (512 rows) has too few.
// The built-in table is the map that tools/sweep_model measured on the GT 740M
// card (sm_30, 2 SM, 2 GB) for the shapes Qwen3.5 GGUF files contain
// (KLLM_SWEEP_ALL=1 prints every timing). Each row belongs to a card profile,
// not just to an SM: a GTX 880M is also sm_30 but has a different SM count and
// memory system, so it must not inherit these rows. Runtime applies only rows
// for the current card's profile unless KLLM_LAUNCH_PLAN=on forces them.
// Other cards start with the per-format defaults and can be tuned on the
// actual card by `tools/sweep_model MODEL --write-cache`, which writes
// ~/.cache/kepler/autotune-<gpu>-<driver>-<sm>.json; gpu_apply_launch_plan()
// loads that cache on top of the built-in rows.
// Most shapes peak at the per-format default 4:4; the rows below are the ones
// that measurably do not. Shapes not listed keep the per-format default.
//
// This is a table and not a load-time search on purpose: trying a candidate
// means loading its PTX module, and on this 2 GB card the modules of the big
// shapes do not fit next to the weights (the 256k-row head's kernel alone is
// ~60 MB of code, and the driver then fails later loads with 700). A load-time
// search is only safe for small shapes, which already pick the default.
#ifndef KLLM_LAUNCH_PLAN_H
#define KLLM_LAUNCH_PLAN_H
#include "qfmt.h"

#define KLLM_PROFILE_GT740M "gt-740m"
// Trusted external card-profile overlays are data-only JSON with this schema.
// They carry aliases and plan rows, never sm/capabilities or kernel paths.
#define KLLM_PROFILE_OVERLAY_SCHEMA 1

// Card identities are normalized names plus hardware facts. Rows are scoped by
// profile id; the SM is only used to reject a profile accidentally matched on
// a different architecture (and to choose a PTX pack).
typedef struct {
    const char *id;
    const char *name;
    int sm;
    int n_sm;
} CardProfile;

static const CardProfile kllm_card_profiles[] = {
    { KLLM_PROFILE_GT740M, "NVIDIA GeForce GT 740M", 30, 2 },
};
#define KLLM_CARD_PROFILE_N \
    ((int)(sizeof kllm_card_profiles / sizeof kllm_card_profiles[0]))

typedef struct {
    const char *profile;   // card profile id; never an SM-wide default
    qfmt_t fmt;
    int M, K;      // padded rows used by the kernel, K as stored
    int R, W;      // rows per warp, warps per block
} LaunchPlan;

static const LaunchPlan kllm_launch_plan[] = {
    // profile        fmt     M        K      R W   why
    { KLLM_PROFILE_GT740M, QF_Q6K, 248320, 1024,  4, 4 },   // 12.96 ms; 4:8 is 13.32, 8:4 is 13.48,
                                       // every other shape is 17.0-26.1 ms
    { KLLM_PROFILE_GT740M, QF_Q6K,   1024, 3584,  8, 4 },   // 0.201 ms vs 0.205 for 4:4/4:8
    { KLLM_PROFILE_GT740M, QF_Q6K,    512, 1024,  8, 2 },   // 0.034 ms, same as 8:4; NVL kernels
                                       // below 8:2 starve the second SM
};

#define KLLM_LAUNCH_PLAN_N ((int)(sizeof kllm_launch_plan / sizeof kllm_launch_plan[0]))

#endif
