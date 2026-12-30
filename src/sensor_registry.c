// sensor_registry.c — see include/sensor_registry.h.
#include "sensor_registry.h"

#include "kl_crypto.h"
#include "kl_json.h"
#include "kl_platform.h"
#include "kl_util.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static KL_THREAD_LOCAL char g_dir[1024];
static KL_THREAD_LOCAL char g_path[1100];

static void build_paths(void) {
    const char *env = getenv("KEPLER_SENSORS_DIR");
    if (env && *env) {
        snprintf(g_dir, sizeof g_dir, "%s", env);
    } else {
        char base[768];
        if (kl_platform_app_dir(KLLM_APPDIR_DATA, "kepler", base, sizeof base) != 0)
            snprintf(base, sizeof base, ".");
        snprintf(g_dir, sizeof g_dir, "%s/sensors", base);
    }
    snprintf(g_path, sizeof g_path, "%s/sensors.json", g_dir);
}

const char *sensors_dir(void) {
    build_paths();
    return g_dir;
}

const char *sensors_path(void) {
    build_paths();
    return g_path;
}

static void trim_copy(const char *in, char *out, size_t cap) {
    if (!out || cap == 0) return;
    if (!in) { out[0] = 0; return; }
    while (*in && isspace((unsigned char)*in)) in++;
    const char *e = in + strlen(in);
    while (e > in && isspace((unsigned char)e[-1])) e--;
    size_t n = (size_t)(e - in);
    if (n >= cap) n = cap - 1;
    memmove(out, in, n);
    out[n] = 0;
}

static int valid_token(const char *s, size_t maxlen) {
    if (!s || !*s || strlen(s) > maxlen) return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (!(isalnum(*p) || *p == '_' || *p == '-' || *p == '.')) return 0;
    return 1;
}

static void lower_copy(const char *in, char *out, size_t cap) {
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)(in ? in : "");
         *p && n + 1 < cap; p++)
        out[n++] = (char)tolower(*p);
    out[n] = 0;
}

static int parse_int(KlJsonCur obj, const char *key, long long *out,
                     int required) {
    KlJsonCur v;
    if (!kl_json_member(obj, key, &v)) return required ? -1 : 0;
    kl_json_ws(&v);
    if (v.p >= v.e || !(*v.p == '-' || (*v.p >= '0' && *v.p <= '9')))
        return -1;
    *out = (long long)kl_json_double(v);
    return 0;
}

static int parse_bool(KlJsonCur obj, const char *key, int *out) {
    KlJsonCur v;
    if (!kl_json_member(obj, key, &v)) return 0;
    kl_json_ws(&v);
    if (v.p + 4 <= v.e && !memcmp(v.p, "true", 4)) *out = 1;
    else if (v.p + 5 <= v.e && !memcmp(v.p, "false", 5)) *out = 0;
    else return -1;
    return 0;
}

static void parse_str(KlJsonCur obj, const char *key, char *out, size_t cap) {
    out[0] = 0;
    KlJsonCur v;
    if (!kl_json_member(obj, key, &v)) return;
    char *s = kl_json_str(&v);
    if (!s) return;
    snprintf(out, cap, "%s", s);
    free(s);
}

static int parse_sensor(KlJsonCur obj, SensorInfo *s) {
    if (obj.p >= obj.e || *obj.p != '{') return -1;
    memset(s, 0, sizeof *s);
    long long v = 0;
    parse_str(obj, "sensor_id", s->sensor_id, sizeof s->sensor_id);
    parse_str(obj, "kind", s->kind, sizeof s->kind);
    parse_str(obj, "alias", s->alias, sizeof s->alias);
    parse_str(obj, "zone", s->zone, sizeof s->zone);
    parse_str(obj, "caps", s->caps, sizeof s->caps);
    parse_str(obj, "private_zones", s->private_zones, sizeof s->private_zones);
    parse_str(obj, "health", s->health, sizeof s->health);
    if (parse_bool(obj, "muted", &s->muted) != 0 ||
        parse_bool(obj, "disabled", &s->disabled) != 0 ||
        parse_int(obj, "raw_ttl_sec", &v, 0) != 0)
        return -1;
    if (v < 0) v = 0;
    if (v > 86400 * 365) v = 86400 * 365;
    s->raw_ttl_sec = (int)v;
    if (parse_int(obj, "last_seen_ms", &v, 0) != 0) return -1;
    s->last_seen_ms = v;
    if (!s->sensor_id[0] || !s->kind[0] || !s->alias[0]) return -1;
    if (!s->zone[0]) snprintf(s->zone, sizeof s->zone, "default");
    if (!s->health[0]) snprintf(s->health, sizeof s->health, "unknown");
    return 0;
}

