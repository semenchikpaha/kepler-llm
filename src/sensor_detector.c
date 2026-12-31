// sensor_detector.c — see include/sensor_detector.h.
#include "sensor_detector.h"

#include "kl_platform.h"
#include "kl_util.h"
#include "presence.h"
#include "sensor_event.h"
#include "sensor_ingest.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

void sensor_detector_config_default(SensorDetectorConfig *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof *cfg);
    cfg->noise_mult = 2.5;
    cfg->abs_floor = 180.0;
    cfg->min_speech_ms = 200;
    cfg->hang_ms = 800;
    cfg->anomaly_rms = 9000.0;
    cfg->anomaly_mult = 8.0;
    cfg->anomaly_cooldown_ms = 10000;
    cfg->speech_confidence = 0.65f;
    cfg->anomaly_confidence = 0.90f;
}

void sensor_detector_state_init(SensorDetectorState *st) {
    if (!st) return;
    memset(st, 0, sizeof *st);
    sensor_detector_config_default(&st->cfg);
    st->noise = 40.0;
}

static int ci_eq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        char ca = *a++, cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb) return 0;
    }
    return *a == 0 && *b == 0;
}

static int kind_matches(const char *kind, const char *group) {
    if (!kind || !group) return 0;
    if (ci_eq(group, "camera") || ci_eq(group, "video")) {
        return ci_eq(kind, "camera") || ci_eq(kind, "video") ||
               ci_eq(kind, "webcam");
    }
    if (ci_eq(group, "mic") || ci_eq(group, "microphone")) {
        return ci_eq(kind, "mic") || ci_eq(kind, "microphone");
    }
    return ci_eq(kind, group);
}

int sensor_detector_find_any(const SensorRegistry *reg, const char *kind_group) {
    if (!reg || !kind_group || !*kind_group) return -1;
    for (int i = 0; i < reg->nsensors; i++)
        if (kind_matches(reg->sensors[i].kind, kind_group)) return i;
    return -1;
}

int sensor_detector_find_sensor(const SensorRegistry *reg,
                                const char *kind_group) {
    if (!reg || !kind_group || !*kind_group) return -1;
    for (int i = 0; i < reg->nsensors; i++) {
        const SensorInfo *s = &reg->sensors[i];
        if (!kind_matches(s->kind, kind_group)) continue;
        if (s->disabled) continue;
        if (sensor_is_muted(s, s->zone)) continue;
        return i;
    }
    return -1;
}

static const char *presence_event_type(const char *in, float *conf) {
    if (!in || !*in) return NULL;
    if (ci_eq(in, "face_recognized")) {
        *conf = 0.90f;
        return "face_recognized";
    }
    if (ci_eq(in, "person_entered")) {
        *conf = 0.85f;
        return "person_entered";
    }
    if (ci_eq(in, "person_left")) {
        *conf = 0.75f;
        return "person_left";
    }
    if (ci_eq(in, "camera_started")) {
        *conf = 0.50f;
        return "camera_started";
    }
    if (ci_eq(in, "camera_stopped")) {
        *conf = 0.50f;
        return "camera_stopped";
    }
    *conf = 0.60f;
    return in;
}

static int submit_event(const SensorInfo *sensor, const char *modality,
                        const char *type, float confidence, long long wall_ms,
                        long long mono_ms, unsigned long long seq,
                        const char *detail, char *err, size_t cap) {
    SensorEvent ev;
    sensor_event_init(&ev, sensor, modality, type, confidence);
    ev.wall_ms = wall_ms > 0 ? wall_ms : kl_real_ms();
    ev.mono_ms = mono_ms > 0 ? mono_ms : ev.wall_ms;
    ev.seq = seq;
    ev.frame_id = seq;
    if (detail && *detail)
        snprintf(ev.detail, sizeof ev.detail, "%s", detail);
    return sensor_ingest_submit(&ev, err, cap);
}

