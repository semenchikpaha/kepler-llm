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

static int camera_begin(char **out) {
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
    if (g_cam.nwins >= budget) {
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

static int camera_finish_success(const char *path, char **out) {
    KlMutex *mu = camera_mtx();
    if (!mu) {
        *out = strdup("ERROR: camera state is unavailable.");
        return -1;
    }
    char *copy = strdup(path);
    if (!copy) {
        camera_abort();
        *out = strdup("ERROR: out of memory.");
        return -1;
    }
    kl_mutex_lock(mu);
    if (g_cam.nfiles == g_cam.capfiles) {
        int nc = g_cam.capfiles ? g_cam.capfiles * 2 : 8;
        char **nf = realloc(g_cam.files, sizeof(char *) * (size_t)nc);
        if (!nf) {
            g_cam.in_progress = 0;
            kl_mutex_unlock(mu);
            free(copy);
            *out = strdup("ERROR: out of memory.");
            return -1;
        }
        g_cam.files = nf;
        g_cam.capfiles = nc;
    }
    g_cam.files[g_cam.nfiles++] = copy;
    long long now = kl_mono_ms();
    g_cam.have_last = 1;
    g_cam.last_ms = now;
    if (g_cam.nwins >= CAMERA_MAX_BUDGET) {
        memmove(&g_cam.wins[0], &g_cam.wins[1],
                sizeof(g_cam.wins[0]) * (CAMERA_MAX_BUDGET - 1));
        g_cam.nwins = CAMERA_MAX_BUDGET - 1;
    }
    g_cam.wins[g_cam.nwins++] = now;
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
    (void)args;
    if (out) *out = NULL;
    if (!out) return -1;
    if (camera_begin(out) != 0) return -1;

    const int w = CAMERA_WIDTH, h = CAMERA_HEIGHT;
    const size_t bytes = (size_t)w * (size_t)h * 3;
    unsigned char *rgb = malloc(bytes);
    if (!rgb) {
        camera_abort();
        *out = strdup("ERROR: out of memory.");
        return -1;
    }
    VideoCapture *cap = video_capture_open(NULL, w, h, CAMERA_FPS);
    if (!cap) {
        *out = kl_asprintf("ERROR: camera capture failed: %s", video_error());
        free(rgb);
        camera_abort();
        return -1;
    }
    int timeout = (int)camera_env_ll("KEPLER_CAMERA_TIMEOUT_MS",
                                     CAMERA_DEFAULT_TIMEOUT_MS,
                                     1, CAMERA_MAX_TIMEOUT_MS);
    VideoFrame meta;
    memset(&meta, 0, sizeof meta);
    int got = video_capture_wait(cap, 0, rgb, bytes, &meta, timeout);
    if (got != 1) {
        if (got == 0)
            *out = kl_asprintf("ERROR: camera capture timed out after %d ms.",
                               timeout);
        else
            *out = kl_asprintf("ERROR: camera capture failed: %s",
                               video_error());
        video_capture_close(cap);
        free(rgb);
        camera_abort();
        return -1;
    }
    video_capture_close(cap);
    volatile sig_atomic_t *flag = agent_tools_interrupt_flag();
    if (flag && *flag) {
        *out = strdup("ERROR: camera capture interrupted.");
        free(rgb);
        camera_abort();
        return -1;
    }

    camera_ensure_atexit();
    char path[PATH_MAX] = "";
    char err[256] = "";
    if (camera_write_bmp(rgb, w, h, path, sizeof path, err, sizeof err) != 0) {
        *out = kl_asprintf("ERROR: cannot save camera frame: %s",
                           err[0] ? err : "unknown error");
        free(rgb);
        camera_abort();
        return -1;
    }
    free(rgb);
    if (camera_finish_success(path, out) != 0) {
        kl_file_remove(path, NULL, 0);
        return -1;
    }
    *out = kl_asprintf("Camera frame %dx%d (%llu bytes):\n"
                       RT_IMG_OPEN "%s" RT_IMG_CLOSE,
                       w, h, (unsigned long long)bytes, path);
    if (!*out) {
        *out = strdup("ERROR: out of memory.");
        return -1;
    }
    return 0;
}
