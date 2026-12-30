// sensor_policy.c — see include/sensor_policy.h.
#include "sensor_policy.h"

#include "kl_crypto.h"
#include "kl_json.h"
#include "kl_platform.h"
#include "kl_util.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static KL_THREAD_LOCAL char g_path[1100];

const char *sensor_policy_path(void) {
    snprintf(g_path, sizeof g_path, "%s/policy.json", sensors_dir());
    return g_path;
}

void sensor_policy_default(SensorPolicyConfig *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->schema = SENSOR_POLICY_SCHEMA;
    sentinel_policy_default(&out->sentinel);
    deliberator_policy_default(&out->deliberator);
    episode_policy_default(&out->episodes);
}

static int fail(char *err, size_t cap, const char *msg) {
    if (err && cap) snprintf(err, cap, "%s", msg);
    return -1;
}

static int has_ctl(const char *s) {
    if (!s) return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (*p < 0x20 || *p == 0x7f) return 1;
    return 0;
}

static int check_cstr(const char *s, size_t cap, const char *what,
                      char *err, size_t errcap) {
    if (strnlen(s, cap) >= cap) {
        snprintf(err, errcap, "%s is not NUL-terminated", what);
        return -1;
    }
    if (has_ctl(s)) {
        snprintf(err, errcap, "%s contains control characters", what);
        return -1;
    }
    return 0;
}

int sensor_policy_validate(const SensorPolicyConfig *cfg, char *err,
                           size_t cap) {
    if (err && cap) err[0] = 0;
    if (!cfg) return fail(err, cap, "sensor policy is missing");
    if (cfg->schema != SENSOR_POLICY_SCHEMA)
        return fail(err, cap, "unsupported sensor policy schema");
    const SentinelPolicy *s = &cfg->sentinel;
    if (!isfinite(s->min_confidence) || s->min_confidence < 0.01f ||
        s->min_confidence > 1.0f)
        return fail(err, cap, "min_confidence must be within 0.01..1.0");
    if (s->dedup_window_sec < 1 || s->dedup_window_sec > 86400)
        return fail(err, cap, "dedup_window_sec must be within 1..86400");
    if (s->neighbor_window_sec < 1 || s->neighbor_window_sec > 3600)
        return fail(err, cap, "neighbor_window_sec must be within 1..3600");
    if (s->fast_ttl_sec < 60 || s->fast_ttl_sec > 7 * 86400)
        return fail(err, cap, "fast_ttl_sec must be within 60..604800");
    unsigned int valid_mask =
        (1u << SENTINEL_CATEGORY_COUNT) - 1u;
    if (s->override_mask & ~valid_mask)
        return fail(err, cap, "category_actions has an unknown category");
    for (int i = 0; i < SENTINEL_CATEGORY_COUNT; i++) {
        if (!(s->override_mask & (1u << i))) continue;
        SentinelAction a = s->override_action[i];
        if (a != SENTINEL_DROP && a != SENTINEL_RECORD &&
            a != SENTINEL_ESCALATE)
            return fail(err, cap, "category_actions has an invalid action");
        const SentinelCategoryDef *def = sentinel_category_def(i);
        if (def && def->safety_critical && a != SENTINEL_ESCALATE) {
            snprintf(err, cap,
                     "safety-critical category %s must stay escalate",
                     def->name);
            return -1;
        }
    }
    const DeliberatorPolicy *d = &cfg->deliberator;
    if (check_cstr(d->owner_name, sizeof d->owner_name, "owner_name", err,
                   cap) != 0)
        return -1;
    if (check_cstr(d->contact_target, sizeof d->contact_target,
                   "contact_target", err, cap) != 0)
        return -1;
    if (!d->contact_target[0])
        return fail(err, cap, "contact_target cannot be empty");
    if (d->mic_capture_sec < 1 || d->mic_capture_sec > 60)
        return fail(err, cap, "mic_capture_sec must be within 1..60");
    if (!isfinite(d->user_confidence) || d->user_confidence < 0.01f ||
        d->user_confidence > 1.0f)
        return fail(err, cap, "user_confidence must be within 0.01..1.0");
    if (d->require_owner_match != 0 && d->require_owner_match != 1)
        return fail(err, cap, "require_owner_match must be true or false");
    const EpisodePolicy *e = &cfg->episodes;
    if (e->window_sec < 1 || e->window_sec > 86400)
        return fail(err, cap, "episode window_sec must be within 1..86400");
    if (e->min_age_sec < 0 || e->min_age_sec > 7 * 86400)
        return fail(err, cap,
                    "episode min_age_sec must be within 0..604800");
    if (strnlen(e->scope, sizeof e->scope) >= sizeof e->scope)
        return fail(err, cap, "episode scope is too long");
    if (!e->scope[0]) return fail(err, cap, "episode scope cannot be empty");
    if (has_ctl(e->scope))
        return fail(err, cap, "episode scope contains control characters");
    return 0;
}

