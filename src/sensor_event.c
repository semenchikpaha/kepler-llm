// sensor_event.c — see include/sensor_event.h.
#include "sensor_event.h"

#include "kl_json.h"
#include "kl_platform.h"
#include "kl_util.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void copy_field(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = 0; return; }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

static void gen_event_id(char *out, size_t cap) {
    unsigned char b[8];
    if (kl_random_bytes(b, sizeof b) != 0) {
        snprintf(out, cap, "evt-%lld", kl_real_ms());
        return;
    }
    snprintf(out, cap, "evt-%02x%02x%02x%02x%02x%02x%02x%02x", b[0], b[1],
             b[2], b[3], b[4], b[5], b[6], b[7]);
}

void sensor_event_init(SensorEvent *ev, const SensorInfo *src,
                       const char *modality, const char *type,
                       float confidence) {
    if (!ev) return;
    memset(ev, 0, sizeof *ev);
    gen_event_id(ev->event_id, sizeof ev->event_id);
    if (src) {
        copy_field(ev->sensor_id, sizeof ev->sensor_id, src->sensor_id);
        copy_field(ev->zone, sizeof ev->zone, src->zone);
    }
    copy_field(ev->modality, sizeof ev->modality,
               modality && *modality ? modality : "unknown");
    copy_field(ev->type, sizeof ev->type,
               type && *type ? type : "observation");
    ev->wall_ms = kl_real_ms();
    ev->mono_ms = kl_platform_mono_ms();
    if (!isfinite(confidence)) confidence = 0.0f;
    if (confidence < 0.0f) confidence = 0.0f;
    if (confidence > 1.0f) confidence = 1.0f;
    ev->confidence = confidence;
    ev->ttl_sec = SENSOR_EVENT_DEFAULT_TTL_SEC;
}

int sensor_event_set_raw(SensorEvent *ev, const SensorInfo *src,
                         const char *ref, int raw_ttl_sec) {
    if (!ev) return -1;
    ev->raw_ref[0] = 0;
    ev->raw_expires_ms = 0;
    if (!ref || !*ref) return 0;
    if (!src || !sensor_allows_raw(src, ev->zone)) return -1;
    copy_field(ev->raw_ref, sizeof ev->raw_ref, ref);
    if (raw_ttl_sec <= 0) raw_ttl_sec = SENSOR_RAW_DEFAULT_TTL_SEC;
    if (src->raw_ttl_sec > 0 && raw_ttl_sec > src->raw_ttl_sec)
        raw_ttl_sec = src->raw_ttl_sec;
    long long base = ev->wall_ms > 0 ? ev->wall_ms : kl_real_ms();
    ev->raw_expires_ms = base + (long long)raw_ttl_sec * 1000LL;
    return 0;
}

int sensor_event_expired(const SensorEvent *ev, long long now_ms) {
    if (!ev || ev->wall_ms <= 0 || ev->ttl_sec <= 0) return 0;
    if (now_ms <= 0) now_ms = kl_real_ms();
    long long ttl_ms = (long long)ev->ttl_sec * 1000LL;
    if (now_ms < ev->wall_ms) return 0;
    return now_ms - ev->wall_ms >= ttl_ms;
}

int sensor_event_allowed(const SensorRegistry *r, const SensorEvent *ev) {
    if (!r || !ev) return 0;
    int idx = sensor_find(r, ev->sensor_id);
    if (idx < 0) return -1;
    const SensorInfo *s = &r->sensors[idx];
    return sensor_is_muted(s, ev->zone[0] ? ev->zone : s->zone) ? 0 : 1;
}

char *sensor_event_to_json(const SensorEvent *ev) {
    if (!ev) return NULL;
    KlBuf o = {0};
    if (kl_buf_s(&o, "{\"event_id\": ") || kl_json_quote(&o, ev->event_id) ||
        kl_buf_s(&o, ", \"sensor_id\": ") || kl_json_quote(&o, ev->sensor_id) ||
        kl_buf_s(&o, ", \"modality\": ") || kl_json_quote(&o, ev->modality) ||
        kl_buf_s(&o, ", \"type\": ") || kl_json_quote(&o, ev->type) ||
        kl_buf_addf(&o, ", \"wall_ms\": %lld, \"mono_ms\": %lld, "
                        "\"seq\": %llu, \"frame_id\": %llu, \"confidence\": %.4f",
                    ev->wall_ms, ev->mono_ms, ev->seq, ev->frame_id,
                    (double)(isfinite(ev->confidence) ? ev->confidence : 0.0f)) ||
        kl_buf_s(&o, ", \"zone\": ") || kl_json_quote(&o, ev->zone) ||
        kl_buf_s(&o, ", \"detail\": ") || kl_json_quote(&o, ev->detail) ||
        kl_buf_s(&o, ", \"raw_ref\": ") || kl_json_quote(&o, ev->raw_ref) ||
        kl_buf_addf(&o, ", \"raw_expires_ms\": %lld, \"ttl_sec\": %d}",
                    ev->raw_expires_ms, ev->ttl_sec)) {
        kl_buf_free(&o);
        return NULL;
    }
    return o.p;
}

