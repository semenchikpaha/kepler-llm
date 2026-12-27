// perception_worker.h — background tiered vision loop.
//
// Captures frames at ~1 fps through video_capture, gates heavy detectors with
// a cheap frame-difference check plus a heartbeat, runs YuNet only when the
// scene changed (or at the heartbeat), and runs SFace only when a stable track
// appears/changes. Tracks use IoU association with enter hysteresis (two
// consecutive detections) and a time-based exit. Results are published to
// presence.json as an atomic 0600 snapshot; raw frames are never stored.
#ifndef KLLM_PERCEPTION_WORKER_H
#define KLLM_PERCEPTION_WORKER_H

#include "perception_engine.h"

#include <stddef.h>

typedef struct {
    const char *source;          // NULL: KEPLER_VIDEO_SRC or "synthetic"
    int width, height, fps;      // capture geometry (default 640x480 @ 1 fps)
    int detect_interval_ms;      // min gap between motion-triggered runs (2000)
    int heartbeat_ms;            // forced detection interval without motion (5000)
    int exit_ms;                 // drop a track after this long unseen (2500)
    int enter_hits;              // consecutive detections to become stable (2)
    int embed_cooldown_ms;       // retry interval for unknown embeddings (8000)
    float score_threshold;       // YuNet score threshold (0.9; 0 = default)
    float nms_threshold;         // YuNet NMS IoU threshold (0.3; 0 = default)
    float motion_threshold;      // changed-pixel fraction for a motion trigger (0.01)
    float min_sharpness;         // aligned-face Laplacian variance gate (10; <0 = default)
    int min_face_size;           // minimum face bbox side in pixels (40)
    int publish_interval_ms;     // snapshot refresh interval (1000)
    int max_frames;              // >0: stop after this many captured frames (tests)
} PerceptionWorkerConfig;

typedef struct {
    int frames;
    int detect_runs;
    int motion_detects;
    int heartbeat_detects;
    int embeds;
    int embed_errors;
    int tracks_entered;
    int tracks_left;
} PerceptionWorkerStats;

typedef struct PerceptionWorker PerceptionWorker;

void perception_worker_config_defaults(PerceptionWorkerConfig *cfg);

// Start the loop. When `backend` is NULL the worker opens the installed ONNX
// heads itself (YuNet required, SFace optional) and owns them; a caller-supplied
// backend is borrowed and must stay valid until perception_worker_stop().
// Presence directory comes from KEPLER_PRESENCE_DIR or the kepler data dir.
PerceptionWorker *perception_worker_start(const PerceptionWorkerConfig *cfg,
                                          const PerceptionBackend *backend,
                                          char *err, size_t cap);
void perception_worker_stop(PerceptionWorker *w);

// Wait for max_frames completion, failure or stop (1 = finished, 0 = timeout).
int perception_worker_wait(PerceptionWorker *w, int timeout_ms);
int perception_worker_running(PerceptionWorker *w);
const char *perception_worker_error(PerceptionWorker *w);
void perception_worker_stats(PerceptionWorker *w,
                             PerceptionWorkerStats *out);

// Fraction of sampled pixels that changed by more than pixel_thresh (0..255)
// between two RGB24 frames; sample_stride >= 1.
float perception_frame_change(const unsigned char *prev,
                              const unsigned char *cur, int w, int h,
                              int sample_stride, int pixel_thresh);

#endif // KLLM_PERCEPTION_WORKER_H