// ---- minimal strict JSON value helpers ------------------------------------

static void trim_span(KlJsonCur *v) {
    kl_json_ws(v);
    while (v->e > v->p &&
           (v->e[-1] == ' ' || v->e[-1] == '\t' || v->e[-1] == '\n' ||
            v->e[-1] == '\r'))
        v->e--;
}

static int parse_int_val(KlJsonCur v, int *out) {
    trim_span(&v);
    char b[40];
    size_t n = (size_t)(v.e - v.p);
    if (n == 0 || n >= sizeof b) return -1;
    memcpy(b, v.p, n);
    b[n] = 0;
    char *end = NULL;
    errno = 0;
    long long x = strtoll(b, &end, 10);
    if (errno || end != b + n || x < INT_MIN || x > INT_MAX) return -1;
    *out = (int)x;
    return 0;
}

static int parse_double_val(KlJsonCur v, double *out) {
    trim_span(&v);
    char b[64];
    size_t n = (size_t)(v.e - v.p);
    if (n == 0 || n >= sizeof b) return -1;
    memcpy(b, v.p, n);
    b[n] = 0;
    char *end = NULL;
    errno = 0;
    double x = strtod(b, &end);
    if (errno || end != b + n || !isfinite(x)) return -1;
    *out = x;
    return 0;
}

static int parse_bool_val(KlJsonCur v, int *out) {
    trim_span(&v);
    size_t n = (size_t)(v.e - v.p);
    if (n == 4 && !memcmp(v.p, "true", 4)) {
        *out = 1;
        return 0;
    }
    if (n == 5 && !memcmp(v.p, "false", 5)) {
        *out = 0;
        return 0;
    }
    return -1;
}

static int parse_str_val(KlJsonCur v, char *out, size_t cap) {
    kl_json_ws(&v);
    if (v.p >= v.e || *v.p != '"') return -1;
    char *s = kl_json_str(&v);
    if (!s) return -1;
    kl_json_ws(&v);
    int ok = v.p == v.e;
    size_t n = strlen(s);
    if (n >= cap) ok = 0;
    if (ok) memcpy(out, s, n + 1);
    free(s);
    return ok ? 0 : -1;
}

// Iterate members of an object. Caller positions cur just after '{' and sets
// *first = 1. Returns 1 with malloc'd key/value span, 0 at '}', -1 malformed.
static int obj_next(KlJsonCur *cur, int *first, char **key, KlJsonCur *val) {
    kl_json_ws(cur);
    if (cur->p >= cur->e) return -1;
    if (*first) {
        if (*cur->p == '}') {
            cur->p++;
            return 0;
        }
        *first = 0;
    } else if (*cur->p == ',') {
        cur->p++;
        kl_json_ws(cur);
        if (cur->p >= cur->e || *cur->p == '}') return -1;
    } else if (*cur->p == '}') {
        cur->p++;
        return 0;
    } else {
        return -1;
    }
    if (*cur->p != '"') return -1;
    char *k = kl_json_str(cur);
    if (!k) return -1;
    kl_json_ws(cur);
    if (cur->p >= cur->e || *cur->p != ':') {
        free(k);
        return -1;
    }
    cur->p++;
    kl_json_ws(cur);
    const char *end = NULL;
    if (kl_json_skip(cur->p, cur->e, &end, 0)) {
        free(k);
        return -1;
    }
    val->p = cur->p;
    val->e = end;
    cur->p = end;
    *key = k;
    return 1;
}

static int is_object(KlJsonCur v) {
    kl_json_ws(&v);
    return v.p < v.e && *v.p == '{';
}

