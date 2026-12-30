// episode_consolidate.h — consolidate old fast/episodic sensor events into
// compact long-term memory episodes.
//
// The fast memory ring keeps the last day of raw envelopes. Once an event is
// older than `min_age_sec`, consolidation groups old events by zone and
// classification category, merges events closer than `window_sec` into one
// episode and stores a concise summary in the local long-term memory store
// (agent_memory) under a stable hash key. Repeated runs are idempotent: an
// existing key is skipped. Fast events stay in fast memory until their own
// TTL/ring eviction, so "what just happened" remains available while the
// durable summary lives on.
#ifndef KLLM_EPISODE_CONSOLIDATE_H
#define KLLM_EPISODE_CONSOLIDATE_H

#include "sensor_registry.h"

#define EPISODE_SCOPE_MAX 64
#define EPISODE_CONTENT_MAX 1800
#define EPISODE_DEFAULT_WINDOW_SEC 300
#define EPISODE_DEFAULT_MIN_AGE_SEC 3600

typedef struct {
    int window_sec;   // events in the same zone/category closer than this merge
    int min_age_sec;  // only events older than this are consolidated
    char scope[EPISODE_SCOPE_MAX]; // long-term memory scope (default "sensors")
} EpisodePolicy;

typedef struct {
    int episodes;          // episodes found (old events, grouped)
    int saved;             // newly written long-term entries
    int skipped;           // episodes already present in long-term memory
    int failed;            // episodes that failed to save
    int considered_events; // old fast events folded into episodes
    int recent_events;     // live events newer than min_age, left untouched
} EpisodeReport;

void episode_policy_default(EpisodePolicy *p);

// Consolidate old fast events into long-term memory. `now_ms` <= 0 uses the
// wall clock. `reg` may be NULL; when present its sensor aliases make the
// summaries human-readable. Returns 0 on success (including nothing to do)
// and -1 on store errors with err filled. On partial save failure returns -1
// and leaves fast memory untouched so the next tick can retry.
int episode_consolidate(const SensorRegistry *reg, const EpisodePolicy *policy,
                        long long now_ms, EpisodeReport *report, char *err,
                        size_t cap);

#endif // KLLM_EPISODE_CONSOLIDATE_H
