// sensor_model.h — optional model advisors for the sensor pipeline.
//
// The deterministic sentinel and deliberator always run first. When a model
// is configured, it only advises on non-safety decisions or appends context to
// a safety-critical alert; execution, routing, privacy/mute gates and the
// safety invariants stay in the deterministic code. Any timeout, exec failure
// or malformed answer falls back to the deterministic result.
//
// Configuration is environment-only, so no model is required for the safe
// baseline:
//   KEPLER_SENTINEL_MODEL       model path/name for the small sentinel model
//   KEPLER_DELIBERATOR_MODEL    model path/name for the large deliberator
//   KEPLER_SENSOR_MODEL         shared fallback when a specific one is unset
//   KEPLER_SENTINEL_MODEL_TIMEOUT / KEPLER_DELIBERATOR_MODEL_TIMEOUT
//                               seconds, 1..600 (defaults 15 and 60)
//   KEPLER_CHAT_BIN             chat CLI override (default sibling chat/PATH)
//
// A value of "off", "0", "false", "none" or "disabled" disables that advisor.
#ifndef KLLM_SENSOR_MODEL_H
#define KLLM_SENSOR_MODEL_H

#include "deliberator.h"
#include "sentinel.h"

#define SENSOR_MODEL_NAME_MAX 512
#define SENSOR_MODEL_BIN_MAX  1024

typedef struct {
    int sentinel_configured;
    char sentinel_model[SENSOR_MODEL_NAME_MAX];
    int sentinel_timeout_sec;
    int deliberator_configured;
    char deliberator_model[SENSOR_MODEL_NAME_MAX];
    int deliberator_timeout_sec;
    char chat_bin[SENSOR_MODEL_BIN_MAX];
} SensorModel;

// Read configuration from the environment. Returns the number of configured
// advisors (0..2). Safe to call with NULL (returns 0).
int sensor_model_init(SensorModel *m);

// Advisor callbacks matching SentinelModelFn / DeliberatorModelFn; `ctx` is a
// pointer to SensorModel. Return 0 with a validated advice on success, -1 when
// unconfigured or on any invocation/parse error (callers fall back).
int sensor_model_sentinel_advice(const SensorEvent *candidate,
                                 const SentinelPolicy *policy,
                                 const SentinelResult *base, void *ctx,
                                 SentinelModelAdvice *advice);
int sensor_model_deliberator_advice(const SensorRegistry *reg,
                                    const SentinelEscalation *esc,
                                    const PresenceSnapshot *presence,
                                    const DeliberatorDecision *base,
                                    void *ctx,
                                    DeliberatorModelAdvice *advice);

// Convenience wrappers: use the configured advisor when present, otherwise
// the deterministic sentinel/deliberator path.
int sentinel_evaluate_with_model(const SensorRegistry *reg,
                                 const SensorEvent *candidate,
                                 const SentinelPolicy *policy,
                                 SentinelNeighborProbeFn probe, void *ctx,
                                 const SensorModel *model,
                                 SentinelEscalation *escalation,
                                 SentinelResult *result, char *err, size_t cap);
int deliberator_decide_with_model(const SensorRegistry *reg,
                                  const SentinelEscalation *esc,
                                  const PresenceSnapshot *presence,
                                  long long now_ms,
                                  const DeliberatorPolicy *policy,
                                  const SensorModel *model,
                                  DeliberatorDecision *out, char *err,
                                  size_t cap);
int deliberator_execute_with_model(const SensorRegistry *reg,
                                   const SentinelEscalation *esc,
                                   const PresenceSnapshot *presence,
                                   long long now_ms,
                                   const DeliberatorPolicy *policy,
                                   const SensorModel *model,
                                   const DeliberatorHooks *hooks, void *ctx,
                                   DeliberatorDecision *decision,
                                   DeliberatorReport *report, char *err,
                                   size_t cap);

#endif // KLLM_SENSOR_MODEL_H