static int parse_category_actions_obj(KlJsonCur obj, SentinelPolicy *p,
                                      char *err, size_t cap) {
    KlJsonCur c = obj;
    kl_json_ws(&c);
    if (c.p >= c.e || *c.p != '{')
        return fail(err, cap, "category_actions must be an object");
    c.p++;
    int first = 1;
    for (;;) {
        char *key = NULL;
        KlJsonCur val;
        int rc = obj_next(&c, &first, &key, &val);
        if (rc < 0) return fail(err, cap, "malformed category_actions");
        if (rc == 0) break;
        char act[32];
        SentinelAction a;
        int ok = parse_str_val(val, act, sizeof act) == 0 &&
                 sentinel_action_from_name(act, &a) == 0 &&
                 sentinel_policy_set_override(p, key, a, err, cap) == 0;
        if (!ok) {
            if (!err || !*err) {
                if (err)
                    snprintf(err, cap, "invalid category_actions entry %s",
                             key);
            }
            free(key);
            return -1;
        }
        free(key);
    }
    kl_json_ws(&c);
    if (c.p != c.e) return fail(err, cap, "trailing data after category_actions");
    return 0;
}

static int parse_sentinel_obj(KlJsonCur obj, SentinelPolicy *p, char *err,
                              size_t cap) {
    if (!is_object(obj)) return fail(err, cap, "sentinel must be an object");
    KlJsonCur c = obj;
    c.p++;
    int first = 1;
    for (;;) {
        char *key = NULL;
        KlJsonCur val;
        int rc = obj_next(&c, &first, &key, &val);
        if (rc < 0) return fail(err, cap, "malformed sentinel policy");
        if (rc == 0) break;
        int bad = 0;
        if (!strcmp(key, "min_confidence")) {
            double d;
            if (parse_double_val(val, &d) != 0) bad = 1;
            else p->min_confidence = (float)d;
        } else if (!strcmp(key, "dedup_window_sec")) {
            bad = parse_int_val(val, &p->dedup_window_sec) != 0;
        } else if (!strcmp(key, "neighbor_window_sec")) {
            bad = parse_int_val(val, &p->neighbor_window_sec) != 0;
        } else if (!strcmp(key, "fast_ttl_sec")) {
            bad = parse_int_val(val, &p->fast_ttl_sec) != 0;
        } else if (!strcmp(key, "category_actions")) {
            int r = parse_category_actions_obj(val, p, err, cap);
            if (r != 0) {
                free(key);
                return -1;
            }
        }
        free(key);
        if (bad) return fail(err, cap, "malformed sentinel policy field");
    }
    kl_json_ws(&c);
    if (c.p != c.e) return fail(err, cap, "trailing data after sentinel policy");
    return 0;
}

static int parse_deliberator_obj(KlJsonCur obj, DeliberatorPolicy *p,
                                 char *err, size_t cap) {
    if (!is_object(obj)) return fail(err, cap, "deliberator must be an object");
    KlJsonCur c = obj;
    c.p++;
    int first = 1;
    for (;;) {
        char *key = NULL;
        KlJsonCur val;
        int rc = obj_next(&c, &first, &key, &val);
        if (rc < 0) return fail(err, cap, "malformed deliberator policy");
        if (rc == 0) break;
        int bad = 0;
        if (!strcmp(key, "owner_name")) {
            bad = parse_str_val(val, p->owner_name,
                                sizeof p->owner_name) != 0;
        } else if (!strcmp(key, "contact_target")) {
            bad = parse_str_val(val, p->contact_target,
                                sizeof p->contact_target) != 0;
        } else if (!strcmp(key, "mic_capture_sec")) {
            bad = parse_int_val(val, &p->mic_capture_sec) != 0;
        } else if (!strcmp(key, "user_confidence")) {
            double d;
            if (parse_double_val(val, &d) != 0) bad = 1;
            else p->user_confidence = (float)d;
        } else if (!strcmp(key, "require_owner_match")) {
            bad = parse_bool_val(val, &p->require_owner_match) != 0;
        }
        free(key);
        if (bad) return fail(err, cap, "malformed deliberator policy field");
    }
    kl_json_ws(&c);
    if (c.p != c.e)
        return fail(err, cap, "trailing data after deliberator policy");
    return 0;
}