static int parse_registry(const char *text, size_t len, SensorRegistry *out) {
    memset(out, 0, sizeof *out);
    KlJsonCur root = { text, text + len };
    if (root.p >= root.e || *root.p != '{') return -1;
    long long schema = 0;
    if (parse_int(root, "schema", &schema, 1) != 0 || schema != SENSOR_SCHEMA)
        return -1;
    KlJsonCur arr;
    if (kl_json_member(root, "sensors", &arr)) {
        if (arr.p >= arr.e || *arr.p != '[') return -1;
        KlJsonCur el;
        int got;
        while ((got = kl_json_arr_next(&arr, &el)) == 1) {
            if (out->nsensors >= SENSOR_MAX) return -1;
            if (parse_sensor(el, &out->sensors[out->nsensors]) != 0) return -1;
            out->nsensors++;
        }
        if (got != 0) return -1;
    }
    if (kl_json_member(root, "zone_links", &arr)) {
        if (arr.p >= arr.e || *arr.p != '[') return -1;
        KlJsonCur el;
        int got;
        while ((got = kl_json_arr_next(&arr, &el)) == 1) {
            if (out->nlinks >= SENSOR_ZONE_LINKS_MAX) return -1;
            if (el.p >= el.e || *el.p != '{') return -1;
            SensorZoneLink *l = &out->links[out->nlinks];
            memset(l, 0, sizeof *l);
            parse_str(el, "a", l->a, sizeof l->a);
            parse_str(el, "b", l->b, sizeof l->b);
            if (!l->a[0] || !l->b[0]) return -1;
            out->nlinks++;
        }
        if (got != 0) return -1;
    }
    return 0;
}

int sensors_load(SensorRegistry *out, char *err, size_t cap) {
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    if (err && cap) err[0] = 0;
    const char *path = sensors_path();
    if (!kl_file_exists(path)) return 0;
    char *text = NULL;
    size_t len = 0;
    char rerr[200] = "";
    if (kl_atrest_read_file(path, SENSOR_FILE_MAX, 0, &text, &len, rerr,
                            sizeof rerr) != 0) {
        if (err) snprintf(err, cap, "cannot read %s: %s", path,
                          rerr[0] ? rerr : "read failed");
        return -1;
    }
    int rc = parse_registry(text, len, out);
    free(text);
    if (rc != 0) {
        memset(out, 0, sizeof *out);
        if (err) snprintf(err, cap, "malformed sensor registry %s", path);
    }
    return rc;
}

static int write_registry_json(KlBuf *o, const SensorRegistry *r) {
    if (kl_buf_addf(o, "{\n  \"schema\": %d,\n  \"sensors\": [", SENSOR_SCHEMA))
        return -1;
    for (int i = 0; i < r->nsensors; i++) {
        const SensorInfo *s = &r->sensors[i];
        if (kl_buf_s(o, i ? ",\n    " : "\n    ") ||
            kl_buf_s(o, "{\"sensor_id\": ") || kl_json_quote(o, s->sensor_id) ||
            kl_buf_s(o, ", \"kind\": ") || kl_json_quote(o, s->kind) ||
            kl_buf_s(o, ", \"alias\": ") || kl_json_quote(o, s->alias) ||
            kl_buf_s(o, ", \"zone\": ") || kl_json_quote(o, s->zone) ||
            kl_buf_s(o, ", \"caps\": ") || kl_json_quote(o, s->caps) ||
            kl_buf_s(o, ", \"private_zones\": ") ||
            kl_json_quote(o, s->private_zones) ||
            kl_buf_s(o, ", \"health\": ") || kl_json_quote(o, s->health) ||
            kl_buf_addf(o, ", \"muted\": %s, \"disabled\": %s, "
                           "\"raw_ttl_sec\": %d, \"last_seen_ms\": %lld}",
                        s->muted ? "true" : "false",
                        s->disabled ? "true" : "false", s->raw_ttl_sec,
                        s->last_seen_ms))
            return -1;
    }
    if (kl_buf_s(o, r->nsensors ? "\n  ],\n  \"zone_links\": [" : "],\n  \"zone_links\": ["))
        return -1;
    for (int i = 0; i < r->nlinks; i++) {
        const SensorZoneLink *l = &r->links[i];
        if (kl_buf_s(o, i ? ",\n    " : "\n    ") ||
            kl_buf_s(o, "{\"a\": ") || kl_json_quote(o, l->a) ||
            kl_buf_s(o, ", \"b\": ") || kl_json_quote(o, l->b) ||
            kl_buf_s(o, "}"))
            return -1;
    }
    if (kl_buf_s(o, r->nlinks ? "\n  ]\n}\n" : "]\n}\n")) return -1;
    return 0;
}

