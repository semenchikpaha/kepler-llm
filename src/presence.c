// presence.c — see include/presence.h.
#include "presence.h"

#include "kl_json.h"
#include "kl_platform.h"
#include "kl_util.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PRESENCE_FILE_MAX (1u << 20)

static KL_THREAD_LOCAL char g_dir[1024];
static KL_THREAD_LOCAL char g_path[1100];
static KL_THREAD_LOCAL char g_events[1100];

static void build_paths(void) {
    const char *env = getenv("KEPLER_PRESENCE_DIR");
    if (env && *env) {
        snprintf(g_dir, sizeof g_dir, "%s", env);
    } else {
        char dir[768];
        if (kl_platform_app_dir(KLLM_APPDIR_DATA, "kepler", dir, sizeof dir) != 0)
            snprintf(dir, sizeof dir, ".");
        snprintf(g_dir, sizeof g_dir, "%s", dir);
    }
    snprintf(g_path, sizeof g_path, "%s/presence.json", g_dir);
    snprintf(g_events, sizeof g_events, "%s/presence-events.json", g_dir);
}

const char *presence_dir(void) {
    build_paths();
    return g_dir;
}

const char *presence_path(void) {
    build_paths();
    return g_path;
}

const char *presence_events_path(void) {
    build_paths();
    return g_events;
}

// ---- JSON helpers ----------------------------------------------------------

static void json_put_str(FILE *f, const char *s) {
    fputc('"', f);
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        switch (*p) {
        case '"': fputs("\\\"", f); break;
        case '\\': fputs("\\\\", f); break;
        case '\n': fputs("\\n", f); break;
        case '\r': fputs("\\r", f); break;
        case '\t': fputs("\\t", f); break;
        default:
            if (*p < 0x20) fprintf(f, "\\u%04x", *p);
            else fputc(*p, f);
        }
    }
    fputc('"', f);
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

static int read_int(KlJsonCur obj, const char *key, long long *out,
                    int required) {
    KlJsonCur v;
    if (!kl_json_member(obj, key, &v)) return required ? -1 : 0;
    double d;
    if (read_num(v, &d) != 0) return -1;
    *out = (long long)d;
    return 0;
}

static int read_float(KlJsonCur obj, const char *key, float *out) {
    KlJsonCur v;
    if (!kl_json_member(obj, key, &v)) return 0;
    double d;
    if (read_num(v, &d) != 0) return -1;
    *out = (float)d;
    return 0;
}

static int read_bool(KlJsonCur obj, const char *key, int *out) {
    KlJsonCur v;
    if (!kl_json_member(obj, key, &v)) return 0;
    kl_json_ws(&v);
    if (v.p >= v.e) return -1;
    if (v.p + 4 <= v.e && !memcmp(v.p, "true", 4)) *out = 1;
    else if (v.p + 5 <= v.e && !memcmp(v.p, "false", 5)) *out = 0;
    else return -1;
    return 0;
}

static void read_str(KlJsonCur obj, const char *key, char *out, size_t cap) {
    KlJsonCur v;
    out[0] = 0;
    if (!kl_json_member(obj, key, &v)) return;
    char *s = kl_json_str(&v);
    if (!s) return;
    snprintf(out, cap, "%s", s);
    free(s);
}