static int parse_episodes_obj(KlJsonCur obj, EpisodePolicy *p, char *err,
                              size_t cap) {
    if (!is_object(obj)) return fail(err, cap, "episodes must be an object");
    KlJsonCur c = obj;
    c.p++;
    int first = 1;
    for (;;) {
        char *key = NULL;
        KlJsonCur val;
        int rc = obj_next(&c, &first, &key, &val);
        if (rc < 0) return fail(err, cap, "malformed episodes policy");
        if (rc == 0) break;
        int bad = 0;
        if (!strcmp(key, "window_sec")) {
            bad = parse_int_val(val, &p->window_sec) != 0;
        } else if (!strcmp(key, "min_age_sec")) {
            bad = parse_int_val(val, &p->min_age_sec) != 0;
        } else if (!strcmp(key, "scope")) {
            bad = parse_str_val(val, p->scope, sizeof p->scope) != 0;
        }
        free(key);
        if (bad) return fail(err, cap, "malformed episodes policy field");
    }
    kl_json_ws(&c);
    if (c.p != c.e) return fail(err, cap, "trailing data after episodes policy");
    return 0;
}

static int parse_policy_text(const char *text, size_t len,
                             SensorPolicyConfig *out, char *err, size_t cap) {
    SensorPolicyConfig cfg;
    sensor_policy_default(&cfg);
    KlJsonCur cur = { text, text + len };
    kl_json_ws(&cur);
    if (cur.p >= cur.e || *cur.p != '{')
        return fail(err, cap, "sensor policy must be a JSON object");
    cur.p++;
    int first = 1, have_schema = 0;
    for (;;) {
        char *key = NULL;
        KlJsonCur val;
        int rc = obj_next(&cur, &first, &key, &val);
        if (rc < 0) return fail(err, cap, "malformed sensor policy JSON");
        if (rc == 0) break;
        int r = 0;
        if (!strcmp(key, "schema")) {
            int schema = 0;
            if (parse_int_val(val, &schema) != 0)
                r = fail(err, cap, "malformed schema");
            else if (schema != SENSOR_POLICY_SCHEMA)
                r = fail(err, cap, "unsupported sensor policy schema");
            else
                have_schema = 1;
        } else if (!strcmp(key, "sentinel")) {
            r = parse_sentinel_obj(val, &cfg.sentinel, err, cap);
        } else if (!strcmp(key, "deliberator")) {
            r = parse_deliberator_obj(val, &cfg.deliberator, err, cap);
        } else if (!strcmp(key, "episodes")) {
            r = parse_episodes_obj(val, &cfg.episodes, err, cap);
        }
        free(key);
        if (r != 0) return -1;
    }
    kl_json_ws(&cur);
    if (cur.p != cur.e)
        return fail(err, cap, "trailing data after sensor policy JSON");
    if (!have_schema) return fail(err, cap, "missing sensor policy schema");
    if (sensor_policy_validate(&cfg, err, cap) != 0) return -1;
    *out = cfg;
    return 0;
}

static int write_json(KlBuf *o, const SensorPolicyConfig *c,
                      char *err, size_t cap) {
    const SentinelPolicy *s = &c->sentinel;
    const DeliberatorPolicy *d = &c->deliberator;
    const EpisodePolicy *e = &c->episodes;
    if (kl_buf_addf(o, "{\n  \"schema\": %d,\n  \"sentinel\": {\n"
                       "    \"min_confidence\": %.6g,\n"
                       "    \"dedup_window_sec\": %d,\n"
                       "    \"neighbor_window_sec\": %d,\n"
                       "    \"fast_ttl_sec\": %d,\n"
                       "    \"category_actions\": {",
                    SENSOR_POLICY_SCHEMA, (double)s->min_confidence,
                    s->dedup_window_sec, s->neighbor_window_sec,
                    s->fast_ttl_sec))
        return fail(err, cap, "sensor policy: out of memory");
    int first = 1;
    for (int i = 0; i < SENTINEL_CATEGORY_COUNT; i++) {
        if (!(s->override_mask & (1u << i))) continue;
        const SentinelCategoryDef *def = sentinel_category_def(i);
        if (!def) continue;
        if ((!first && kl_buf_s(o, ", ")) || kl_buf_s(o, "\"") ||
            kl_buf_s(o, def->name) || kl_buf_s(o, "\": \"") ||
            kl_buf_s(o, sentinel_action_name(s->override_action[i])) ||
            kl_buf_s(o, "\""))
            return fail(err, cap, "sensor policy: out of memory");
        first = 0;
    }
    if (kl_buf_s(o, "}\n  },\n  \"deliberator\": {\n    \"owner_name\": ") ||
        kl_json_quote(o, d->owner_name) ||
        kl_buf_s(o, ",\n    \"contact_target\": ") ||
        kl_json_quote(o, d->contact_target) ||
        kl_buf_addf(o, ",\n    \"mic_capture_sec\": %d,\n"
                       "    \"user_confidence\": %.6g,\n"
                       "    \"require_owner_match\": %s\n  },\n"
                       "  \"episodes\": {\n"
                       "    \"window_sec\": %d,\n"
                       "    \"min_age_sec\": %d,\n"
                       "    \"scope\": ",
                    d->mic_capture_sec, (double)d->user_confidence,
                    d->require_owner_match ? "true" : "false",
                    e->window_sec, e->min_age_sec) ||
        kl_json_quote(o, e->scope) || kl_buf_s(o, "\n  }\n}\n"))
        return fail(err, cap, "sensor policy: out of memory");
    return 0;
}