int sensor_detector_poll_presence(const SensorRegistry *reg,
                                  SensorDetectorState *st, long long now_ms,
                                  char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!reg || !st) {
        if (err && cap) snprintf(err, cap, "sensor detector: arguments required");
        return -1;
    }
    if (now_ms <= 0) now_ms = kl_real_ms();
    PresenceEvent pe[PRESENCE_MAX_EVENTS];
    int n = presence_events_read(pe, PRESENCE_MAX_EVENTS);
    if (n < 0) {
        if (err && cap) snprintf(err, cap, "presence events are unreadable");
        return -1;
    }
    if (!st->presence_anchored) {
        st->presence_anchored = 1;
        st->presence_last_ts = n > 0 ? pe[0].ts_ms : 0;
        st->presence_seen_last = 0;
        for (int i = 0; i < n; i++)
            if (pe[i].ts_ms == st->presence_last_ts) st->presence_seen_last++;
        return 0;
    }
    int idx = sensor_detector_find_sensor(reg, "camera");
    int submitted = 0;
    int same_ts_seen = 0;
    // presence_events_read returns newest first; replay oldest -> newest.
    for (int i = n - 1; i >= 0; i--) {
        const PresenceEvent *e = &pe[i];
        if (e->ts_ms < st->presence_last_ts) continue;
        if (e->ts_ms == st->presence_last_ts) {
            same_ts_seen++;
            if (same_ts_seen <= st->presence_seen_last) continue;
        }
        if (e->ts_ms == st->presence_last_ts)
            st->presence_seen_last++;
        else {
            st->presence_last_ts = e->ts_ms;
            st->presence_seen_last = 1;
            same_ts_seen = 1;
        }
        if (idx < 0) continue;
        float conf = 0.6f;
        const char *type = presence_event_type(e->type, &conf);
        if (!type) continue;
        char detail[SENSOR_DETAIL_MAX];
        size_t off = 0;
        detail[0] = 0;
        if (e->name[0]) {
            int w = snprintf(detail, sizeof detail, "name=%s", e->name);
            if (w > 0) off = (size_t)w < sizeof detail ? (size_t)w : sizeof detail - 1;
        }
        if (e->role[0] && off + 1 < sizeof detail) {
            int w = snprintf(detail + off, sizeof detail - off, "%srole=%s",
                             off ? " " : "", e->role);
            if (w > 0) off += (size_t)w;
            if (off >= sizeof detail) off = sizeof detail - 1;
        }
        if (e->track > 0 && off + 1 < sizeof detail) {
            int w = snprintf(detail + off, sizeof detail - off, "%strack=%d",
                             off ? " " : "", e->track);
            (void)w;
        }
        if (submit_event(&reg->sensors[idx], "video", type, conf,
                         e->ts_ms > 0 ? e->ts_ms : now_ms, now_ms,
                         ++st->seq, detail, err, cap) != 0)
            return -1;
        submitted++;
    }
    return submitted;
}

static double block_rms(const short *pcm, int n) {
    if (!pcm || n <= 0) return 0.0;
    double sum = 0.0;
    for (int i = 0; i < n; i++) sum += (double)pcm[i] * (double)pcm[i];
    return sqrt(sum / (double)n);
}

int sensor_detector_feed_pcm(const SensorRegistry *reg,
                             SensorDetectorState *st, const short *pcm, int n,
                             int rate, long long now_ms, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!reg || !st || !pcm || n <= 0 || rate <= 0) {
        if (err && cap) snprintf(err, cap, "sensor detector: invalid PCM input");
        return -1;
    }
    if (now_ms <= 0) now_ms = kl_real_ms();
    int idx = sensor_detector_find_sensor(reg, "mic");
    if (idx < 0) return 0;
    const SensorDetectorConfig *c = &st->cfg;
    double rms = block_rms(pcm, n);
    int ms = n * 1000 / rate;
    if (ms <= 0) ms = 1;
    double thr = st->noise * c->noise_mult;
    if (thr < c->abs_floor) thr = c->abs_floor;
    int loud = rms >= thr;
    if (!loud) st->noise = 0.95 * st->noise + 0.05 * rms;

    int submitted = 0;
    int anomaly = rms >= c->anomaly_rms &&
                  rms >= st->noise * c->anomaly_mult &&
                  (st->last_anomaly_ms <= 0 ||
                   now_ms - st->last_anomaly_ms >= c->anomaly_cooldown_ms);
    if (anomaly) {
        char detail[SENSOR_DETAIL_MAX];
        snprintf(detail, sizeof detail, "loud sound rms=%.0f threshold=%.0f",
                 rms, thr);
        if (submit_event(&reg->sensors[idx], "audio", "sound_anomaly",
                         c->anomaly_confidence, now_ms, now_ms, ++st->seq,
                         detail, err, cap) != 0)
            return -1;
        submitted++;
        st->last_anomaly_ms = now_ms;
        if (!st->active) {
            st->active = 1;
            st->active_anomaly = 1;
            st->quiet_ms = 0;
            st->candidate_ms = 0;
            st->peak_rms = rms;
        } else {
            st->active_anomaly = 1;
        }
    }

    if (!st->active) {
        if (loud) {
            st->candidate_ms += ms;
            if (st->candidate_ms >= c->min_speech_ms) {
                st->active = 1;
                st->active_anomaly = 0;
                st->quiet_ms = 0;
                st->peak_rms = rms;
                char detail[SENSOR_DETAIL_MAX];
                snprintf(detail, sizeof detail,
                         "speech detected rms=%.0f threshold=%.0f", rms, thr);
                if (submit_event(&reg->sensors[idx], "audio", "speech",
                                 c->speech_confidence, now_ms, now_ms,
                                 ++st->seq, detail, err, cap) != 0)
                    return -1;
                submitted++;
            }
        } else {
            st->candidate_ms = 0;
        }
    } else if (loud) {
        st->quiet_ms = 0;
        if (rms > st->peak_rms) st->peak_rms = rms;
    } else {
        st->quiet_ms += ms;
        if (st->quiet_ms >= c->hang_ms) {
            st->active = 0;
            st->active_anomaly = 0;
            st->candidate_ms = 0;
            st->quiet_ms = 0;
            st->peak_rms = 0.0;
        }
    }
    return submitted;
}