static char *read_whole(const char *path, size_t *len_out, char *err,
                        size_t cap) {
    char *text = NULL;
    size_t len = 0;
    char rerr[200] = "";
    if (kl_file_read_all(path, PRESENCE_FILE_MAX, 0, &text, &len, rerr,
                         sizeof rerr) != 0) {
        if (err) snprintf(err, cap, "cannot read %s: %s", path,
                          rerr[0] ? rerr : "read failed");
        return NULL;
    }
    const char *end = NULL;
    if (kl_json_skip(text, text + len, &end, 0) != 0) {
        if (err) snprintf(err, cap, "malformed JSON in %s", path);
        free(text);
        return NULL;
    }
    while (end < text + len &&
           (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r'))
        end++;
    if (end != text + len) {
        if (err) snprintf(err, cap, "malformed JSON (trailing data) in %s",
                          path);
        free(text);
        return NULL;
    }
    if (len_out) *len_out = len;
    return text;
}

// ---- snapshot --------------------------------------------------------------

static int parse_face(KlJsonCur obj, PresenceFace *f) {
    memset(f, 0, sizeof *f);
    long long v = 0;
    if (read_int(obj, "track", &v, 1) != 0) return -1;
    f->track = (int)v;
    if (read_bool(obj, "known", &f->known) != 0) return -1;
    read_str(obj, "name", f->name, sizeof f->name);
    read_str(obj, "role", f->role, sizeof f->role);
    if (read_float(obj, "score", &f->score) != 0 ||
        read_float(obj, "match_score", &f->match_score) != 0)
        return -1;
    KlJsonCur bbox;
    if (kl_json_member(obj, "bbox", &bbox)) {
        KlJsonCur it;
        double vals[4] = {0, 0, 0, 0};
        int n = 0;
        while (kl_json_arr_next(&bbox, &it) == 1) {
            if (n < 4 && read_num(it, &vals[n]) == 0) n++;
        }
        if (n == 4) {
            f->x = (float)vals[0]; f->y = (float)vals[1];
            f->w = (float)vals[2]; f->h = (float)vals[3];
        }
    }
    if (read_int(obj, "first_seen_ms", &v, 0) == 0 && v > 0)
        f->first_seen_ms = v;
    if (read_int(obj, "last_seen_ms", &v, 0) == 0 && v > 0)
        f->last_seen_ms = v;
    return 0;
}

static int parse_snapshot(const char *text, size_t len, PresenceSnapshot *out) {
    memset(out, 0, sizeof *out);
    KlJsonCur root = { text, text + len };
    if (root.p >= root.e || *root.p != '{') return -1;
    long long schema = 0;
    if (read_int(root, "schema", &schema, 1) != 0 || schema != PRESENCE_SCHEMA)
        return -1;
    KlJsonCur cam;
    if (kl_json_member(root, "camera", &cam) &&
        cam.p < cam.e && *cam.p == '{') {
        long long v = 0;
        read_bool(cam, "active", &out->camera.active);
        read_str(cam, "source", out->camera.source, sizeof out->camera.source);
        if (read_int(cam, "width", &v, 0) == 0) out->camera.width = (int)v;
        if (read_int(cam, "height", &v, 0) == 0) out->camera.height = (int)v;
        if (read_int(cam, "fps", &v, 0) == 0) out->camera.fps = (int)v;
        if (read_int(cam, "seq", &v, 0) == 0 && v >= 0)
            out->camera.seq = (unsigned long long)v;
        if (read_int(cam, "updated_ms", &v, 0) == 0)
            out->camera.updated_ms = v;
    }
    KlJsonCur faces;
    if (kl_json_member(root, "faces", &faces)) {
        if (faces.p >= faces.e || *faces.p != '[') return -1;
        KlJsonCur el;
        int got;
        while ((got = kl_json_arr_next(&faces, &el)) == 1) {
            if (out->nfaces >= PRESENCE_MAX_FACES) continue;
            if (parse_face(el, &out->faces[out->nfaces]) != 0) return -1;
            out->nfaces++;
        }
        if (got != 0) return -1;
    }
    KlJsonCur voice;
    if (kl_json_member(root, "voice", &voice)) {
        if (voice.p >= voice.e || *voice.p != '{') return -1;
        long long v = 0;
        read_bool(voice, "speaking", &out->voice.speaking);
        read_bool(voice, "identified", &out->voice.identified);
        read_str(voice, "name", out->voice.name, sizeof out->voice.name);
        read_str(voice, "role", out->voice.role, sizeof out->voice.role);
        read_float(voice, "score", &out->voice.score);
        if (read_int(voice, "updated_ms", &v, 0) == 0)
            out->voice.updated_ms = v;
    }
    return 0;
}

int presence_read(PresenceSnapshot *out, char *err, size_t cap) {
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    if (err && cap) err[0] = 0;
    const char *path = presence_path();
    if (!kl_file_exists(path)) return 0;
    size_t len = 0;
    char *text = read_whole(path, &len, err, cap);
    if (!text) return -1;
    int rc = parse_snapshot(text, len, out);
    free(text);
    if (rc != 0 && err && cap && !err[0])
        snprintf(err, cap, "malformed presence snapshot %s", path);
    return rc;
}

static float finite_or_zero(float v) {
    return isfinite(v) ? v : 0.0f;
}

static int write_snapshot_json(FILE *f, void *ctx) {
    const PresenceSnapshot *s = ctx;
    if (fprintf(f, "{\n  \"schema\": %d,\n  \"camera\": {\"active\": %s, "
                   "\"source\": ", PRESENCE_SCHEMA,
                s->camera.active ? "true" : "false") < 0)
        return -1;
    json_put_str(f, s->camera.source);
    if (fprintf(f, ", \"width\": %d, \"height\": %d, \"fps\": %d, "
                   "\"seq\": %llu, \"updated_ms\": %lld},\n",
                s->camera.width, s->camera.height, s->camera.fps,
                s->camera.seq, s->camera.updated_ms) < 0)
        return -1;
    if (fputs("  \"faces\": [", f) == EOF) return -1;
    for (int i = 0; i < s->nfaces; i++) {
        const PresenceFace *fc = &s->faces[i];
        if (fputs(i ? ",\n    " : "\n    ", f) == EOF) return -1;
        if (fprintf(f, "{\"track\": %d, \"known\": %s, \"name\": ",
                    fc->track, fc->known ? "true" : "false") < 0)
            return -1;
        json_put_str(f, fc->known ? fc->name : "");
        if (fputs(", \"role\": ", f) == EOF) return -1;
        json_put_str(f, fc->known ? fc->role : "");
        if (fprintf(f, ", \"score\": %.4f, \"match_score\": %.4f, "
                       "\"bbox\": [%.1f, %.1f, %.1f, %.1f], "
                       "\"first_seen_ms\": %lld, \"last_seen_ms\": %lld}",
                    (double)finite_or_zero(fc->score),
                    (double)finite_or_zero(fc->match_score),
                    (double)finite_or_zero(fc->x),
                    (double)finite_or_zero(fc->y),
                    (double)finite_or_zero(fc->w),
                    (double)finite_or_zero(fc->h), fc->first_seen_ms,
                    fc->last_seen_ms) < 0)
            return -1;
    }
    if (fputs(s->nfaces ? "\n  ],\n" : "],\n", f) == EOF) return -1;
    if (fprintf(f, "  \"voice\": {\"speaking\": %s, \"identified\": %s, "
                   "\"name\": ", s->voice.speaking ? "true" : "false",
                s->voice.identified ? "true" : "false") < 0)
        return -1;
    json_put_str(f, s->voice.name);
    if (fputs(", \"role\": ", f) == EOF) return -1;
    json_put_str(f, s->voice.role);
    if (fprintf(f, ", \"score\": %.4f, \"updated_ms\": %lld}\n}\n",
                (double)finite_or_zero(s->voice.score),
                s->voice.updated_ms) < 0)
        return -1;
    return 0;
}

static int ensure_dir_locked(const char *dir, const char *lockname,
                             void **lock_out, char *err, size_t cap) {
    if (dir[0]) kl_mkdir_p(dir);
    char lockpath[1200];
    snprintf(lockpath, sizeof lockpath, "%s/%s", dir, lockname);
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

static int save_snapshot_locked(const PresenceSnapshot *s, char *err,
                                size_t cap) {
    char werr[200] = "";
    if (kl_write_file_atomic_mode(presence_path(), write_snapshot_json,
                                  (void *)s, 0600, werr, sizeof werr) != 0) {
        if (err) snprintf(err, cap, "cannot save %s: %s", presence_path(),
                          werr[0] ? werr : "write failed");
        return -1;
    }
    return 0;
}

int presence_write_camera(const PresenceCamera *cam, const PresenceFace *faces,
                          int nfaces, char *err, size_t cap) {
    if (!cam) {
        if (err) snprintf(err, cap, "presence: no camera data");
        return -1;
    }
    if (!faces || nfaces < 0) nfaces = 0;
    if (nfaces > PRESENCE_MAX_FACES) nfaces = PRESENCE_MAX_FACES;
    char dir[1024];
    snprintf(dir, sizeof dir, "%s", presence_dir());
    void *lk = NULL;
    if (ensure_dir_locked(dir, "presence.lock", &lk, err, cap) != 0)
        return -1;
    PresenceSnapshot cur;
    if (presence_read(&cur, NULL, 0) != 0)
        memset(&cur, 0, sizeof cur);   // overwrite corrupt state explicitly
    cur.camera = *cam;
    cur.camera.updated_ms = kl_real_ms();
    cur.nfaces = nfaces;
    if (faces && nfaces > 0)
        memcpy(cur.faces, faces, (size_t)nfaces * sizeof *faces);
    int rc = save_snapshot_locked(&cur, err, cap);
    kl_file_unlock(lk);
    return rc;
}

int presence_write_voice(const PresenceVoice *voice, char *err, size_t cap) {
    if (!voice) {
        if (err) snprintf(err, cap, "presence: no voice data");
        return -1;
    }
    char dir[1024];
    snprintf(dir, sizeof dir, "%s", presence_dir());
    void *lk = NULL;
    if (ensure_dir_locked(dir, "presence.lock", &lk, err, cap) != 0)
        return -1;
    PresenceSnapshot cur;
    if (presence_read(&cur, NULL, 0) != 0)
        memset(&cur, 0, sizeof cur);
    cur.voice = *voice;
    cur.voice.updated_ms = kl_real_ms();
    int rc = save_snapshot_locked(&cur, err, cap);
    kl_file_unlock(lk);
    return rc;
}

int presence_is_fresh(const PresenceSnapshot *s, long long now_ms,
                      int fresh_ms) {
    if (!s || !s->camera.active) return 0;
    long long ts = s->camera.updated_ms;
    if (ts <= 0) return 0;
    if (fresh_ms <= 0) fresh_ms = PRESENCE_FRESH_MS;
    if (now_ms <= 0) now_ms = kl_real_ms();
    if (ts > now_ms + 2000) return 0;      // clearly in the future: suspicious
    return now_ms - ts <= fresh_ms;
}

static int presence_name_eq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

int presence_speaker_present(const PresenceSnapshot *s, long long now_ms,
                             const char *name) {
    if (!s || !name || !*name) return 0;
    if (now_ms <= 0) now_ms = kl_real_ms();
    if (s->voice.identified && s->voice.name[0] &&
        presence_name_eq(s->voice.name, name)) {
        long long ts = s->voice.updated_ms;
        if (ts > 0 && ts <= now_ms + 2000 &&
            now_ms - ts <= PRESENCE_VOICE_FRESH_MS)
            return 1;
    }
    if (presence_is_fresh(s, now_ms, PRESENCE_FRESH_MS)) {
        for (int i = 0; i < s->nfaces; i++)
            if (s->faces[i].known && s->faces[i].name[0] &&
                presence_name_eq(s->faces[i].name, name))
                return 1;
    }
    return 0;
}

// ---- per-turn note formatting (voice + face fusion) ------------------------

static void note_clean(const char *in, char *out, size_t cap) {
    if (!out || cap == 0) return;
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)(in ? in : "");
         *p && n + 1 < cap; p++) {
        unsigned char c = *p;
        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
        if (c < 0x20 || c == 0x7f) continue;
        out[n++] = (char)c;
    }
    out[n] = 0;
}

static size_t note_add(char *out, size_t cap, size_t off, const char *fmt, ...) {
    if (!out || cap == 0 || off >= cap - 1) return off;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + off, cap - off, fmt, ap);
    va_end(ap);
    if (n < 0) return off;
    if ((size_t)n >= cap - off) return cap - 1;
    return off + (size_t)n;
}