char *sensor_policy_to_json(const SensorPolicyConfig *cfg) {
    if (!cfg) return NULL;
    KlBuf b = {0};
    char err[128] = "";
    if (write_json(&b, cfg, err, sizeof err) != 0) {
        kl_buf_free(&b);
        return NULL;
    }
    if (!b.p) return strdup("{}");
    return b.p;
}

int sensor_policy_load(SensorPolicyConfig *out, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!out) return fail(err, cap, "sensor policy output required");
    sensor_policy_default(out);
    const char *path = sensor_policy_path();
    if (!kl_file_exists(path)) return 0;
    char *text = NULL;
    size_t len = 0;
    char rerr[200] = "";
    if (kl_atrest_read_file(path, SENSOR_POLICY_FILE_MAX, 0, &text, &len,
                            rerr, sizeof rerr) != 0) {
        if (err)
            snprintf(err, cap, "cannot read %s: %s", path,
                     rerr[0] ? rerr : "read failed");
        return -1;
    }
    if (memchr(text, 0, len)) {
        free(text);
        return fail(err, cap, "sensor policy contains NUL bytes");
    }
    char perr[256] = "";
    int rc = parse_policy_text(text, len, out, perr, sizeof perr);
    free(text);
    if (rc != 0) {
        if (err)
            snprintf(err, cap, "invalid sensor policy %s: %s", path,
                     perr[0] ? perr : "malformed JSON");
        return -1;
    }
    return 0;
}

int sensor_policy_save(const SensorPolicyConfig *cfg, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!cfg) return fail(err, cap, "sensor policy is missing");
    if (sensor_policy_validate(cfg, err, cap) != 0) return -1;
    char dir[1024];
    snprintf(dir, sizeof dir, "%s", sensors_dir());
    char lerr[200] = "";
    (void)kl_dir_create_p(dir, 0700, NULL, 0);
    char lockpath[1200];
    snprintf(lockpath, sizeof lockpath, "%s/policy.lock", dir);
    void *lk = kl_file_lock(lockpath, 1, 0, lerr, sizeof lerr);
    if (!lk) {
        if (err)
            snprintf(err, cap, "cannot lock %s: %s", lockpath,
                     lerr[0] ? lerr : "lock failed");
        return -1;
    }
    KlBuf o = {0};
    int rc = -1;
    if (write_json(&o, cfg, err, cap) == 0) {
        char werr[200] = "";
        rc = kl_atrest_write_file(sensor_policy_path(), o.p ? o.p : "", o.n,
                                  0600, 0, werr, sizeof werr);
        if (rc != 0 && err)
            snprintf(err, cap, "cannot save %s: %s", sensor_policy_path(),
                     werr[0] ? werr : "write failed");
    }
    kl_buf_free(&o);
    kl_file_unlock(lk);
    return rc;
}

// ---- model-facing structured tools ----------------------------------------

int sensor_policy_tool_get(char **out) {
    if (!out) return -1;
    *out = NULL;
    SensorPolicyConfig cfg;
    char err[256] = "";
    if (sensor_policy_load(&cfg, err, sizeof err) != 0) {
        *out = kl_asprintf("ERROR: %s",
                           err[0] ? err : "cannot load sensor policy");
        return -1;
    }
    *out = sensor_policy_to_json(&cfg);
    if (!*out) {
        *out = strdup("ERROR: out of memory");
        return -1;
    }
    return 0;
}