int sensors_save(const SensorRegistry *r, char *err, size_t cap) {
    if (!r) return -1;
    if (err && cap) err[0] = 0;
    char dir[1024];
    snprintf(dir, sizeof dir, "%s", sensors_dir());
    char lerr[200] = "";
    (void)kl_dir_create_p(dir, 0700, NULL, 0);
    char lockpath[1200];
    snprintf(lockpath, sizeof lockpath, "%s/sensors.lock", dir);
    void *lk = kl_file_lock(lockpath, 1, 0, lerr, sizeof lerr);
    if (!lk) {
        if (err) snprintf(err, cap, "cannot lock %s: %s", lockpath,
                          lerr[0] ? lerr : "lock failed");
        return -1;
    }
    KlBuf o = {0};
    int rc = -1;
    if (write_registry_json(&o, r) == 0) {
        char werr[200] = "";
        rc = kl_atrest_write_file(sensors_path(), o.p ? o.p : "", o.n, 0600,
                                  0, werr, sizeof werr);
        if (rc != 0 && err)
            snprintf(err, cap, "cannot save %s: %s", sensors_path(),
                     werr[0] ? werr : "write failed");
    } else if (err) {
        snprintf(err, cap, "sensor registry: out of memory");
    }
    kl_buf_free(&o);
    kl_file_unlock(lk);
    return rc;
}

static int id_exists(const SensorRegistry *r, const char *id) {
    for (int i = 0; i < r->nsensors; i++)
        if (!strcmp(r->sensors[i].sensor_id, id)) return 1;
    return 0;
}

static int gen_sensor_id(const SensorRegistry *r, char *out, size_t cap) {
    for (int attempt = 0; attempt < 16; attempt++) {
        unsigned char b[6];
        if (kl_random_bytes(b, sizeof b) != 0) return -1;
        char id[SENSOR_ID_MAX];
        snprintf(id, sizeof id, "s-%02x%02x%02x%02x%02x%02x", b[0], b[1],
                 b[2], b[3], b[4], b[5]);
        if (!id_exists(r, id)) {
            snprintf(out, cap, "%s", id);
            return 0;
        }
    }
    return -1;
}

int sensor_add(SensorRegistry *r, SensorInfo *s, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!r || !s) return -1;
    if (r->nsensors >= SENSOR_MAX) {
        if (err) snprintf(err, cap, "sensor registry is full");
        return -1;
    }
    SensorInfo tmp = *s;
    trim_copy(tmp.kind, tmp.kind, sizeof tmp.kind);
    lower_copy(tmp.kind, tmp.kind, sizeof tmp.kind);
    trim_copy(tmp.alias, tmp.alias, sizeof tmp.alias);
    trim_copy(tmp.zone, tmp.zone, sizeof tmp.zone);
    trim_copy(tmp.sensor_id, tmp.sensor_id, sizeof tmp.sensor_id);
    if (!tmp.kind[0] || !valid_token(tmp.kind, SENSOR_KIND_MAX - 1)) {
        if (err) snprintf(err, cap, "invalid sensor kind");
        return -1;
    }
    if (!tmp.alias[0] || strlen(tmp.alias) >= SENSOR_ALIAS_MAX) {
        if (err) snprintf(err, cap, "invalid sensor alias");
        return -1;
    }
    if (!tmp.zone[0]) snprintf(tmp.zone, sizeof tmp.zone, "default");
    if (!tmp.health[0]) snprintf(tmp.health, sizeof tmp.health, "unknown");
    if (!tmp.sensor_id[0]) {
        if (gen_sensor_id(r, tmp.sensor_id, sizeof tmp.sensor_id) != 0) {
            if (err) snprintf(err, cap, "cannot generate sensor_id");
            return -1;
        }
    } else if (!valid_token(tmp.sensor_id, SENSOR_ID_MAX - 1)) {
        if (err) snprintf(err, cap, "invalid sensor_id");
        return -1;
    } else if (id_exists(r, tmp.sensor_id)) {
        if (err) snprintf(err, cap, "duplicate sensor_id %s", tmp.sensor_id);
        return -1;
    }
    if (tmp.raw_ttl_sec < 0) tmp.raw_ttl_sec = 0;
    if (tmp.last_seen_ms <= 0) tmp.last_seen_ms = kl_real_ms();
    int idx = r->nsensors++;
    r->sensors[idx] = tmp;
    if (s) *s = tmp;
    return idx;
}

static int ci_eq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

int sensor_find(const SensorRegistry *r, const char *id_or_alias) {
    if (!r || !id_or_alias || !*id_or_alias) return -1;
    char key[SENSOR_ALIAS_MAX * 2];
    trim_copy(id_or_alias, key, sizeof key);
    for (int i = 0; i < r->nsensors; i++)
        if (!strcmp(r->sensors[i].sensor_id, key)) return i;
    for (int i = 0; i < r->nsensors; i++)
        if (ci_eq(r->sensors[i].alias, key)) return i;
    return -1;
}