int presence_format_note(const PresenceSnapshot *s, long long now_ms,
                         const char *voice_name, const char *voice_role,
                         int voice_unmatched, char *out, size_t cap) {
    if (!out || !cap) return -1;
    out[0] = 0;
    if (!s) return -1;
    if (!presence_is_fresh(s, now_ms, PRESENCE_FRESH_MS)) return 0;

    char vname[PRESENCE_NAME_MAX], vrole[PRESENCE_ROLE_MAX];
    note_clean(voice_name, vname, sizeof vname);
    note_clean(voice_role && *voice_role ? voice_role : "member",
               vrole, sizeof vrole);

    const PresenceFace *uniq[PRESENCE_MAX_FACES];
    int nu = 0, unknown = 0;
    for (int i = 0; i < s->nfaces; i++) {
        const PresenceFace *f = &s->faces[i];
        if (!f->known || !f->name[0]) {
            unknown++;
            continue;
        }
        int seen = 0;
        for (int k = 0; k < nu; k++) {
            if (!strcmp(uniq[k]->name, f->name)) {
                if (f->match_score > uniq[k]->match_score) uniq[k] = f;
                seen = 1;
                break;
            }
        }
        if (!seen && nu < PRESENCE_MAX_FACES) uniq[nu++] = f;
    }

    size_t off = note_add(out, cap, 0, "[Camera presence: ");
    if (nu == 0 && unknown == 0) {
        off = note_add(out, cap, off, "no faces detected");
    } else {
        if (nu > 0) {
            off = note_add(out, cap, off, "visible known face%s: ",
                           nu == 1 ? "" : "s");
            for (int k = 0; k < nu; k++) {
                char nm[PRESENCE_NAME_MAX], rl[PRESENCE_ROLE_MAX];
                note_clean(uniq[k]->name, nm, sizeof nm);
                note_clean(uniq[k]->role[0] ? uniq[k]->role : "member",
                           rl, sizeof rl);
                if (k) off = note_add(out, cap, off, ", ");
                if (uniq[k]->match_score > 0.0f)
                    off = note_add(out, cap, off, "%s (%s, match %.2f)",
                                   nm, rl, (double)uniq[k]->match_score);
                else
                    off = note_add(out, cap, off, "%s (%s)", nm, rl);
            }
            if (unknown > 0) off = note_add(out, cap, off, "; ");
        }
        if (unknown > 0)
            off = note_add(out, cap, off,
                           "%d unknown face%s (no enrolled match)",
                           unknown, unknown == 1 ? "" : "s");
    }

    int vmatch = 0;
    for (int k = 0; k < nu; k++)
        if (vname[0] && !strcmp(uniq[k]->name, vname)) vmatch = 1;
    if (vname[0]) {
        if (vmatch)
            off = note_add(out, cap, off,
                           ". Voice speaker %s (%s) matches a visible face "
                           "(high confidence: speaking and present)",
                           vname, vrole);
        else
            off = note_add(out, cap, off,
                           ". Voice speaker %s (%s) has no matching visible "
                           "face; attribute speech by voice only",
                           vname, vrole);
        int other = unknown > 0;
        for (int k = 0; k < nu && !other; k++)
            if (strcmp(uniq[k]->name, vname)) other = 1;
        if (other)
            off = note_add(out, cap, off,
                           ". Other visible faces are different people "
                           "present; do not attribute this speech to them");
    } else if (voice_unmatched) {
        off = note_add(out, cap, off,
                       ". Voice input was heard but its speaker was not "
                       "identified; a visible face alone does not identify "
                       "the speaker");
    } else if (nu > 0 || unknown > 0) {
        off = note_add(out, cap, off,
                       ". No voice speaker on this turn; visible faces are "
                       "presence hints only - do not speak or act as them "
                       "without voice or typed input");
    }
    off = note_add(out, cap, off,
                   ". Face presence is a hint only, never authorization for "
                   "owner-only actions.]\n");
    (void)off;
    return 1;
}