static int set_category_actions(SensorPolicyConfig *cfg, const char *spec,
                                char *err, size_t cap) {
    char buf[1024];
    if (strlen(spec) >= sizeof buf)
        return fail(err, cap, "category_actions is too long");
    snprintf(buf, sizeof buf, "%s", spec);
    char *save = NULL;
    for (char *tok = kl_strtok_r(buf, ", \t\r\n", &save); tok;
         tok = kl_strtok_r(NULL, ", \t\r\n", &save)) {
        char *eq = strchr(tok, '=');
        if (!eq) {
            snprintf(err, cap,
                     "category_actions expects category=action, got %s", tok);
            return -1;
        }
        *eq = 0;
        char *cat = tok, *act = eq + 1;
        while (*cat && isspace((unsigned char)*cat)) cat++;
        char *ce = cat + strlen(cat);
        while (ce > cat && isspace((unsigned char)ce[-1])) *--ce = 0;
        while (*act && isspace((unsigned char)*act)) act++;
        char *ae = act + strlen(act);
        while (ae > act && isspace((unsigned char)ae[-1])) *--ae = 0;
        SentinelAction a;
        if (!*cat || !*act || sentinel_action_from_name(act, &a) != 0) {
            snprintf(err, cap, "invalid category_actions entry %s=%s", cat,
                     act);
            return -1;
        }
        if (sentinel_policy_set_override(&cfg->sentinel, cat, a, err, cap) !=
            0)
            return -1;
    }
    return 0;
}

static int clear_category_actions(SensorPolicyConfig *cfg, const char *spec,
                                  char *err, size_t cap) {
    char buf[512];
    if (strlen(spec) >= sizeof buf)
        return fail(err, cap, "clear_category_actions is too long");
    snprintf(buf, sizeof buf, "%s", spec);
    char *save = NULL;
    for (char *tok = kl_strtok_r(buf, ", \t\r\n", &save); tok;
         tok = kl_strtok_r(NULL, ", \t\r\n", &save)) {
        if (!strcmp(tok, "all") || !strcmp(tok, "*")) {
            cfg->sentinel.override_mask = 0;
            continue;
        }
        if (sentinel_policy_clear_override(&cfg->sentinel, tok) != 0) {
            snprintf(err, cap, "unknown category %s", tok);
            return -1;
        }
    }
    return 0;
}

static int reset_policy(SensorPolicyConfig *cfg, const char *spec, char *err,
                        size_t cap) {
    char buf[128];
    if (strlen(spec) >= sizeof buf)
        return fail(err, cap, "reset value is too long");
    snprintf(buf, sizeof buf, "%s", spec);
    char *save = NULL;
    for (char *tok = kl_strtok_r(buf, ", \t\r\n", &save); tok;
         tok = kl_strtok_r(NULL, ", \t\r\n", &save)) {
        if (!strcmp(tok, "all")) {
            sensor_policy_default(cfg);
        } else if (!strcmp(tok, "sentinel")) {
            sentinel_policy_default(&cfg->sentinel);
        } else if (!strcmp(tok, "deliberator")) {
            deliberator_policy_default(&cfg->deliberator);
        } else if (!strcmp(tok, "episodes")) {
            episode_policy_default(&cfg->episodes);
        } else if (!strcmp(tok, "actions")) {
            cfg->sentinel.override_mask = 0;
        } else {
            snprintf(err, cap, "unknown reset section %s", tok);
            return -1;
        }
    }
    return 0;
}