static int read_num(KlJsonCur v, double *out) {
    kl_json_ws(&v);
    if (v.p >= v.e) return -1;
    if (!(*v.p == '-' || (*v.p >= '0' && *v.p <= '9'))) return -1;
    double d = kl_json_double(v);
    if (!isfinite(d)) return -1;
    *out = d;
    return 0;
}

static int read_ll(KlJsonCur obj, const char *key, long long *out,
                   int required) {
    KlJsonCur v;
    if (!kl_json_member(obj, key, &v)) return required ? -1 : 0;
    double d = 0;
    if (read_num(v, &d) != 0) return -1;
    *out = (long long)d;
    return 0;
}

static int read_str_into(KlJsonCur obj, const char *key, char *out, size_t cap,
                         int required) {
    out[0] = 0;
    KlJsonCur v;
    if (!kl_json_member(obj, key, &v)) return required ? -1 : 0;
    char *s = kl_json_str(&v);
    if (!s) return -1;
    copy_field(out, cap, s);
    free(s);
    return 0;
}

int sensor_event_from_json(const char *json, size_t len, SensorEvent *out) {
    if (!json || !out) return -1;
    memset(out, 0, sizeof *out);
    KlJsonCur root = { json, json + len };
    if (root.p >= root.e || *root.p != '{') return -1;
    if (read_str_into(root, "event_id", out->event_id, sizeof out->event_id,
                      1) != 0 ||
        read_str_into(root, "sensor_id", out->sensor_id, sizeof out->sensor_id,
                      1) != 0 ||
        read_str_into(root, "modality", out->modality, sizeof out->modality,
                      1) != 0 ||
        read_str_into(root, "type", out->type, sizeof out->type, 1) != 0 ||
        !out->event_id[0] || !out->sensor_id[0] || !out->modality[0] ||
        !out->type[0])
        return -1;
    if (read_ll(root, "wall_ms", &out->wall_ms, 1) != 0 ||
        read_ll(root, "mono_ms", &out->mono_ms, 0) != 0)
        return -1;
    long long v = 0;
    if (read_ll(root, "seq", &v, 0) == 0 && v >= 0) out->seq = (unsigned long long)v;
    if (read_ll(root, "frame_id", &v, 0) == 0 && v >= 0)
        out->frame_id = (unsigned long long)v;
    KlJsonCur cv;
    if (kl_json_member(root, "confidence", &cv)) {
        double d = 0;
        if (read_num(cv, &d) != 0) return -1;
        if (d < 0) d = 0;
        if (d > 1) d = 1;
        out->confidence = (float)d;
    }
    if (read_str_into(root, "zone", out->zone, sizeof out->zone, 0) != 0 ||
        read_str_into(root, "detail", out->detail, sizeof out->detail, 0) != 0 ||
        read_str_into(root, "raw_ref", out->raw_ref, sizeof out->raw_ref, 0) != 0)
        return -1;
    if (read_ll(root, "raw_expires_ms", &out->raw_expires_ms, 0) != 0)
        return -1;
    if (out->raw_expires_ms < 0) out->raw_expires_ms = 0;
    if (read_ll(root, "ttl_sec", &v, 0) != 0) return -1;
    if (v < 0) v = 0;
    if (v > 86400 * 3650LL) v = 86400 * 3650LL;
    out->ttl_sec = (int)v;
    return 0;
}

int sensor_event_prompt_note(const SensorRegistry *r, const SensorEvent *ev,
                             char *out, size_t cap) {
    if (!ev || !out || cap == 0) return -1;
    const SensorInfo *s = NULL;
    if (r) {
        int idx = sensor_find(r, ev->sensor_id);
        if (idx >= 0) s = &r->sensors[idx];
    }
    const char *kind = s && s->kind[0] ? s->kind : "sensor";
    const char *alias = s && s->alias[0] ? s->alias : ev->sensor_id;
    const char *zone = ev->zone[0] ? ev->zone : (s ? s->zone : "");
    int n;
    if (zone[0]) {
        n = snprintf(out, cap, "%s \"%s\" (%s) [%s] conf=%.2f", kind, alias,
                     zone, ev->type,
                     (double)(isfinite(ev->confidence) ? ev->confidence : 0.0f));
    } else {
        n = snprintf(out, cap, "%s \"%s\" [%s] conf=%.2f", kind, alias,
                     ev->type,
                     (double)(isfinite(ev->confidence) ? ev->confidence : 0.0f));
    }
    if (n < 0 || (size_t)n >= cap) return -1;
    size_t off = (size_t)n;
    if (ev->detail[0] && off + 2 < cap) {
        int m = snprintf(out + off, cap - off, ": %s", ev->detail);
        if (m < 0) return -1;
        off += (size_t)m;
        if (off >= cap) return (int)(cap - 1);
    }
    return (int)off;
}
