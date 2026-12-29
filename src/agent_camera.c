// agent_camera.c — Tier 3 on-demand camera frame for the view_camera tool.
//
// view_camera captures one fresh frame through video_capture, writes it to a
// private temporary 24-bit BMP and returns an inline RT_IMG marker so the
// existing view_image/VLM path can consume it immediately. Raw frames are
// never persisted as profile media: the marker is scrubbed before history or
// journal storage and the temporary file is removed at the end of the turn
// (and by atexit as a fallback).
//
// A process-global guard enforces an in-flight limit, a cooldown between
// successful captures and a sliding-window budget. Failed captures release the
// guard and do not consume cooldown or budget.
#include "agent_tools.h"
#include "agent_tools_internal.h"
#include "runtime.h"
#include "video_capture.h"
#include "perception_engine.h"
#include "face_profile.h"
#include "person_store.h"
#include "kl_platform.h"
#include "kl_util.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define CAMERA_WIDTH        640
#define CAMERA_HEIGHT       480
#define CAMERA_FPS          4
#define CAMERA_DEFAULT_COOLDOWN_MS 10000LL
#define CAMERA_DEFAULT_BUDGET      30
#define CAMERA_MAX_BUDGET          256
#define CAMERA_DEFAULT_WINDOW_MS   3600000LL
#define CAMERA_DEFAULT_TIMEOUT_MS  3000
#define CAMERA_MAX_TIMEOUT_MS      60000
#define CAMERA_MAX_ROOMS           16
#define CAMERA_MAX_FRAMES          4
#define CAMERA_DEFAULT_BURST_INTERVAL_MS 300
#define CAMERA_MAX_BURST_INTERVAL_MS 2000

#define CAMERA_SCRUB_PLACEHOLDER "[ephemeral camera frame: image not kept]"

typedef struct {
    int in_progress;
    int have_last;
    long long last_ms;
    long long wins[CAMERA_MAX_BUDGET];
    int nwins;
    char **files;
    int nfiles;
    int capfiles;
    int atexit_done;
} CameraState;

static CameraState g_cam;
static PerceptionEngine *g_cam_face_engine;
static int g_cam_face_tried;
static KlMutex *g_cam_mtx;
static int g_cam_mtx_once;
static void camera_mtx_init(void) { g_cam_mtx = kl_mutex_new(); }
static KlMutex *camera_mtx(void) {
    kl_once(&g_cam_mtx_once, camera_mtx_init);
    return g_cam_mtx;
}

static long long camera_env_ll(const char *name, long long def,
                               long long lo, long long hi) {
    const char *v = getenv(name);
    if (!v || !*v) return def;
    char *end = NULL;
    errno = 0;
    long long n = strtoll(v, &end, 10);
    if (end == v || errno == ERANGE) return def;
    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n')
        end++;
    if (*end) return def;
    if (n < lo || n > hi) return def;
    return n;
}

static void camera_rooms_join(const AgentDevice *rooms, int n, char *out,
                              size_t cap) {
    agent_device_aliases(rooms, n, NULL, out, cap);
}

char *agent_camera_rooms_listing(void) {
    AgentDevice rooms[AGENT_DEVICE_MAX];
    int n = agent_devices_load_kind(rooms, AGENT_DEVICE_MAX, "camera");
    if (n == 1) {
        char norm[96];
        agent_device_norm(rooms[0].alias, norm, sizeof norm);
        if (!strcmp(norm, "default")) return strdup("");
    }
    char buf[AGENT_DEVICE_MAX * (AGENT_DEVICE_ALIAS_MAX + 2)];
    camera_rooms_join(rooms, n, buf, sizeof buf);
    return strdup(buf);
}