int sensor_remove(SensorRegistry *r, const char *id_or_alias) {
    int idx = sensor_find(r, id_or_alias);
    if (idx < 0) return -1;
    for (int i = idx; i + 1 < r->nsensors; i++)
        r->sensors[i] = r->sensors[i + 1];
    r->nsensors--;
    return 0;
}

int sensor_zone_link(SensorRegistry *r, const char *a, const char *b) {
    if (!r || !a || !b) return -1;
    char za[SENSOR_ZONE_MAX], zb[SENSOR_ZONE_MAX];
    trim_copy(a, za, sizeof za);
    trim_copy(b, zb, sizeof zb);
    if (!za[0] || !zb[0]) return -1;
    if (ci_eq(za, zb)) return 1;
    for (int i = 0; i < r->nlinks; i++) {
        if ((ci_eq(r->links[i].a, za) && ci_eq(r->links[i].b, zb)) ||
            (ci_eq(r->links[i].a, zb) && ci_eq(r->links[i].b, za)))
            return 1;
    }
    if (r->nlinks >= SENSOR_ZONE_LINKS_MAX) return -1;
    SensorZoneLink *l = &r->links[r->nlinks++];
    memset(l, 0, sizeof *l);
    snprintf(l->a, sizeof l->a, "%s", za);
    snprintf(l->b, sizeof l->b, "%s", zb);
    return 0;
}

int sensor_zones_connected(const SensorRegistry *r, const char *a,
                           const char *b) {
    if (!r || !a || !b) return 0;
    char za[SENSOR_ZONE_MAX], zb[SENSOR_ZONE_MAX];
    trim_copy(a, za, sizeof za);
    trim_copy(b, zb, sizeof zb);
    if (!za[0] || !zb[0]) return 0;
    if (ci_eq(za, zb)) return 1;
    for (int i = 0; i < r->nlinks; i++) {
        if ((ci_eq(r->links[i].a, za) && ci_eq(r->links[i].b, zb)) ||
            (ci_eq(r->links[i].a, zb) && ci_eq(r->links[i].b, za)))
            return 1;
    }
    return 0;
}

int sensor_neighbors(const SensorRegistry *r, const char *id_or_alias,
                     int *out, int max) {
    if (!r || !out || max <= 0) return 0;
    int self = sensor_find(r, id_or_alias);
    if (self < 0) return 0;
    int n = 0;
    for (int i = 0; i < r->nsensors && n < max; i++) {
        if (i == self) continue;
        if (!sensor_zones_connected(r, r->sensors[self].zone,
                                    r->sensors[i].zone))
            continue;
        int dup = 0;
        for (int k = 0; k < n; k++)
            if (out[k] == i) { dup = 1; break; }
        if (!dup) out[n++] = i;
    }
    return n;
}

int sensor_zone_is_private(const SensorInfo *s, const char *zone) {
    if (!s) return 0;
    if (!s->private_zones[0]) return 0;
    if (!zone || !*zone) return 0;
    char z[SENSOR_ZONE_MAX];
    trim_copy(zone, z, sizeof z);
    char list[SENSOR_PRIVATE_MAX];
    snprintf(list, sizeof list, "%s", s->private_zones);
    char *save = NULL;
    for (char *tok = kl_strtok_r(list, ",;", &save); tok;
         tok = kl_strtok_r(NULL, ",;", &save)) {
        char tz[SENSOR_ZONE_MAX];
        trim_copy(tok, tz, sizeof tz);
        if (!tz[0]) continue;
        if (!strcmp(tz, "*") || ci_eq(tz, z)) return 1;
    }
    return 0;
}

int sensor_is_muted(const SensorInfo *s, const char *zone) {
    if (!s) return 1;
    if (s->disabled || s->muted) return 1;
    if (zone && *zone && sensor_zone_is_private(s, zone)) return 1;
    return 0;
}

int sensor_allows_raw(const SensorInfo *s, const char *zone) {
    if (!s || sensor_is_muted(s, zone)) return 0;
    if (s->raw_ttl_sec <= 0) return 0;
    if (ci_eq(s->health, "offline")) return 0;
    return 1;
}

int sensor_mark_seen(SensorInfo *s, long long now_ms, const char *health) {
    if (!s) return -1;
    if (now_ms <= 0) now_ms = kl_real_ms();
    s->last_seen_ms = now_ms;
    if (health && *health) {
        char h[SENSOR_HEALTH_MAX];
        trim_copy(health, h, sizeof h);
        lower_copy(h, h, sizeof h);
        if (h[0]) snprintf(s->health, sizeof s->health, "%s", h);
    }
    return 0;
}