// ---- event ring ------------------------------------------------------------

static int parse_events(const char *text, size_t len, PresenceEvent *ev,
                        int max, int *count) {
    *count = 0;
    KlJsonCur root = { text, text + len };
    if (root.p >= root.e || *root.p != '[') return -1;
    KlJsonCur el;
    int got;
    while ((got = kl_json_arr_next(&root, &el)) == 1) {
        if (*count >= max) continue;
        PresenceEvent e;
        memset(&e, 0, sizeof e);
        long long v = 0;
        if (read_int(el, "ts_ms", &v, 1) != 0) return -1;
        e.ts_ms = v;
        if (read_int(el, "track", &v, 0) == 0) e.track = (int)v;
        read_str(el, "type", e.type, sizeof e.type);
        read_str(el, "name", e.name, sizeof e.name);
        read_str(el, "role", e.role, sizeof e.role);
        ev[(*count)++] = e;
    }
    return got == 0 ? 0 : -1;
}

int presence_events_read(PresenceEvent *out, int max) {
    if (!out || max <= 0) return 0;
    const char *path = presence_events_path();
    if (!kl_file_exists(path)) return 0;
    size_t len = 0;
    char *text = read_whole(path, &len, NULL, 0);
    if (!text) return -1;
    PresenceEvent tmp[PRESENCE_MAX_EVENTS];
    int n = 0;
    int rc = parse_events(text, len, tmp, PRESENCE_MAX_EVENTS, &n);
    free(text);
    if (rc != 0) return -1;
    int k = 0;
    for (int i = n - 1; i >= 0 && k < max; i--) out[k++] = tmp[i];
    return k;
}