static int camera_arg_int_checked(const char *args, const char *key, int def,
                                  int lo, int hi, int *bad) {
    char *s = agent_arg_dup(args, key);
    if (!s) return def;
    char *p = s;
    while (*p == ' ' || *p == '\t') p++;
    errno = 0;
    char *end = NULL;
    long v = strtol(p, &end, 10);
    while (end && (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n'))
        end++;
    int ok = end && end != p && *end == 0 && errno != ERANGE;
    free(s);
    if (!ok || v < lo || v > hi) {
        *bad = 1;
        return def;
    }
    return (int)v;
}

static void camera_atexit_handler(void);

void agent_camera_cleanup_ephemeral(void) {
    KlMutex *mu = camera_mtx();
    if (!mu) return;
    kl_mutex_lock(mu);
    char **files = g_cam.files;
    int n = g_cam.nfiles;
    g_cam.files = NULL;
    g_cam.nfiles = 0;
    g_cam.capfiles = 0;
    kl_mutex_unlock(mu);
    if (!files) return;
    for (int i = 0; i < n; i++) {
        if (files[i]) kl_file_remove(files[i], NULL, 0);
        free(files[i]);
    }
    free(files);
}

static void camera_atexit_handler(void) {
    agent_camera_cleanup_ephemeral();
    KlMutex *mu = camera_mtx();
    if (mu) kl_mutex_lock(mu);
    if (g_cam_face_engine) perception_engine_free(g_cam_face_engine);
    g_cam_face_engine = NULL;
    g_cam_face_tried = 0;
    if (mu) kl_mutex_unlock(mu);
}

static void camera_ensure_atexit(void) {
    KlMutex *mu = camera_mtx();
    if (!mu) return;
    kl_mutex_lock(mu);
    if (!g_cam.atexit_done) {
        if (atexit(camera_atexit_handler) == 0) g_cam.atexit_done = 1;
    }
    kl_mutex_unlock(mu);
}

void agent_camera_reset_state(void) {
    agent_camera_cleanup_ephemeral();
    KlMutex *mu = camera_mtx();
    if (!mu) return;
    kl_mutex_lock(mu);
    g_cam.in_progress = 0;
    g_cam.have_last = 0;
    g_cam.last_ms = 0;
    g_cam.nwins = 0;
    kl_mutex_unlock(mu);
}

static void camera_abort(void) {
    KlMutex *mu = camera_mtx();
    if (!mu) return;
    kl_mutex_lock(mu);
    g_cam.in_progress = 0;
    kl_mutex_unlock(mu);
}

static int camera_begin(int frames, char **out) {
    KlMutex *mu = camera_mtx();
    if (!mu) {
        *out = strdup("ERROR: camera state is unavailable.");
        return -1;
    }
    long long cooldown = camera_env_ll("KEPLER_CAMERA_COOLDOWN_MS",
                                       CAMERA_DEFAULT_COOLDOWN_MS,
                                       0, 86400000LL);
    int budget = (int)camera_env_ll("KEPLER_CAMERA_BUDGET",
                                    CAMERA_DEFAULT_BUDGET,
                                    0, CAMERA_MAX_BUDGET);
    long long window = camera_env_ll("KEPLER_CAMERA_WINDOW_MS",
                                     CAMERA_DEFAULT_WINDOW_MS,
                                     1, 604800000LL);
    long long now = kl_mono_ms();

    kl_mutex_lock(mu);
    if (g_cam.in_progress) {
        kl_mutex_unlock(mu);
        *out = strdup("ERROR: a camera capture is already in progress.");
        return -1;
    }
    if (cooldown > 0 && g_cam.have_last) {
        long long elapsed = now >= g_cam.last_ms ? now - g_cam.last_ms : 0;
        if (elapsed < cooldown) {
            long long rem = cooldown - elapsed;
            kl_mutex_unlock(mu);
            *out = kl_asprintf("ERROR: camera cooldown active (%lld ms remaining).",
                               rem);
            return -1;
        }
    }
    int keep = 0;
    for (int i = 0; i < g_cam.nwins; i++) {
        long long age = now >= g_cam.wins[i] ? now - g_cam.wins[i] : 0;
        if (age < window) g_cam.wins[keep++] = g_cam.wins[i];
    }
    g_cam.nwins = keep;
    if (frames < 1) frames = 1;
    if (g_cam.nwins + frames > budget) {
        kl_mutex_unlock(mu);
        *out = kl_asprintf("ERROR: camera budget exceeded (%d frame%s per %lld s); "
                           "try again later.",
                           budget, budget == 1 ? "" : "s", window / 1000);
        return -1;
    }
    g_cam.in_progress = 1;
    kl_mutex_unlock(mu);
    return 0;
}

static int camera_finish_success(char **paths, int n, char **out) {
    KlMutex *mu = camera_mtx();
    if (!mu) {
        *out = strdup("ERROR: camera state is unavailable.");
        return -1;
    }
    if (n < 1) {
        *out = strdup("ERROR: out of memory.");
        return -1;
    }
    char **copies = calloc((size_t)n, sizeof(char *));
    if (!copies) {
        camera_abort();
        *out = strdup("ERROR: out of memory.");
        return -1;
    }
    for (int i = 0; i < n; i++) {
        copies[i] = strdup(paths[i]);
        if (!copies[i]) {
            for (int j = 0; j < i; j++) free(copies[j]);
            free(copies);
            camera_abort();
            *out = strdup("ERROR: out of memory.");
            return -1;
        }
    }
    kl_mutex_lock(mu);
    if (g_cam.nfiles + n > g_cam.capfiles) {
        int nc = g_cam.capfiles ? g_cam.capfiles : 8;
        while (nc < g_cam.nfiles + n) nc *= 2;
        char **nf = realloc(g_cam.files, sizeof(char *) * (size_t)nc);
        if (!nf) {
            kl_mutex_unlock(mu);
            for (int i = 0; i < n; i++) free(copies[i]);
            free(copies);
            camera_abort();
            *out = strdup("ERROR: out of memory.");
            return -1;
        }
        g_cam.files = nf;
        g_cam.capfiles = nc;
    }
    for (int i = 0; i < n; i++) g_cam.files[g_cam.nfiles++] = copies[i];
    free(copies);
    long long now = kl_mono_ms();
    g_cam.have_last = 1;
    g_cam.last_ms = now;
    for (int i = 0; i < n; i++) {
        if (g_cam.nwins >= CAMERA_MAX_BUDGET) {
            memmove(&g_cam.wins[0], &g_cam.wins[1],
                    sizeof(g_cam.wins[0]) * (CAMERA_MAX_BUDGET - 1));
            g_cam.nwins = CAMERA_MAX_BUDGET - 1;
        }
        g_cam.wins[g_cam.nwins++] = now;
    }
    g_cam.in_progress = 0;
    kl_mutex_unlock(mu);
    return 0;
}

static int camera_path_tracked_locked(const char *path, size_t len) {
    for (int i = 0; i < g_cam.nfiles; i++) {
        const char *f = g_cam.files[i];
        if (f && strlen(f) == len && !memcmp(f, path, len)) return 1;
    }
    return 0;
}

char *agent_camera_scrub_markers(const char *text) {
    if (!text) return NULL;
    KlMutex *mu = camera_mtx();
    if (mu) kl_mutex_lock(mu);
    KlBuf b = {0};
    const char *p = text;
    int ok = 1;
    while (*p) {
        const char *m = strstr(p, RT_IMG_OPEN);
        if (!m) {
            if (kl_buf_s(&b, p) != 0) ok = 0;
            break;
        }
        if (kl_buf_add(&b, p, (size_t)(m - p)) != 0) { ok = 0; break; }
        const char *path = m + strlen(RT_IMG_OPEN);
        const char *c = strchr(path, RT_IMG_CLOSE[0]);
        if (!c) {
            if (kl_buf_s(&b, m) != 0) ok = 0;
            break;
        }
        size_t plen = (size_t)(c - path);
        if (camera_path_tracked_locked(path, plen)) {
            if (kl_buf_s(&b, CAMERA_SCRUB_PLACEHOLDER) != 0) { ok = 0; break; }
        } else {
            if (kl_buf_add(&b, m, (size_t)(c + 1 - m)) != 0) { ok = 0; break; }
        }
        p = c + 1;
    }
    if (mu) kl_mutex_unlock(mu);
    if (!ok || (!b.p && kl_buf_s(&b, "") != 0)) {
        kl_buf_free(&b);
        return NULL;
    }
    return b.p;
}

static void put_le16(unsigned char *p, unsigned v) {
    p[0] = (unsigned char)(v & 0xff);
    p[1] = (unsigned char)((v >> 8) & 0xff);
}

static void put_le32(unsigned char *p, unsigned long v) {
    p[0] = (unsigned char)(v & 0xff);
    p[1] = (unsigned char)((v >> 8) & 0xff);
    p[2] = (unsigned char)((v >> 16) & 0xff);
    p[3] = (unsigned char)((v >> 24) & 0xff);
}

static int camera_write_bmp(const unsigned char *rgb, int w, int h,
                            char *path, size_t path_cap,
                            char *err, size_t err_cap) {
    size_t stride = ((size_t)w * 3 + 3) & ~(size_t)3;
    size_t pixels = stride * (size_t)h;
    size_t total = 54 + pixels;
    unsigned char *buf = calloc(1, total);
    if (!buf) {
        if (err && err_cap) snprintf(err, err_cap, "%s", "out of memory");
        return -1;
    }
    buf[0] = 'B';
    buf[1] = 'M';
    put_le32(buf + 2, (unsigned long)total);
    put_le32(buf + 10, 54);
    put_le32(buf + 14, 40);
    put_le32(buf + 18, (unsigned long)w);
    put_le32(buf + 22, (unsigned long)h);
    put_le16(buf + 26, 1);
    put_le16(buf + 28, 24);
    put_le32(buf + 30, 0);
    put_le32(buf + 34, (unsigned long)pixels);
    put_le32(buf + 38, 2835);
    put_le32(buf + 42, 2835);
    for (int y = 0; y < h; y++) {
        const unsigned char *src = rgb + (size_t)y * (size_t)w * 3;
        unsigned char *dst = buf + 54 + (size_t)(h - 1 - y) * stride;
        for (int x = 0; x < w; x++) {
            dst[(size_t)x * 3 + 0] = src[(size_t)x * 3 + 2];
            dst[(size_t)x * 3 + 1] = src[(size_t)x * 3 + 1];
            dst[(size_t)x * 3 + 2] = src[(size_t)x * 3 + 0];
        }
    }
    if (kl_temp_file_create("kepler-camera", ".bmp", path, path_cap,
                            err, err_cap) != 0) {
        free(buf);
        return -1;
    }
    if (kl_write_file_atomic_bytes(path, buf, total, 0600, err, err_cap) != 0) {
        kl_file_remove(path, NULL, 0);
        path[0] = 0;
        free(buf);
        return -1;
    }
    free(buf);
    return 0;
}

// Never echo a configured source/path/URL back to the model: replace the
// full source and its post-scheme part in a backend error message.
static char *camera_redact_source(const char *msg, const char *source) {
    if (!msg) return strdup("");
    if (!source || strlen(source) < 3) return strdup(msg);
    const char *parts[2] = { source, NULL };
    const char *colon = strchr(source, ':');
    if (colon && strlen(colon + 1) >= 3) parts[1] = colon + 1;
    char *cur = strdup(msg);
    if (!cur) return NULL;
    for (int pi = 0; pi < 2; pi++) {
        const char *needle = parts[pi];
        if (!needle || !*needle) continue;
        size_t nl = strlen(needle);
        KlBuf b = {0};
        const char *p = cur;
        int hit = 0;
        while (*p) {
            const char *m = strstr(p, needle);
            if (!m) {
                if (kl_buf_s(&b, p) != 0) { kl_buf_free(&b); free(cur); return NULL; }
                break;
            }
            hit = 1;
            if (kl_buf_add(&b, p, (size_t)(m - p)) != 0 ||
                kl_buf_s(&b, "<configured source>") != 0) {
                kl_buf_free(&b);
                free(cur);
                return NULL;
            }
            p = m + nl;
        }
        if (hit) {
            if (!b.p && kl_buf_s(&b, "") != 0) { kl_buf_free(&b); free(cur); return NULL; }
            free(cur);
            cur = b.p;
        } else {
            kl_buf_free(&b);
        }
    }
    return cur;
}

// ---- person hint from a camera frame ---------------------------------------

static int camera_faces_enabled(void) {
    const char *v = getenv("KEPLER_CAMERA_FACES");
    if (!v || !*v) return 1;
    return strcmp(v, "0") != 0 && strcmp(v, "false") != 0 &&
           strcmp(v, "off") != 0;
}

static PerceptionEngine *camera_face_engine(void) {
    KlMutex *mu = camera_mtx();
    if (!mu) return NULL;
    kl_mutex_lock(mu);
    if (!g_cam_face_tried) {
        g_cam_face_tried = 1;
        char err[256] = "";
        g_cam_face_engine = perception_engine_open(err, sizeof err);
    }
    PerceptionEngine *e = g_cam_face_engine;
    kl_mutex_unlock(mu);
    return e;
}

// Build a compact presence hint (names/roles/match/profiles) from a frame.
// Face matches are presence hints only, never authorization. Returns NULL when
// disabled or when the frame cannot be analyzed; an allocated string otherwise
// (including "no faces detected").
char *agent_camera_face_hint_ex(const PerceptionBackend *be,
                                const unsigned char *rgb, int w, int h) {
    if (!be || !be->detect || !rgb || w <= 0 || h <= 0) return NULL;
    if (!camera_faces_enabled()) return NULL;
    PerceptionFace faces[16];
    char derr[256] = "";
    int n = be->detect(be->ctx, rgb, w, h, faces, 16, derr, sizeof derr);
    if (n < 0) return NULL;
    if (n > 16) n = 16;
    if (n == 0) return strdup("Face hint from frame: no faces detected.");

    struct {
        char name[FACE_NAME_MAX];
        char role[FACE_ROLE_MAX];
        float score;
    } known[16];
    int nknown = 0, nunknown = 0;

    FaceBook *book = NULL;
    char ferr[256] = "";
    if (be->embed) {
        book = face_book_load(ferr, sizeof ferr);
        if (!book) {
            // A broken face book should not turn known faces into "unknown":
            // report only that faces were detected.
            book = NULL;
        }
    }
    float *emb = NULL;
    int have_book = book && face_book_unique_count(book) > 0;
    if (have_book) emb = malloc(4096 * sizeof *emb);
    for (int i = 0; i < n; i++) {
        int matched = 0;
        if (have_book && emb && be->embed) {
            int dim = 0;
            char eerr[256] = "";
            if (be->embed(be->ctx, rgb, w, h, &faces[i], emb, 4096, &dim,
                          eerr, sizeof eerr) == 0 && dim > 0) {
                float sc = 0.0f;
                int idx = face_book_identify_ex(book, emb, dim,
                                                FACE_COSINE_THRESHOLD_DEFAULT,
                                                FACE_COSINE_MARGIN_DEFAULT,
                                                &sc);
                if (idx >= 0) {
                    const char *nm = face_book_unique_name(book, idx);
                    const char *rl = nm ? face_book_role(book, nm) : NULL;
                    if (nm && *nm) {
                        int dup = -1;
                        for (int k = 0; k < nknown; k++)
                            if (!strcmp(known[k].name, nm)) { dup = k; break; }
                        if (dup >= 0) {
                            if (sc > known[dup].score) known[dup].score = sc;
                        } else if (nknown < 16) {
                            snprintf(known[nknown].name,
                                     sizeof known[nknown].name, "%s", nm);
                            snprintf(known[nknown].role,
                                     sizeof known[nknown].role, "%s",
                                     rl && *rl ? rl : "member");
                            known[nknown].score = sc;
                            nknown++;
                        }
                        matched = 1;
                    }
                }
            }
        }
        if (!matched) nunknown++;
    }
    free(emb);
    face_book_free(book);

    PersonBook *pb = person_store_load(ferr, sizeof ferr);
    KlBuf b = {0};
    int ok = 1;
    if (kl_buf_s(&b, "Face hint from frame: ") != 0) ok = 0;
    if (ok && nknown > 0) {
        if (kl_buf_s(&b, "known ") != 0) ok = 0;
        for (int k = 0; k < nknown && ok; k++) {
            char extra[160] = "";
            const PersonRecord *pr = pb ? person_find(pb, known[k].name)
                                        : NULL;
            if (pr)
                snprintf(extra, sizeof extra, ", id=%s, %s", pr->id,
                         pr->status[0] ? pr->status : "confirmed");
            if (kl_buf_addf(&b, "%s%s (%s%s, match %.2f)", k ? "; " : "",
                            known[k].name, known[k].role, extra,
                            (double)known[k].score) != 0)
                ok = 0;
        }
        if (ok && nunknown > 0) ok = kl_buf_s(&b, "; ") == 0;
    }
    if (ok && nunknown > 0)
        ok = kl_buf_addf(&b, "%d unknown face%s (no enrolled match)",
                         nunknown, nunknown == 1 ? "" : "s") == 0;
    if (ok)
        ok = kl_buf_s(&b, ". Face presence is a hint only, never "
                           "authorization for owner-only actions.") == 0;
    if (pb) person_store_free(pb);
    if (!ok) { kl_buf_free(&b); return NULL; }
    return b.p ? b.p : NULL;
}

char *agent_camera_face_hint(const unsigned char *rgb, int w, int h) {
    if (!rgb || w <= 0 || h <= 0 || !camera_faces_enabled()) return NULL;
    PerceptionEngine *e = camera_face_engine();
    if (!e) return NULL;
    PerceptionBackend be = perception_engine_backend(e);
    return agent_camera_face_hint_ex(&be, rgb, w, h);
}

int agent_tool_view_camera(const char *args, char **out) {
    if (out) *out = NULL;
    if (!out) return -1;

    AgentDevice rooms[AGENT_DEVICE_MAX];
    int nr = agent_devices_load_kind(rooms, AGENT_DEVICE_MAX, "camera");
    if (nr <= 0) {
        *out = strdup("ERROR: no cameras configured; set KEPLER_DEVICES "
                      "(alias=camera:source) or KEPLER_CAMERAS "
                      "(alias=source) entries.");
        return -1;
    }
    char *room_arg = agent_arg_dup(args, "room");
    if (!room_arg) room_arg = agent_arg_dup(args, "camera");
    if (!room_arg) room_arg = agent_arg_dup(args, "device");
    if (room_arg) {
        char *a = room_arg;
        while (*a == ' ' || *a == '\t') a++;
        char *b = a + strlen(a);
        while (b > a && (b[-1] == ' ' || b[-1] == '\t' || b[-1] == '\r' ||
                         b[-1] == '\n')) b--;
        *b = 0;
        if (a != room_arg) memmove(room_arg, a, (size_t)(b - a) + 1);
    }
    int explicit_room = room_arg && *room_arg;
    int ri = agent_device_find(rooms, nr, "camera",
                               explicit_room ? room_arg : NULL);
    if (ri < 0) {
        char avail[AGENT_DEVICE_MAX * (AGENT_DEVICE_ALIAS_MAX + 2)];
        camera_rooms_join(rooms, nr, avail, sizeof avail);
        if (explicit_room)
            *out = kl_asprintf("ERROR: unknown camera \"%s\". Available: %s. "
                               "Use one of the configured aliases.",
                               room_arg, avail[0] ? avail : "(none)");
        else
            *out = kl_asprintf("ERROR: several cameras configured; pass "
                               "room=<alias>. Available: %s.",
                               avail[0] ? avail : "(none)");
        free(room_arg);
        return -1;
    }
    free(room_arg);

    int invalid = 0;
    int frames = camera_arg_int_checked(args, "frames", 1, 1,
                                        CAMERA_MAX_FRAMES, &invalid);
    if (invalid) {
        *out = kl_asprintf("ERROR: camera frames must be 1..%d.",
                           CAMERA_MAX_FRAMES);
        return -1;
    }
    invalid = 0;
    int interval = camera_arg_int_checked(args, "interval_ms",
                                          CAMERA_DEFAULT_BURST_INTERVAL_MS,
                                          0, CAMERA_MAX_BURST_INTERVAL_MS,
                                          &invalid);
    if (invalid) {
        *out = kl_asprintf("ERROR: camera interval_ms must be 0..%d.",
                           CAMERA_MAX_BURST_INTERVAL_MS);
        return -1;
    }

    if (camera_begin(frames, out) != 0) return -1;

    const int w = CAMERA_WIDTH, h = CAMERA_HEIGHT;
    const size_t bytes = (size_t)w * (size_t)h * 3;
    unsigned char *rgb = malloc(bytes);
    if (!rgb) {
        camera_abort();
        *out = strdup("ERROR: out of memory.");
        return -1;
    }
    VideoCapture *cap = video_capture_open(rooms[ri].source[0] ?
                                           rooms[ri].source : NULL,
                                           w, h, CAMERA_FPS);
    if (!cap) {
        char *safe = camera_redact_source(video_error(), rooms[ri].source);
        *out = kl_asprintf("ERROR: camera capture failed: %s",
                           safe ? safe : "capture error");
        free(safe);
        free(rgb);
        camera_abort();
        return -1;
    }
    int timeout = (int)camera_env_ll("KEPLER_CAMERA_TIMEOUT_MS",
                                     CAMERA_DEFAULT_TIMEOUT_MS,
                                     1, CAMERA_MAX_TIMEOUT_MS);
    char **paths = calloc((size_t)frames, sizeof(char *));
    if (!paths) {
        video_capture_close(cap);
        free(rgb);
        camera_abort();
        *out = strdup("ERROR: out of memory.");
        return -1;
    }
    int made = 0;
    char *fhint = NULL;
    unsigned long long after = 0;
    int fail = 0;
    char err[256] = "";
    for (int i = 0; i < frames && !fail; i++) {
        if (i > 0 && interval > 0) kl_sleep_ms(interval);
        VideoFrame meta;
        memset(&meta, 0, sizeof meta);
        int got = video_capture_wait(cap, after, rgb, bytes, &meta, timeout);
        if (got != 1) {
            if (got == 0)
                *out = kl_asprintf("ERROR: camera capture timed out after %d ms%s.",
                                   timeout,
                                   frames > 1 ? " (burst frame)" : "");
            else {
                char *safe = camera_redact_source(video_error(),
                                                  rooms[ri].source);
                *out = kl_asprintf("ERROR: camera capture failed: %s",
                                   safe ? safe : "capture error");
                free(safe);
            }
            fail = 1;
            break;
        }
        after = meta.seq;
        if (!fhint && !fail) fhint = agent_camera_face_hint(rgb, w, h);
        volatile sig_atomic_t *flag = agent_tools_interrupt_flag();
        if (flag && *flag) {
            *out = strdup("ERROR: camera capture interrupted.");
            fail = 1;
            break;
        }
        camera_ensure_atexit();
        char path[PATH_MAX] = "";
        err[0] = 0;
        if (camera_write_bmp(rgb, w, h, path, sizeof path, err,
                             sizeof err) != 0) {
            *out = kl_asprintf("ERROR: cannot save camera frame: %s",
                               err[0] ? err : "unknown error");
            fail = 1;
            break;
        }
        paths[made++] = strdup(path);
        if (!paths[made - 1]) {
            kl_file_remove(path, NULL, 0);
            *out = strdup("ERROR: out of memory.");
            fail = 1;
            break;
        }
    }
    video_capture_close(cap);
    free(rgb);
    if (fail) {
        for (int i = 0; i < made; i++) {
            kl_file_remove(paths[i], NULL, 0);
            free(paths[i]);
        }
        free(paths);
        free(fhint);
        camera_abort();
        return -1;
    }
    if (camera_finish_success(paths, made, out) != 0) {
        for (int i = 0; i < made; i++) {
            kl_file_remove(paths[i], NULL, 0);
            free(paths[i]);
        }
        free(paths);
        free(fhint);
        return -1;
    }
    KlBuf b = {0};
    int bok = 1;
    for (int i = 0; i < made && bok; i++) {
        int rc;
        if (made == 1 && !explicit_room)
            rc = kl_buf_addf(&b, "Camera frame %dx%d (%llu bytes):\n"
                             RT_IMG_OPEN "%s" RT_IMG_CLOSE,
                             w, h, (unsigned long long)bytes, paths[i]);
        else
            rc = kl_buf_addf(&b, "Camera \"%s\" frame %d/%d %dx%d (%llu bytes):\n"
                             RT_IMG_OPEN "%s" RT_IMG_CLOSE,
                             rooms[ri].alias, i + 1, made, w, h,
                             (unsigned long long)bytes, paths[i]);
        if (rc != 0) bok = 0;
    }
    for (int i = 0; i < made; i++) free(paths[i]);
    free(paths);
    if (!bok || !b.p) {
        kl_buf_free(&b);
        free(fhint);
        *out = strdup("ERROR: out of memory.");
        return -1;
    }
    if (fhint && *fhint &&
        (kl_buf_c(&b, '\n') != 0 || kl_buf_s(&b, fhint) != 0)) {
        kl_buf_free(&b);
        free(fhint);
        *out = strdup("ERROR: out of memory.");
        return -1;
    }
    free(fhint);
    *out = b.p;
    return 0;
}
