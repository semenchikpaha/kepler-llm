// fast_memory.c — see include/fast_memory.h.
#include "fast_memory.h"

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
    const char *env = getenv("KEPLER_FAST_MEMORY_DIR");
    if (env && *env) {
        snprintf(g_dir, sizeof g_dir, "%s", env);
    } else {
        char base[768];
        if (kl_platform_app_dir(KLLM_APPDIR_DATA, "kepler", base, sizeof base) != 0)
            snprintf(base, sizeof base, ".");
        snprintf(g_dir, sizeof g_dir, "%s/fast-memory", base);
    }
    snprintf(g_path, sizeof g_path, "%s/events.json", g_dir);
}

const char *fast_memory_dir(void) {
    build_paths();
    return g_dir;
}

const char *fast_memory_path(void) {
    build_paths();
    return g_path;
}

static int lock_store(void **lock_out, char *err, size_t cap) {
    char dir[1024];
    snprintf(dir, sizeof dir, "%s", fast_memory_dir());
    char derr[200] = "";
    if (dir[0] && kl_dir_create_p(dir, 0700, derr, sizeof derr) != 0) {
        if (err) snprintf(err, cap, "cannot create %s: %s", dir, derr);
        return -1;
    }
    char lockpath[1200];
    snprintf(lockpath, sizeof lockpath, "%s/fast-memory.lock", dir);
    char lerr[200] = "";
    void *lk = kl_file_lock(lockpath, 1, 0, lerr, sizeof lerr);
    if (!lk) {
        if (err) snprintf(err, cap, "cannot lock %s: %s", lockpath,
                          lerr[0] ? lerr : "lock failed");
        return -1;
    }
    *lock_out = lk;
    return 0;
}

static int parse_ll(KlJsonCur obj, const char *key, long long *out,
                    int required) {
    KlJsonCur v;
    if (!kl_json_member(obj, key, &v)) return required ? -1 : 0;
    kl_json_ws(&v);
    if (v.p >= v.e || !(*v.p == '-' || (*v.p >= '0' && *v.p <= '9')))
        return -1;
    *out = kl_json_ll(v);
    return 0;
}

// Load the whole store. Returns 0 on success (missing -> n=0), -1 on error.
static int load_events(SensorEvent *evs, int max, int *count, char *err,
                       size_t cap) {
    *count = 0;
    const char *path = fast_memory_path();
    if (!kl_file_exists(path)) return 0;
    char *text = NULL;
    size_t len = 0;
    char rerr[200] = "";
    if (kl_atrest_read_file(path, FAST_MEMORY_FILE_MAX, 0, &text, &len, rerr,
                            sizeof rerr) != 0) {
        if (err) snprintf(err, cap, "cannot read %s: %s", path,
                          rerr[0] ? rerr : "read failed");
        return -1;
    }
    KlJsonCur root = { text, text + len };
    long long schema = 0;
    int rc = -1;
    if (root.p < root.e && *root.p == '{' &&
        parse_ll(root, "schema", &schema, 1) == 0 &&
        schema == FAST_MEMORY_SCHEMA) {
        KlJsonCur arr;
        if (!kl_json_member(root, "events", &arr)) {
            rc = 0;
        } else if (arr.p < arr.e && *arr.p == '[') {
            KlJsonCur el;
            int got;
            rc = 0;
            while ((got = kl_json_arr_next(&arr, &el)) == 1) {
                if (*count >= max ||
                    sensor_event_from_json(el.p, (size_t)(el.e - el.p),
                                           &evs[*count]) != 0) {
                    rc = -1;
                    break;
                }
                (*count)++;
            }
            if (rc == 0 && got != 0) rc = -1;
        }
    }
    free(text);
    if (rc != 0 && err)
        snprintf(err, cap, "malformed fast memory store %s", path);
    return rc;
}

