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

typedef struct {
    char alias[64];
    char source[512];
} CameraRoom;

static void camera_slice_trim(const char **start, const char **end) {
    const char *a = *start, *b = *end;
    while (a < b && (*a == ' ' || *a == '\t' || *a == '\r' || *a == '\n')) a++;
    while (b > a && (b[-1] == ' ' || b[-1] == '\t' || b[-1] == '\r' ||
                     b[-1] == '\n')) b--;
    *start = a;
    *end = b;
}

// Lowercase ASCII and Cyrillic, drop spaces/underscores/dashes: lets the
// model say "Room 4", "комната 4" or "room4" without retrying.
static void camera_norm_alias(const char *in, char *out, size_t cap) {
    size_t n = 0;
    const unsigned char *p = (const unsigned char *)(in ? in : "");
    while (*p && n + 2 < cap) {
        unsigned char c = *p;
        if (c == ' ' || c == '\t' || c == '_' || c == '-') { p++; continue; }
        if (c >= 'A' && c <= 'Z') {
            out[n++] = (char)(c - 'A' + 'a');
            p++;
        } else if (c == 0xD0 && p[1] >= 0x90 && p[1] <= 0xAF) {
            out[n++] = (char)0xD0;
            out[n++] = (char)(p[1] + 0x20);
            p += 2;
        } else if (c == 0xD0 && p[1] == 0x81) {
            out[n++] = (char)0xD1;
            out[n++] = (char)0x91;
            p += 2;
        } else if (c == 0xD0 && p[1] >= 0xB0 && p[1] <= 0xBF) {
            out[n++] = (char)0xD0;
            out[n++] = (char)p[1];
            p += 2;
        } else if (c == 0xD1 && p[1] >= 0x80 && p[1] <= 0x8F) {
            out[n++] = (char)0xD1;
            out[n++] = (char)p[1];
            p += 2;
        } else if (c == 0xD1 && p[1] == 0x91) {
            out[n++] = (char)0xD1;
            out[n++] = (char)0x91;
            p += 2;
        } else {
            out[n++] = (char)c;
            p++;
        }
    }
    out[n] = 0;
}

static int camera_registry_parse(const char *spec, CameraRoom *rooms, int max) {
    int n = 0;
    const char *p = spec ? spec : "";
    while (*p && n < max) {
        const char *e = p;
        while (*e && *e != ',' && *e != ';' && *e != '\n') e++;
        const char *eq = memchr(p, '=', (size_t)(e - p));
        if (eq) {
            const char *a = p, *ae = eq;
            const char *src = eq + 1, *se = e;
            camera_slice_trim(&a, &ae);
            camera_slice_trim(&src, &se);
            size_t alen = (size_t)(ae - a), slen = (size_t)(se - src);
            if (alen > 0 && slen > 0 && alen < sizeof rooms[n].alias &&
                slen < sizeof rooms[n].source) {
                memcpy(rooms[n].alias, a, alen);
                rooms[n].alias[alen] = 0;
                memcpy(rooms[n].source, src, slen);
                rooms[n].source[slen] = 0;
                n++;
            }
        }
        p = *e ? e + 1 : e;
    }
    return n;
}

// KEPLER_CAMERAS="room1=v4l2:/dev/video0,room4=synthetic" is the only way
// to name multiple sources; with it unset the single legacy default remains.
static int camera_registry_load(CameraRoom *rooms, int max) {
    const char *spec = getenv("KEPLER_CAMERAS");
    if (spec && *spec) return camera_registry_parse(spec, rooms, max);
    if (max <= 0) return 0;
    snprintf(rooms[0].alias, sizeof rooms[0].alias, "default");
    const char *src = getenv("KEPLER_VIDEO_SRC");
    snprintf(rooms[0].source, sizeof rooms[0].source, "%s",
             src && *src ? src : "synthetic");
    return 1;
}

