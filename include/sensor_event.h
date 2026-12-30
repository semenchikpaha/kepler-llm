// sensor_event.h — one observation/event envelope in the common sensor bus.
//
// Every detector observation carries its source identity (sensor_id, zone,
// modality), both wall and monotonic timestamps, a sequence/frame id,
// confidence and an optional raw reference with its retention TTL. Raw
// frames/audio are never embedded in the event; fast memory stores the
// envelope and only a short detail string.
#ifndef KLLM_SENSOR_EVENT_H
#define KLLM_SENSOR_EVENT_H

#include "sensor_registry.h"
#include <stddef.h>

#define SENSOR_EVENT_ID_MAX 48
#define SENSOR_MODALITY_MAX 24
#define SENSOR_TYPE_MAX 48
#define SENSOR_DETAIL_MAX 256
#define SENSOR_RAW_REF_MAX 192
#define SENSOR_EVENT_DEFAULT_TTL_SEC 86400
#define SENSOR_RAW_DEFAULT_TTL_SEC 300

typedef struct {
    char event_id[SENSOR_EVENT_ID_MAX]; // globally unique "evt-..."
    char sensor_id[SENSOR_ID_MAX];
    char modality[SENSOR_MODALITY_MAX]; // video, audio, contact, scalar, ...
    char type[SENSOR_TYPE_MAX];         // motion, sound_anomaly, water, ...
    long long wall_ms;
    long long mono_ms;
    unsigned long long seq;
    unsigned long long frame_id;
    float confidence;
    char zone[SENSOR_ZONE_MAX];
    char detail[SENSOR_DETAIL_MAX];
    char raw_ref[SENSOR_RAW_REF_MAX];   // empty when no raw is referenced
    long long raw_expires_ms;           // wall ms when raw_ref becomes invalid
    int ttl_sec;                        // event retention in fast memory
} SensorEvent;

// Fill an event from a registered sensor and assign a fresh event_id,
// wall/mono timestamps and the default event TTL. Confidence is clamped to
// [0, 1] (NaN becomes 0).
void sensor_event_init(SensorEvent *ev, const SensorInfo *src,
                       const char *modality, const char *type,
                       float confidence);

// Attach a raw reference only when the sensor's policy allows raw retention.
// Returns 0 when attached (or ref empty), -1 when the policy refuses it.
int sensor_event_set_raw(SensorEvent *ev, const SensorInfo *src,
                         const char *ref, int raw_ttl_sec);

// 1 when the event's TTL has elapsed by now_ms.
int sensor_event_expired(const SensorEvent *ev, long long now_ms);

// Check a sensor's current policy against an event (disabled/muted/private
// zones). Returns 1 when allowed, 0 when refused, -1 when the sensor is not
// in the registry.
int sensor_event_allowed(const SensorRegistry *r, const SensorEvent *ev);

// JSON roundtrip for the fast-memory store. to_json returns a malloc'd object
// string; from_json accepts one object span. Returns 0 on success.
char *sensor_event_to_json(const SensorEvent *ev);
int sensor_event_from_json(const char *json, size_t len, SensorEvent *out);

// Concise source-labelled one-liner for prompts/timelines, e.g.
// `camera "hall" [motion] conf=0.91: ...`. Resolves alias/kind from the
// registry, falling back to zone/sensor_id. Returns the bytes written or -1.
int sensor_event_prompt_note(const SensorRegistry *r, const SensorEvent *ev,
                             char *out, size_t cap);

#endif // KLLM_SENSOR_EVENT_H