static void clear_expired_raw(SensorEvent *ev, long long now_ms) {
    if (!ev || !ev->raw_ref[0]) return;
    if (ev->raw_expires_ms > 0 && now_ms >= ev->raw_expires_ms) {
        ev->raw_ref[0] = 0;
        ev->raw_expires_ms = 0;
    }
}

static int write_events(const SensorEvent *evs, int n, char *err, size_t cap) {
    KlBuf o = {0};
    int rc = -1;
    if (kl_buf_addf(&o, "{\n  \"schema\": %d,\n  \"events\": [",
                    FAST_MEMORY_SCHEMA))
        goto done;
    for (int i = 0; i < n; i++) {
        char *js = sensor_event_to_json(&evs[i]);
        if (!js) goto done;
        int bad = kl_buf_s(&o, i ? ",\n    " : "\n    ") ||
                  kl_buf_s(&o, js);
        free(js);
        if (bad) goto done;
    }
    if (kl_buf_s(&o, n ? "\n  ]\n}\n" : "]\n}\n")) goto done;
    char werr[200] = "";
    rc = kl_atrest_write_file(fast_memory_path(), o.p ? o.p : "", o.n, 0600,
                              0, werr, sizeof werr);
    if (rc != 0 && err)
        snprintf(err, cap, "cannot save %s: %s", fast_memory_path(),
                 werr[0] ? werr : "write failed");
done:
    kl_buf_free(&o);
    if (rc != 0 && err && cap && !err[0])
        snprintf(err, cap, "fast memory: write failed");
    return rc;
}

int fast_memory_add(const SensorEvent *ev, int ttl_sec, char *err,
                    size_t cap) {
    return fast_memory_add_at(ev, ttl_sec, 0, err, cap);
}

int fast_memory_add_at(const SensorEvent *ev, int ttl_sec, long long now_ms,
                       char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!ev || !ev->sensor_id[0] || !ev->type[0]) {
        if (err) snprintf(err, cap, "invalid sensor event");
        return -1;
    }
    SensorEvent *evs = calloc(FAST_MEMORY_MAX_EVENTS, sizeof *evs);
    if (!evs) {
        if (err) snprintf(err, cap, "out of memory");
        return -1;
    }
    void *lk = NULL;
    if (lock_store(&lk, err, cap) != 0) {
        free(evs);
        return -1;
    }
    int n = 0;
    int rc = load_events(evs, FAST_MEMORY_MAX_EVENTS, &n, err, cap);
    if (rc != 0) {
        kl_file_unlock(lk);
        free(evs);
        return -1;
    }
    long long now = now_ms > 0 ? now_ms : kl_real_ms();
    int keep = 0;
    for (int i = 0; i < n; i++) {
        if (sensor_event_expired(&evs[i], now)) continue;
        clear_expired_raw(&evs[i], now);
        if (keep != i) evs[keep] = evs[i];
        keep++;
    }
    n = keep;
    SensorEvent copy = *ev;
    if (ttl_sec > 0) copy.ttl_sec = ttl_sec;
    else if (copy.ttl_sec <= 0) copy.ttl_sec = SENSOR_EVENT_DEFAULT_TTL_SEC;
    if (copy.wall_ms <= 0) copy.wall_ms = now;
    if (n >= FAST_MEMORY_MAX_EVENTS) {
        memmove(evs, evs + 1,
                (size_t)(FAST_MEMORY_MAX_EVENTS - 1) * sizeof *evs);
        n = FAST_MEMORY_MAX_EVENTS - 1;
    }
    evs[n++] = copy;
    rc = write_events(evs, n, err, cap);
    kl_file_unlock(lk);
    free(evs);
    return rc;
}

