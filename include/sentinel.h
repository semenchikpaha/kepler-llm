// sentinel.h — local, deterministic first-pass filter between cheap sensors
// and the deliberator (the third processing level in §15.8).
//
// The sentinel receives a detector candidate event, applies sensor policy
// (mute/private/confidence/noise), suppresses duplicates within a short
// window, records accepted events in fast/episodic memory and, for safety
// categories (strange sound, water, fall, smoke, intrusion), checks neighbor
// sensors via the zone graph and freezes an event window for the deliberator.
// Deterministic by default. An optional small-model advisor (evaluate_ex)
// may triage non-safety events after these gates; safety categories stay
// deterministic and any advisor failure falls back to these explicit rules.
#ifndef KLLM_SENTINEL_H
#define KLLM_SENTINEL_H

#include "fast_memory.h"
#include "sensor_event.h"
#include "sensor_registry.h"

#define SENTINEL_WINDOW_MAX 24
#define SENTINEL_CATEGORY_MAX 32
#define SENTINEL_REASON_MAX 192
#define SENTINEL_ESC_ID_MAX 48

typedef enum {
    SENTINEL_DROP = 0,      // noise, policy block, duplicate or low confidence
    SENTINEL_RECORD = 1,    // stored in fast memory only
    SENTINEL_ESCALATE = 2   // frozen event window handed to the deliberator
} SentinelAction;

#define SENTINEL_CATEGORY_COUNT 11

typedef struct {
    const char *name;
    int severity;           // 0 info, 1 warning, 2 critical
    SentinelAction action;  // default deterministic action
    int safety_critical;    // 1 = policy may not downgrade below escalate
    const char *reason;
} SentinelCategoryDef;

typedef struct {
    float min_confidence;   // default 0.35
    int dedup_window_sec;   // default 5
    int neighbor_window_sec;// default 30
    int fast_ttl_sec;       // default 86400
    // Optional per-category action overrides (bit i set => override_action[i]
    // applies). Safety-critical categories are validated to stay ESCALATE.
    unsigned int override_mask;
    SentinelAction override_action[SENTINEL_CATEGORY_COUNT];
} SentinelPolicy;

// A probe asks one neighbor sensor for a short synchronous observation (up to
// `max` events, filled with sensor_event_init-style envelopes). Return the
// number of events written, 0 when nothing is seen, or <0 on error.
typedef int (*SentinelNeighborProbeFn)(const SensorInfo *sensor,
                                       const SensorRegistry *reg,
                                       SensorEvent *out, int max,
                                       long long now_ms, void *ctx);

typedef struct {
    char escalation_id[SENTINEL_ESC_ID_MAX]; // "esc-..."
    char root_event_id[SENSOR_EVENT_ID_MAX];
    char category[SENTINEL_CATEGORY_MAX];
    int severity;                          // 0 info, 1 warning, 2 critical
    char reason[SENTINEL_REASON_MAX];
    int neighbor_sensors_checked;
    int neighbor_observations;
    long long created_ms;
    SensorEvent window[SENTINEL_WINDOW_MAX]; // frozen window, chronological
    int window_count;
} SentinelEscalation;

typedef struct {
    SentinelAction action;
    char category[SENTINEL_CATEGORY_MAX];
    int severity;
    int duplicate;
    int recorded;
    int neighbor_sensors;
    int neighbor_events;
    int model_used;         // 1 when a model advisor changed/confirmed action
    char reason[SENTINEL_REASON_MAX];
} SentinelResult;

// Optional model-backed triage (small sentinel model). The deterministic
// policy, privacy/mute/confidence/dedup gates and safety-critical categories
// always win; an advisor is never consulted for safety-critical categories
// and any failure (-1) falls back to the deterministic action.
typedef struct {
    SentinelAction action;
    char reason[SENTINEL_REASON_MAX];
} SentinelModelAdvice;

typedef int (*SentinelModelFn)(const SensorEvent *candidate,
                               const SentinelPolicy *policy,
                               const SentinelResult *base,
                               void *ctx,
                               SentinelModelAdvice *advice);

void sentinel_policy_default(SentinelPolicy *p);

// Shared deterministic type classification (used by the sentinel and by
// episode consolidation of fast memory). Returns a stable category token
// ("noise", "motion", "person", "door", "sound_anomaly", "intrusion",
// "water", "fall", "smoke", "fire", "observation") and severity 0/1/2.
const char *sentinel_category_of(const char *type);
int sentinel_severity_of(const char *type);

// Shared category table and policy override helpers (used by sensor_policy
// and the model-editable config).
int sentinel_category_count(void);
const SentinelCategoryDef *sentinel_category_def(int idx);
int sentinel_category_index(const char *name);
const char *sentinel_action_name(SentinelAction a);
int sentinel_action_from_name(const char *name, SentinelAction *out);
SentinelAction sentinel_policy_action_for(const SentinelPolicy *p,
                                          const char *category);
int sentinel_policy_set_override(SentinelPolicy *p, const char *category,
                                 SentinelAction action, char *err, size_t cap);
int sentinel_policy_clear_override(SentinelPolicy *p, const char *category);

// Evaluate one candidate event. `now` is candidate->wall_ms when present (and
// >0), otherwise the wall clock — deterministic simulators set wall_ms.
// Returns 0 on completed evaluation (including DROP), -1 on invalid arguments
// or a fast-memory I/O error. `escalation` may be NULL; when non-NULL it is
// zeroed and filled for ESCALATE results.
int sentinel_evaluate(const SensorRegistry *reg, const SensorEvent *candidate,
                      const SentinelPolicy *policy,
                      SentinelNeighborProbeFn probe, void *ctx,
                      SentinelEscalation *escalation,
                      SentinelResult *result, char *err, size_t cap);

// Same as sentinel_evaluate, with an optional model advisor invoked after the
// deterministic gates for non-safety categories. Passing model == NULL is
// identical to sentinel_evaluate.
int sentinel_evaluate_ex(const SensorRegistry *reg,
                         const SensorEvent *candidate,
                         const SentinelPolicy *policy,
                         SentinelNeighborProbeFn probe, void *ctx,
                         SentinelModelFn model, void *model_ctx,
                         SentinelEscalation *escalation,
                         SentinelResult *result, char *err, size_t cap);

#endif // KLLM_SENTINEL_H