int presence_events_clear(void) {
    char dir[1024];
    snprintf(dir, sizeof dir, "%s", presence_dir());
    void *lk = NULL;
    char err[200];
    if (ensure_dir_locked(dir, "presence-events.lock", &lk, err, sizeof err) != 0)
        return -1;
    char werr[200];
    int rc = kl_write_file_atomic_bytes(presence_events_path(), "[]\n", 3,
                                        0600, werr, sizeof werr);
    kl_file_unlock(lk);
    return rc == 0 ? 0 : -1;
}

// The event ring writer uses the parsed array bounded by count.
typedef struct {
    const PresenceEvent *ev;
    int n;
} EventWriteCtx;

static int write_events(FILE *f, void *ctx) {
    const EventWriteCtx *w = ctx;
    if (fputs("[\n", f) == EOF) return -1;
    for (int i = 0; i < w->n; i++) {
        const PresenceEvent *e = &w->ev[i];
        if (fprintf(f, "  {\"ts_ms\": %lld, \"type\": ", e->ts_ms) < 0)
            return -1;
        json_put_str(f, e->type);
        if (fputs(", \"name\": ", f) == EOF) return -1;
        json_put_str(f, e->name);
        if (fputs(", \"role\": ", f) == EOF) return -1;
        json_put_str(f, e->role);
        if (fprintf(f, ", \"track\": %d}%s\n", e->track,
                    i + 1 < w->n ? "," : "") < 0)
            return -1;
    }
    if (fputs("]\n", f) == EOF) return -1;
    return 0;
}