static int camera_room_alias_eq(const char *alias, const char *key) {
    if (!strcmp(alias, key)) return 1;
    static const char *const prefixes[] = {
        "room", "camera", "cam", "комната", "камера"
    };
    size_t klen = strlen(key);
    for (size_t i = 0; i < sizeof prefixes / sizeof prefixes[0]; i++) {
        size_t pl = strlen(prefixes[i]);
        if (strncmp(alias, prefixes[i], pl) == 0 && alias[pl] &&
            strlen(alias + pl) == klen && !strcmp(alias + pl, key))
            return 1;
    }
    size_t alen = strlen(alias);
    if (alen > klen && !strcmp(alias + alen - klen, key)) {
        // "4" / "комната 4" can name alias "room4" only when unambiguous.
        int digit_key = key[0] >= '0' && key[0] <= '9';
        if (digit_key) return 1;
    }
    return 0;
}

static int camera_room_find(const CameraRoom *rooms, int n, const char *name) {
    if (!name || !*name) {
        for (int i = 0; i < n; i++) {
            char norm[96];
            camera_norm_alias(rooms[i].alias, norm, sizeof norm);
            if (!strcmp(norm, "default")) return i;
        }
        return n == 1 ? 0 : -1;
    }
    char key[96];
    camera_norm_alias(name, key, sizeof key);
    // Drop a leading Russian/English word so "комната 4" matches "room4".
    static const char *const words[] = { "комната", "камера", "room", "camera", "cam" };
    for (size_t w = 0; w < sizeof words / sizeof words[0]; w++) {
        size_t wl = strlen(words[w]);
        if (!strncmp(key, words[w], wl) && key[wl]) {
            memmove(key, key + wl, strlen(key + wl) + 1);
            break;
        }
    }
    if (!*key) return -1;
    int found = -1, matches = 0;
    for (int i = 0; i < n; i++) {
        char norm[96];
        camera_norm_alias(rooms[i].alias, norm, sizeof norm);
        if (camera_room_alias_eq(norm, key)) {
            found = i;
            matches++;
        }
    }
    return matches == 1 ? found : -1;
}

static void camera_rooms_join(const CameraRoom *rooms, int n, char *out,
                              size_t cap) {
    if (!out || !cap) return;
    out[0] = 0;
    size_t used = 0;
    for (int i = 0; i < n; i++) {
        int need = snprintf(out + used, cap - used, "%s%s",
                            used ? ", " : "", rooms[i].alias);
        if (need < 0 || (size_t)need >= cap - used) break;
        used += (size_t)need;
    }
}

char *agent_camera_rooms_listing(void) {
    CameraRoom rooms[CAMERA_MAX_ROOMS];
    int n = camera_registry_load(rooms, CAMERA_MAX_ROOMS);
    if (n == 1 && !strcmp(rooms[0].alias, "default")) return strdup("");
    char buf[CAMERA_MAX_ROOMS * 70];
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

int agent_tool_view_camera(const char *args, char **out) {
    if (out) *out = NULL;
    if (!out) return -1;

    CameraRoom rooms[CAMERA_MAX_ROOMS];
    int nr = camera_registry_load(rooms, CAMERA_MAX_ROOMS);
    if (nr <= 0) {
        *out = strdup("ERROR: no cameras configured; set KEPLER_CAMERAS "
                      "as alias=source entries.");
        return -1;
    }
    char *room_arg = agent_arg_dup(args, "room");
    if (!room_arg) room_arg = agent_arg_dup(args, "camera");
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
    int ri = camera_room_find(rooms, nr, explicit_room ? room_arg : NULL);
    if (ri < 0) {
        char avail[CAMERA_MAX_ROOMS * 70];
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
        *out = kl_asprintf("ERROR: camera capture failed: %s", video_error());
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
            else
                *out = kl_asprintf("ERROR: camera capture failed: %s",
                                   video_error());
            fail = 1;
            break;
        }
        after = meta.seq;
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
        camera_abort();
        return -1;
    }
    if (camera_finish_success(paths, made, out) != 0) {
        for (int i = 0; i < made; i++) {
            kl_file_remove(paths[i], NULL, 0);
            free(paths[i]);
        }
        free(paths);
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
        *out = strdup("ERROR: out of memory.");
        return -1;
    }
    *out = b.p;
    return 0;
}
