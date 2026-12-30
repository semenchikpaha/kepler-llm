// fast_memory.h — bounded short-lived event memory for the sentinel layer.
//
// Fast/episodic memory keeps recent sensor events with per-event TTL on disk
// so the sentinel and deliberator can look at "what just happened" across
// sensors and zones. It is a ring capped by count and size, purged lazily on
// every add and explicitly via fast_memory_purge(). The store is encrypted at
// rest when a passphrase is active and supports targeted forgetting.
//
// Store: ~/.local/share/kepler/fast-memory/events.json (KEPLER_FAST_MEMORY_DIR
// overrides the directory), mode 0600. Raw media is never stored here.
#ifndef KLLM_FAST_MEMORY_H
#define KLLM_FAST_MEMORY_H

#include "sensor_event.h"
#include <stddef.h>

#define FAST_MEMORY_SCHEMA 1
#define FAST_MEMORY_MAX_EVENTS 512
#define FAST_MEMORY_FILE_MAX (2u << 20)

const char *fast_memory_dir(void);
const char *fast_memory_path(void);

// Append one event, purging expired entries and trimming the oldest past the
// ring limit. `ttl_sec > 0` overrides ev->ttl_sec. Returns 0 on success.
int fast_memory_add(const SensorEvent *ev, int ttl_sec, char *err, size_t cap);
// Same, but evaluates expiry against an explicit `now_ms` (<=0 uses the wall
// clock). Deterministic simulators/sentinel pass the candidate event time so
// historical or virtual clocks behave identically to live ones.
int fast_memory_add_at(const SensorEvent *ev, int ttl_sec, long long now_ms,
                       char *err, size_t cap);

// Copy up to `max` newest non-expired events, oldest first. now_ms <= 0 uses
// the wall clock. Returns the count (0 for a missing store), or -1 on a
// malformed/unreadable store.
int fast_memory_read(SensorEvent *out, int max, long long now_ms, char *err,
                     size_t cap);

// Drop expired events from the store. *removed receives the count (optional).
int fast_memory_purge(long long now_ms, int *removed, char *err, size_t cap);

// Forget events matching all non-empty filters (sensor_id exact, type/zone
// case-insensitive). Empty filters match any. *removed receives the count.
int fast_memory_forget(const char *sensor_id, const char *type,
                       const char *zone, int *removed, char *err, size_t cap);

// Delete the whole fast-memory store.
int fast_memory_clear(char *err, size_t cap);

#endif // KLLM_FAST_MEMORY_H