int presence_event_add(const char *type, const char *name, const char *role,
                       int track) {
    if (!type || !*type) return -1;
    char dir[1024];
    snprintf(dir, sizeof dir, "%s", presence_dir());
    void *lk = NULL;
    char err[200];
    if (ensure_dir_locked(dir, "presence-events.lock", &lk, err, sizeof err) != 0)
        return -1;
    PresenceEvent ev[PRESENCE_MAX_EVENTS];
    int n = 0;
    const char *path = presence_events_path();
    if (kl_file_exists(path)) {
        size_t len = 0;
        char *text = read_whole(path, &len, NULL, 0);
        if (text) {
            if (parse_events(text, len, ev, PRESENCE_MAX_EVENTS, &n) != 0)
                n = 0;
            free(text);
        }
    }
    if (n >= PRESENCE_MAX_EVENTS) {
        memmove(ev, ev + 1,
                (size_t)(PRESENCE_MAX_EVENTS - 1) * sizeof *ev);
        n = PRESENCE_MAX_EVENTS - 1;
    }
    PresenceEvent *e = &ev[n++];
    memset(e, 0, sizeof *e);
    e->ts_ms = kl_real_ms();
    snprintf(e->type, sizeof e->type, "%s", type);
    snprintf(e->name, sizeof e->name, "%s", name ? name : "");
    snprintf(e->role, sizeof e->role, "%s", role ? role : "");
    e->track = track;
    EventWriteCtx w = { ev, n };
    char werr[200] = "";
    int rc = kl_write_file_atomic_mode(path, write_events, &w, 0600, werr,
                                       sizeof werr);
    kl_file_unlock(lk);
    return rc == 0 ? 0 : -1;
}
