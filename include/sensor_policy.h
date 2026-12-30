// sensor_policy.h — owner- and model-editable policy for the sensor pipeline.
//
// Sentinel thresholds, per-category actions, deliberator routing/contact and
// episode consolidation settings live in one validated local JSON store:
//   ~/.local/share/kepler/sensors/policy.json  (KEPLER_SENSORS_DIR overrides)
//
// The store is written through kl_atrest (enveloped when a passphrase is
// active) and every write is validated first. Architectural invariants are
// enforced in code, not just by tool schemas: safety-critical categories
// (smoke, fire, water, fall, intrusion) can never be downgraded from
// escalate, and numeric fields stay in documented ranges. The model edits the
// policy only through structured fields (agent tool sensor_policy_set), so it
// cannot write a syntactically valid but non-working config.
#ifndef KLLM_SENSOR_POLICY_H
#define KLLM_SENSOR_POLICY_H

#include "deliberator.h"
#include "episode_consolidate.h"
#include "sentinel.h"

#define SENSOR_POLICY_SCHEMA 1
#define SENSOR_POLICY_FILE_MAX (1u << 20)

typedef struct {
    int schema;
    SentinelPolicy sentinel;
    DeliberatorPolicy deliberator;
    EpisodePolicy episodes;
} SensorPolicyConfig;

const char *sensor_policy_path(void);
void sensor_policy_default(SensorPolicyConfig *out);

// Check ranges, field lengths and safety invariants. Returns 0 when valid,
// -1 with err filled otherwise.
int sensor_policy_validate(const SensorPolicyConfig *cfg, char *err,
                           size_t cap);

// Load/save the policy store. A missing file loads defaults (0); malformed or
// invalid JSON, a wrong schema or encryption errors return -1 with err set.
int sensor_policy_load(SensorPolicyConfig *out, char *err, size_t cap);
int sensor_policy_save(const SensorPolicyConfig *cfg, char *err, size_t cap);

// Canonical JSON of a config (malloc'd, NULL on OOM).
char *sensor_policy_to_json(const SensorPolicyConfig *cfg);

// Model-facing tool backends (agent_tools.c). get returns the effective policy
// JSON. set parses a flat JSON object of structured fields, rejects unknown
// keys, invalid ranges and forbidden downgrades, and only then writes.
int sensor_policy_tool_get(char **out);
int sensor_policy_tool_set(const char *args, char **out);

#endif // KLLM_SENSOR_POLICY_H
