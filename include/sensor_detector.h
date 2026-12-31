// sensor_detector.h — live reflex detectors for the sensor bus.
//
// Two hardware-facing detectors feed the same SensorEvent envelope and inbox
// used by `kepler sensor emit`:
//   * camera: tails presence_events (person_entered / face_recognized /
//     person_left / camera_*) and submits one SensorEvent per new ring entry;
//   * microphone: folds PCM blocks through a deterministic energy VAD and
//     submits `speech` on utterance start and `sound_anomaly` on an unusually
//     loud burst (with a cooldown).
//
// Both functions are pure with respect to hardware: the daemon's capture
// thread feeds PCM blocks and polls the presence ring. They never store raw
// audio/frames; only the short envelope + detail string enters the inbox.
// Muted, disabled and private-zone sensors are skipped, and a missing sensor
// of the matching kind is treated as disabled (opt-in registry).
#ifndef KLLM_SENSOR_DETECTOR_H
#define KLLM_SENSOR_DETECTOR_H

#include "sensor_registry.h"

#include <stddef.h>

typedef struct {
    double noise_mult;          // speech threshold multiplier over noise floor
    double abs_floor;           // absolute RMS floor for speech
    int min_speech_ms;          // voiced duration to report an utterance
    int hang_ms;                // silence that re-arms the utterance detector
    double anomaly_rms;         // absolute RMS for a loud burst
    double anomaly_mult;        // burst must also exceed noise * this
    long long anomaly_cooldown_ms;
    float speech_confidence;
    float anomaly_confidence;
} SensorDetectorConfig;

typedef struct {
    SensorDetectorConfig cfg;
    int presence_anchored;      // first poll anchors on the newest event
    long long presence_last_ts; // newest presence event timestamp already seen
    int presence_seen_last;     // events already seen at presence_last_ts
    unsigned long long seq;     // sequence/frame id shared by detectors
    // Microphone energy VAD / utterance state.
    double noise;
    int candidate_ms;           // current voiced run before an utterance
    int active;                 // inside a reported utterance/loud event
    int active_anomaly;         // active utterance started as loud anomaly
    int quiet_ms;               // trailing silence while active
    double peak_rms;
    long long last_anomaly_ms;
} SensorDetectorState;

void sensor_detector_config_default(SensorDetectorConfig *cfg);
// Initializes defaults and clears the cursor/VAD state.
void sensor_detector_state_init(SensorDetectorState *st);

// Find a sensor by kind group ("camera" matches camera/video/webcam, "mic"
// matches mic/microphone; any other value is matched literally).
// `sensor_detector_find_any` ignores policy; `find_sensor` skips disabled,
// muted and private-zone entries (the kill-switch). Returns an index or -1.
int sensor_detector_find_any(const SensorRegistry *reg, const char *kind_group);
int sensor_detector_find_sensor(const SensorRegistry *reg,
                                const char *kind_group);

// Read the presence event ring and submit every event newer than the cursor
// as a SensorEvent through sensor_ingest_submit(). The first call anchors on
// the newest ring entry (or 0 on an empty ring) so a daemon restart does not
// replay stale presence. Returns the number of events submitted (0..), or -1
// with err filled on store/read errors.
int sensor_detector_poll_presence(const SensorRegistry *reg,
                                  SensorDetectorState *st, long long now_ms,
                                  char *err, size_t cap);

// Feed one 16-bit mono PCM block (any size; `rate` Hz). Energy above the
// adaptive noise threshold arms after min_speech_ms and submits one `speech`
// event; an RMS above anomaly_rms/anomaly_mult submits `sound_anomaly`
// (at most once per cooldown). Returns the number of events submitted, or -1
// with err filled when writing to the inbox fails.
int sensor_detector_feed_pcm(const SensorRegistry *reg,
                             SensorDetectorState *st, const short *pcm, int n,
                             int rate, long long now_ms, char *err, size_t cap);

#endif // KLLM_SENSOR_DETECTOR_H