int fast_memory_read(SensorEvent *out, int max, long long now_ms, char *err,
                     size_t cap) {
    if (err && cap) err[0] = 0;
    if (!out || max <= 0) return -1;
    if (now_ms <= 0) now_ms = kl_real_ms();
    SensorEvent *evs = calloc(FAST_MEMORY_MAX_EVENTS, sizeof *evs);
    if (!evs) {
        if (err) snprintf(err, cap, "out of memory");
        return -1;
    }
    int n = 0;
    int rc = load_events(evs, FAST_MEMORY_MAX_EVENTS, &n, err, cap);
    if (rc != 0) {
        free(evs);
        return -1;
    }
    int keep = 0;
    for (int i = 0; i < n; i++) {
        if (sensor_event_expired(&evs[i], now_ms)) continue;
        clear_expired_raw(&evs[i], now_ms);
        if (keep != i) evs[keep] = evs[i];
        keep++;
    }
    n = keep;
    int start = n > max ? n - max : 0;
    int got = n - start;
    if (got > 0)
        memcpy(out, evs + start, (size_t)got * sizeof *out);
    free(evs);
    return got;
}

int fast_memory_purge(long long now_ms, int *removed, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (removed) *removed = 0;
    if (now_ms <= 0) now_ms = kl_real_ms();
    SensorEvent *evs = calloc(FAST_MEMORY_MAX_EVENTS, sizeof *evs);
    if (!evs) {
        if (err) snprintf(err, cap, "out of memory");
        return -1;
    }
    void *lk = NULL;
    if (lock_store(&lk, err, cap) != 0) {
        free(evs);
        return -1;
    }
    int n = 0;
    int rc = load_events(evs, FAST_MEMORY_MAX_EVENTS, &n, err, cap);
    if (rc != 0) {
        kl_file_unlock(lk);
        free(evs);
        return -1;
    }
    int keep = 0;
    for (int i = 0; i < n; i++) {
        if (sensor_event_expired(&evs[i], now_ms)) continue;
        clear_expired_raw(&evs[i], now_ms);
        if (keep != i) evs[keep] = evs[i];
        keep++;
    }
    int gone = n - keep;
    if (gone > 0) rc = write_events(evs, keep, err, cap);
    if (removed) *removed = gone;
    kl_file_unlock(lk);
    free(evs);
    return rc;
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

int fast_memory_forget(const char *sensor_id, const char *type,
                       const char *zone, int *removed, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (removed) *removed = 0;
    SensorEvent *evs = calloc(FAST_MEMORY_MAX_EVENTS, sizeof *evs);
    if (!evs) {
        if (err) snprintf(err, cap, "out of memory");
        return -1;
    }
    void *lk = NULL;
    if (lock_store(&lk, err, cap) != 0) {
        free(evs);
        return -1;
    }
    int n = 0;
    int rc = load_events(evs, FAST_MEMORY_MAX_EVENTS, &n, err, cap);
    if (rc != 0) {
        kl_file_unlock(lk);
        free(evs);
        return -1;
    }
    int keep = 0;
    for (int i = 0; i < n; i++) {
        int match = 1;
        if (sensor_id && *sensor_id && strcmp(evs[i].sensor_id, sensor_id) != 0)
            match = 0;
        if (type && *type && !ci_eq(evs[i].type, type)) match = 0;
        if (zone && *zone && !ci_eq(evs[i].zone, zone)) match = 0;
        if (match) continue;
        if (keep != i) evs[keep] = evs[i];
        keep++;
    }
    int gone = n - keep;
    if (gone > 0) rc = write_events(evs, keep, err, cap);
    if (removed) *removed = gone;
    kl_file_unlock(lk);
    free(evs);
    return rc;
}

int fast_memory_clear(char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    void *lk = NULL;
    if (lock_store(&lk, err, cap) != 0) return -1;
    int rc = 0;
    if (kl_file_exists(fast_memory_path())) {
        char rerr[200] = "";
        if (kl_file_remove(fast_memory_path(), rerr, sizeof rerr) != 0) {
            if (err) snprintf(err, cap, "cannot remove %s: %s",
                              fast_memory_path(), rerr);
            rc = -1;
        }
    }
    kl_file_unlock(lk);
    return rc;
}
