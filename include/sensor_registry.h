// sensor_registry.h — owner-controlled registry of sensors, zones and the
// zone adjacency graph.
//
// Sensors have a stable `sensor_id` independent of device nodes such as
// /dev/video0, so hotplug or reordering never changes the source identity
// carried by events. The registry is a local JSON store (mode 0600, encrypted
// at rest when an at-rest passphrase is active):
//   ~/.local/share/kepler/sensors/sensors.json  (KEPLER_SENSORS_DIR overrides)
//
// The registry also holds capture policy: mute/kill-switch per sensor,
// private zones (never captured/stored), raw retention TTL and health. The
// model-facing layer only needs aliases/kinds/zones; source paths stay a
// device-registry concern.
#ifndef KLLM_SENSOR_REGISTRY_H
#define KLLM_SENSOR_REGISTRY_H

#include <stddef.h>

#define SENSOR_SCHEMA 1
#define SENSOR_MAX 64
#define SENSOR_ZONE_LINKS_MAX 128
#define SENSOR_ID_MAX 64
#define SENSOR_KIND_MAX 24
#define SENSOR_ALIAS_MAX 64
#define SENSOR_ZONE_MAX 64
#define SENSOR_CAPS_MAX 128
#define SENSOR_PRIVATE_MAX 128
#define SENSOR_HEALTH_MAX 16
#define SENSOR_FILE_MAX (1u << 20)

typedef struct {
    char sensor_id[SENSOR_ID_MAX];
    char kind[SENSOR_KIND_MAX];      // camera, mic, motion, door, water, ...
    char alias[SENSOR_ALIAS_MAX];
    char zone[SENSOR_ZONE_MAX];
    char caps[SENSOR_CAPS_MAX];
    char private_zones[SENSOR_PRIVATE_MAX]; // comma-separated, "*" = all
    char health[SENSOR_HEALTH_MAX];  // ok, degraded, offline, unknown
    int muted;                       // kill-switch: no capture/events/raw
    int disabled;                    // administratively disabled
    int raw_ttl_sec;                 // 0 = raw snippets never retained
    long long last_seen_ms;          // wall clock of the last observation
} SensorInfo;

typedef struct {
    char a[SENSOR_ZONE_MAX];
    char b[SENSOR_ZONE_MAX];
} SensorZoneLink;

typedef struct {
    SensorInfo sensors[SENSOR_MAX];
    int nsensors;
    SensorZoneLink links[SENSOR_ZONE_LINKS_MAX];
    int nlinks;
} SensorRegistry;

// Directory / file paths (env override, else the kepler app data dir).
const char *sensors_dir(void);
const char *sensors_path(void);

// Load/save the registry. A missing file yields an empty registry and 0; a
// malformed file returns -1 with err filled.
int sensors_load(SensorRegistry *out, char *err, size_t cap);
int sensors_save(const SensorRegistry *r, char *err, size_t cap);

// Add a sensor. Empty sensor_id or last_seen_ms are generated/filled. The
// kind and alias must be non-empty; a missing zone defaults to "default".
// Returns the new index, or -1 with err filled (duplicate id, full registry,
// invalid fields).
int sensor_add(SensorRegistry *r, SensorInfo *s, char *err, size_t cap);
// Remove by sensor_id or alias. Returns 0 when removed, -1 when not found.
int sensor_remove(SensorRegistry *r, const char *id_or_alias);
// Find by exact sensor_id, else case-insensitive alias. Returns index or -1.
int sensor_find(const SensorRegistry *r, const char *id_or_alias);

// Declare two zones adjacent. `a == b` is ignored. Returns 0 when added,
// 1 when already linked, -1 on invalid input/full graph.
int sensor_zone_link(SensorRegistry *r, const char *a, const char *b);
// 1 when two zones are equal or linked (case-insensitive), 0 otherwise.
int sensor_zones_connected(const SensorRegistry *r, const char *a,
                           const char *b);
// Sensors whose zone is the same as, or adjacent to, the target sensor's
// zone. Excludes the target itself; no duplicates. Returns the count.
int sensor_neighbors(const SensorRegistry *r, const char *id_or_alias,
                     int *out, int max);

// 1 when the zone is private for this sensor (matches private_zones, or "*").
int sensor_zone_is_private(const SensorInfo *s, const char *zone);
// 1 when the sensor may not capture/emit events for `zone` (disabled, muted
// or private zone). A NULL/empty zone checks sensor-level policy only.
int sensor_is_muted(const SensorInfo *s, const char *zone);
// 1 when raw snippets may be retained for `zone` (not muted, raw_ttl_sec > 0,
// health not offline).
int sensor_allows_raw(const SensorInfo *s, const char *zone);
// Update health/last_seen (now_ms <= 0 uses the wall clock).
int sensor_mark_seen(SensorInfo *s, long long now_ms, const char *health);

#endif // KLLM_SENSOR_REGISTRY_H