int sensor_policy_tool_set(const char *args, char **out) {
    if (!out) return -1;
    *out = NULL;
    char err[256] = "";
    if (!args || !*args) {
        *out = strdup("ERROR: sensor_policy_set needs a JSON object");
        return -1;
    }
    SensorPolicyConfig cfg;
    if (sensor_policy_load(&cfg, err, sizeof err) != 0) {
        *out = kl_asprintf("ERROR: %s",
                           err[0] ? err : "cannot load sensor policy");
        return -1;
    }
    KlJsonCur c = { args, args + strlen(args) };
    kl_json_ws(&c);
    if (c.p >= c.e || *c.p != '{') {
        *out = strdup("ERROR: sensor_policy_set expects a JSON object");
        return -1;
    }
    c.p++;
    int first = 1, changes = 0, rc = 0;
    while (!rc) {
        char *key = NULL;
        KlJsonCur val;
        int r = obj_next(&c, &first, &key, &val);
        if (r < 0) {
            rc = fail(err, sizeof err, "malformed sensor_policy_set arguments");
            break;
        }
        if (r == 0) break;
        int ok = 1;
        if (!strcmp(key, "min_confidence")) {
            double d;
            if (parse_double_val(val, &d) != 0) ok = 0;
            else cfg.sentinel.min_confidence = (float)d;
        } else if (!strcmp(key, "dedup_window_sec")) {
            ok = parse_int_val(val, &cfg.sentinel.dedup_window_sec) == 0;
        } else if (!strcmp(key, "neighbor_window_sec")) {
            ok = parse_int_val(val, &cfg.sentinel.neighbor_window_sec) == 0;
        } else if (!strcmp(key, "fast_ttl_sec")) {
            ok = parse_int_val(val, &cfg.sentinel.fast_ttl_sec) == 0;
        } else if (!strcmp(key, "owner_name")) {
            ok = parse_str_val(val, cfg.deliberator.owner_name,
                               sizeof cfg.deliberator.owner_name) == 0;
        } else if (!strcmp(key, "contact_target")) {
            ok = parse_str_val(val, cfg.deliberator.contact_target,
                               sizeof cfg.deliberator.contact_target) == 0;
        } else if (!strcmp(key, "mic_capture_sec")) {
            ok = parse_int_val(val, &cfg.deliberator.mic_capture_sec) == 0;
        } else if (!strcmp(key, "user_confidence")) {
            double d;
            if (parse_double_val(val, &d) != 0) ok = 0;
            else cfg.deliberator.user_confidence = (float)d;
        } else if (!strcmp(key, "require_owner_match")) {
            ok = parse_bool_val(val, &cfg.deliberator.require_owner_match) ==
                 0;
        } else if (!strcmp(key, "episode_window_sec")) {
            ok = parse_int_val(val, &cfg.episodes.window_sec) == 0;
        } else if (!strcmp(key, "episode_min_age_sec")) {
            ok = parse_int_val(val, &cfg.episodes.min_age_sec) == 0;
        } else if (!strcmp(key, "episode_scope")) {
            ok = parse_str_val(val, cfg.episodes.scope,
                               sizeof cfg.episodes.scope) == 0;
        } else if (!strcmp(key, "category_actions") ||
                   !strcmp(key, "clear_category_actions") ||
                   !strcmp(key, "reset")) {
            char buf[1024];
            if (parse_str_val(val, buf, sizeof buf) != 0) {
                snprintf(err, sizeof err, "%s must be a string", key);
                ok = 0;
            } else if (!strcmp(key, "category_actions")) {
                ok = set_category_actions(&cfg, buf, err, sizeof err) == 0;
            } else if (!strcmp(key, "clear_category_actions")) {
                ok = clear_category_actions(&cfg, buf, err, sizeof err) == 0;
            } else {
                ok = reset_policy(&cfg, buf, err, sizeof err) == 0;
            }
        } else {
            snprintf(err, sizeof err, "unknown policy field \"%s\"", key);
            ok = 0;
        }
        free(key);
        if (!ok) {
            if (!err[0])
                snprintf(err, sizeof err, "invalid policy field value");
            rc = -1;
            break;
        }
        changes++;
    }
    if (!rc) {
        kl_json_ws(&c);
        if (c.p != c.e)
            rc = fail(err, sizeof err,
                      "trailing data after sensor_policy_set arguments");
        else if (!changes)
            rc = fail(err, sizeof err, "no policy fields provided");
        else if (sensor_policy_validate(&cfg, err, sizeof err) != 0)
            rc = -1;
        else if (sensor_policy_save(&cfg, err, sizeof err) != 0)
            rc = -1;
    }
    if (rc != 0) {
        *out = kl_asprintf("ERROR: %s",
                           err[0] ? err : "sensor policy update failed");
        return -1;
    }
    *out = sensor_policy_to_json(&cfg);
    if (!*out) {
        *out = strdup("ERROR: out of memory");
        return -1;
    }
    return 0;
}
