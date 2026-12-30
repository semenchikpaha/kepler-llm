// sensor_ingest.h — live event ingress for the three-level sensor pipeline.
//
// Detectors submit one SensorEvent envelope at a time (or drop a JSON file into
// the daemon inbox), and the daemon processes it through:
//   sentinel (policy/dedup/fast memory) -> deliberator (routing + hooks).
//
// The inbox is a private 0700 directory of short-lived 0600 JSON files under
// the sensors store. Files are deleted as soon as they are processed; raw media
// never enters the inbox. A malformed file is counted and removed so one bad
// detector cannot wedge the daemon.
#ifndef KLLM_SENSOR_INGEST_H
#define KLLM_SENSOR_INGEST_H

#include "deliberator.h"
#include "sensor_model.h"
#include "sensor_policy.h"
#include "sensor_registry.h"

#define SENSOR_INGEST_INBOX_MAX 64

typedef struct {
    int processed;      // valid event files handled by this drain
    int dropped;        // sentinel DROP
    int recorded;       // sentinel RECORD (fast memory only)
    int escalated;      // sentinel ESCALATE -> deliberator ran
    int hook_failures;  // deliberator hook failures across escalations
    int bad_files;      // malformed inbox files removed
    char last_error[192];
} SensorIngestBatch;

typedef struct {
    SentinelResult sentinel;
    SentinelEscalation escalation;
    int escalated;      // 1 when sentinel produced an escalation window
    DeliberatorDecision decision;
    DeliberatorReport deliberator;
    int model_used;     // 1 when a model advisor changed/confirmed a stage
} SensorIngestOutcome;

// Process one detector candidate through sentinel -> deliberator with optional
// model advisors and side-effect hooks. `presence` may be NULL. Returns 0 on
// success, -1 on error (including a failing deliberator hook, while the
// outcome still records the escalation/decision).
int sensor_ingest_process(const SensorRegistry *reg,
                          const SensorPolicyConfig *policy,
                          const SensorEvent *ev,
                          const PresenceSnapshot *presence,
                          long long now_ms,
                          const SensorModel *model,
                          const DeliberatorHooks *hooks, void *hooks_ctx,
                          SensorIngestOutcome *out, char *err, size_t cap);

// Private inbox directory (`<sensors dir>/inbox`, 0700).
const char *sensor_ingest_inbox_dir(void);

// Submit a detector event to the inbox as an atomic 0600 JSON file. Detectors
// running outside the daemon can call this (or use `kepler sensor emit`).
// Returns 0 on success, -1 with err filled otherwise.
int sensor_ingest_submit(const SensorEvent *ev, char *err, size_t cap);

// Drain every `.json` file in the inbox in deterministic name order, processing
// each through sensor_ingest_process(). `now_ms <= 0` uses the wall clock.
// Up to `max_outcomes` outcomes are copied to `outcomes` (only when non-NULL).
// Missing inbox is success with zero events. Returns the number of valid event
// files processed (0..), or -1 on a fatal store/listing error.
int sensor_ingest_drain(const SensorRegistry *reg,
                        const SensorPolicyConfig *policy, long long now_ms,
                        const SensorModel *model,
                        const DeliberatorHooks *hooks, void *hooks_ctx,
                        SensorIngestOutcome *outcomes, int max_outcomes,
                        SensorIngestBatch *batch, char *err, size_t cap);

#endif // KLLM_SENSOR_INGEST_H
