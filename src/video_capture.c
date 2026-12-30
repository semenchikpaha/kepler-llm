// video_capture.c — see include/video_capture.h.
#include "video_capture.h"

#include "kl_platform.h"
#include "kl_util.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct VideoCapture {
    int width, height, fps;
    size_t frame_bytes;
    int synthetic;
    KlPipe fd;
    long pid;

    KlMutex *mu;
    KlCond *cv;
    KlThread *thread;

    // Two-slot latest-frame ring. The producer fills the non-published slot
    // without holding the lock, then swaps `pub` under the lock. A consumer
    // that has not yet read the previous slot simply loses it (no queue).
    unsigned char *slot[2];
    int pub;                 // -1 before the first frame
    int write_slot;

    unsigned long long seq;
    long long pts_ms;
    int stop;
    int failed;
    char err[256];
};

static char g_err[256];

static void set_err(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_err, sizeof g_err, fmt, ap);
    va_end(ap);
}

const char *video_error(void) { return g_err; }

static void cap_fail(VideoCapture *cap, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char msg[256];
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    kl_mutex_lock(cap->mu);
    if (!cap->failed) {
        cap->failed = 1;
        snprintf(cap->err, sizeof cap->err, "%s", msg);
        kl_cond_broadcast(cap->cv);
    }
    kl_mutex_unlock(cap->mu);
}

// ---- synthetic source ------------------------------------------------------

// Deterministic RGB24 pattern. The first pixel encodes the frame number
// (R = seq low byte, G = seq high byte, B = 0x5a) and a bright square moves
// each frame; tests decode the marker to prove the returned frame matches
// its metadata without depending on timing.
static void fill_synthetic(unsigned char *rgb, int w, int h,
                           unsigned long long seq) {
    int sq = w < h ? w : h;
    if (sq > 16) sq = 16;
    if (sq < 2) sq = 2;
    int spanx = w - sq, spany = h - sq;
    int sx = spanx > 0 ? (int)((seq * 5) % (unsigned long long)spanx) : 0;
    int sy = spany > 0 ? (int)((seq * 3) % (unsigned long long)spany) : 0;
    for (int y = 0; y < h; y++) {
        unsigned char *row = rgb + (size_t)y * (size_t)w * 3;
        for (int x = 0; x < w; x++) {
            unsigned char *p = row + (size_t)x * 3;
            if (x >= sx && x < sx + sq && y >= sy && y < sy + sq) {
                p[0] = 255; p[1] = 255; p[2] = 255;
            } else {
                p[0] = (unsigned char)((x * 255) / (w > 1 ? w - 1 : 1));
                p[1] = (unsigned char)((y * 255) / (h > 1 ? h - 1 : 1));
                p[2] = 32;
            }
        }
    }
    rgb[0] = (unsigned char)(seq & 0xff);
    rgb[1] = (unsigned char)((seq >> 8) & 0xff);
    rgb[2] = 0x5a;
}

static void publish_frame(VideoCapture *cap, unsigned long long seq,
                          long long when_ms) {
    kl_mutex_lock(cap->mu);
    if (!cap->stop) {
        cap->pub = cap->write_slot;
        cap->write_slot = 1 - cap->pub;
        cap->seq = seq;
        cap->pts_ms = when_ms;
        kl_cond_broadcast(cap->cv);
    }
    kl_mutex_unlock(cap->mu);
}

static void *synthetic_main(void *arg) {
    VideoCapture *cap = arg;
    long long interval_ns = 1000000000LL / cap->fps;
    if (interval_ns < 1) interval_ns = 1;
    long long next_ns = kl_platform_mono_ns();
    unsigned long long seq = 1;
    for (;;) {
        kl_mutex_lock(cap->mu);
        int stop = cap->stop;
        kl_mutex_unlock(cap->mu);
        if (stop) break;

        unsigned char *buf = cap->slot[cap->write_slot];
        fill_synthetic(buf, cap->width, cap->height, seq);
        publish_frame(cap, seq, kl_mono_ms());
        seq++;

        next_ns += interval_ns;
        long long deadline_ms = next_ns / 1000000LL + 1;
        kl_mutex_lock(cap->mu);
        while (!cap->stop) {
            long long now_ns = kl_platform_mono_ns();
            if (now_ns >= next_ns) break;
            kl_cond_wait_until(cap->cv, cap->mu, deadline_ms);
        }
        int stop2 = cap->stop;
        kl_mutex_unlock(cap->mu);
        if (stop2) break;
        long long now_ns = kl_platform_mono_ns();
        if (next_ns < now_ns) next_ns = now_ns;
    }
    return NULL;
}

// ---- ffmpeg child source ---------------------------------------------------

static void *ffmpeg_main(void *arg) {
    VideoCapture *cap = arg;
    unsigned long long seq = 1;
    for (;;) {
        kl_mutex_lock(cap->mu);
        int stop = cap->stop;
        kl_mutex_unlock(cap->mu);
        if (stop) break;

        unsigned char *buf = cap->slot[cap->write_slot];
        size_t got = 0;
        while (got < cap->frame_bytes) {
            long n = kl_pipe_read(cap->fd, buf + got, cap->frame_bytes - got);
            if (n <= 0) {
                kl_mutex_lock(cap->mu);
                int stopping = cap->stop;
                kl_mutex_unlock(cap->mu);
                if (!stopping)
                    cap_fail(cap, "video source ended (%s)",
                             n == 0 ? "EOF" : "read error");
                return NULL;
            }
            got += (size_t)n;
        }
        publish_frame(cap, seq++, kl_mono_ms());
    }
    return NULL;
}

static int start_ffmpeg(VideoCapture *cap, const char *src) {
    char vf[96];
    snprintf(vf, sizeof vf, "scale=%d:%d,fps=%d", cap->width, cap->height,
             cap->fps);
    char input[1024], fmt[32], dev[1024];
    if (!strncmp(src, "v4l2", 4)) {
        snprintf(fmt, sizeof fmt, "v4l2");
        const char *d = src[4] == ':' ? src + 5 : "/dev/video0";
        if (!*d) d = "/dev/video0";
        snprintf(dev, sizeof dev, "%s", d);
        snprintf(input, sizeof input, "%s", d);
    } else if (!strncmp(src, "dshow:", 6)) {
        snprintf(fmt, sizeof fmt, "dshow");
        const char *d = src + 6;
        if (!*d) {
            set_err("dshow source needs a device name (dshow:NAME)");
            return -1;
        }
        snprintf(dev, sizeof dev, "video=%s", d);
        snprintf(input, sizeof input, "%s", dev);
    } else if (!strncmp(src, "ffmpeg:", 7)) {
        fmt[0] = 0;
        const char *d = src + 7;
        if (!*d) {
            set_err("ffmpeg source needs an input (ffmpeg:INPUT)");
            return -1;
        }
        snprintf(input, sizeof input, "%s", d);
    } else {
        set_err("unknown video source '%s' (use synthetic, v4l2[:DEV], "
                "dshow:NAME or ffmpeg:INPUT)", src);
        return -1;
    }
    if (kl_path_find_exe("ffmpeg", NULL, 0) != 0) {
        set_err("ffmpeg not found in PATH (needed for source '%s')", src);
        return -1;
    }
    const char *av[24];
    int n = 0;
    av[n++] = "ffmpeg";
    av[n++] = "-hide_banner";
    av[n++] = "-loglevel";
    av[n++] = "error";
    if (fmt[0]) {
        av[n++] = "-f";
        av[n++] = fmt;
    }
    av[n++] = "-i";
    av[n++] = input;
    av[n++] = "-vf";
    av[n++] = vf;
    av[n++] = "-f";
    av[n++] = "rawvideo";
    av[n++] = "-pix_fmt";
    av[n++] = "rgb24";
    av[n++] = "-";
    av[n] = NULL;

    KlPipeSpec spec = { 0 };
    spec.argv = av;
    spec.process_group = 1;
    spec.close_extra_fds = 1;
    spec.pipe_stdout = 1;
    spec.discard_stderr = 1;
    KlPipeChild child = { 0 };
    child.pid = 0;
    child.in = KL_PIPE_INVALID;
    child.out = KL_PIPE_INVALID;
    char perr[160] = "";
    if (kl_process_spawn_pipes(&spec, &child, perr, sizeof perr) != 0) {
        set_err("%s", perr[0] ? perr : "could not start ffmpeg");
        return -1;
    }
    cap->pid = child.pid;
    cap->fd = child.out;
    return 0;
}

// ---- public API ------------------------------------------------------------

VideoCapture *video_capture_open(const char *source, int width, int height,
                                 int fps) {
    g_err[0] = 0;
    if (width <= 0 || height <= 0 || fps <= 0 || fps > 240) {
        set_err("video capture: invalid geometry %dx%d @ %d fps", width, height,
                fps);
        return NULL;
    }
    if (width > 16384 || height > 16384 ||
        (size_t)width * (size_t)height > (size_t)64 * 1024 * 1024) {
        set_err("video capture: frame %dx%d is too large", width, height);
        return NULL;
    }
    if (!source || !*source) source = getenv("KEPLER_VIDEO_SRC");
    if (!source || !*source) {
#if !defined(_WIN32)
        source = kl_file_readable("/dev/video0") ? "v4l2:/dev/video0" : "synthetic";
#else
        source = "synthetic";
#endif
    }
    // Treat an explicitly empty KEPLER_VIDEO_SRC the same as unset.
    while (source && (*source == ' ' || *source == '\t' || *source == '\r' ||
                      *source == '\n')) source++;
    if (source && !*source) {
#if !defined(_WIN32)
        source = kl_file_readable("/dev/video0") ? "v4l2:/dev/video0" : "synthetic";
#else
        source = "synthetic";
#endif
    }

    VideoCapture *cap = calloc(1, sizeof *cap);
    if (!cap) {
        set_err("video capture: out of memory");
        return NULL;
    }
    cap->width = width;
    cap->height = height;
    cap->fps = fps;
    cap->frame_bytes = (size_t)width * (size_t)height * 3;
    cap->fd = KL_PIPE_INVALID;
    cap->pub = -1;
    cap->mu = kl_mutex_new();
    cap->cv = kl_cond_new();
    if (!cap->mu || !cap->cv) {
        set_err("video capture: cannot create synchronization");
        goto fail;
    }
    for (int i = 0; i < 2; i++) {
        cap->slot[i] = malloc(cap->frame_bytes);
        if (!cap->slot[i]) {
            set_err("video capture: out of memory");
            goto fail;
        }
    }

    if (!strcmp(source, "synthetic") || !strcmp(source, "test")) {
        cap->synthetic = 1;
    } else if (start_ffmpeg(cap, source) != 0) {
        goto fail;
    }

    char terr[128] = "";
    cap->thread = kl_thread_start(cap->synthetic ? synthetic_main : ffmpeg_main,
                                  cap, terr, sizeof terr);
    if (!cap->thread) {
        set_err("%s", terr[0] ? terr : "video capture: cannot start thread");
        goto fail;
    }
    return cap;

fail:
    if (cap->pid > 0) {
        kl_process_terminate_group(cap->pid, 1);
        kl_process_wait_pid(cap->pid, NULL);
    }
    if (cap->fd != KL_PIPE_INVALID) kl_pipe_close(cap->fd);
    if (cap->mu) kl_mutex_free(cap->mu);
    if (cap->cv) kl_cond_free(cap->cv);
    free(cap->slot[0]);
    free(cap->slot[1]);
    free(cap);
    return NULL;
}

void video_capture_close(VideoCapture *cap) {
    if (!cap) return;
    if (cap->mu) {
        kl_mutex_lock(cap->mu);
        cap->stop = 1;
        kl_cond_broadcast(cap->cv);
        kl_mutex_unlock(cap->mu);
    }
    if (cap->pid > 0) {
        kl_process_terminate_group(cap->pid, 1);
        kl_process_wait_pid(cap->pid, NULL);
        cap->pid = 0;
    }
    if (cap->thread) {
        kl_thread_join(cap->thread, NULL, 0);
        kl_thread_free(cap->thread);
        cap->thread = NULL;
    }
    if (cap->fd != KL_PIPE_INVALID) {
        kl_pipe_close(cap->fd);
        cap->fd = KL_PIPE_INVALID;
    }
    free(cap->slot[0]);
    free(cap->slot[1]);
    if (cap->cv) kl_cond_free(cap->cv);
    if (cap->mu) kl_mutex_free(cap->mu);
    free(cap);
}

int video_capture_wait(VideoCapture *cap, unsigned long long after_seq,
                       unsigned char *rgb, size_t cap_bytes, VideoFrame *meta,
                       int timeout_ms) {
    if (!cap || !cap->mu) {
        set_err("video capture: invalid capture");
        return -1;
    }
    if (timeout_ms < 0) timeout_ms = 0;
    long long deadline = timeout_ms > 0 ? kl_mono_ms() + timeout_ms
                                         : kl_mono_ms();
    kl_mutex_lock(cap->mu);
    while (cap->seq <= after_seq && !cap->stop && !cap->failed) {
        if (timeout_ms == 0) break;
        long long now = kl_mono_ms();
        if (now >= deadline) break;
        kl_cond_wait_until(cap->cv, cap->mu, deadline);
    }
    if (cap->seq <= after_seq) {
        int rc = 0;
        if (cap->failed) {
            set_err("%s", cap->err[0] ? cap->err : "video capture failed");
            rc = -1;
        } else if (cap->stop) {
            set_err("video capture is closed");
            rc = -1;
        }
        kl_mutex_unlock(cap->mu);
        return rc;
    }
    if (!rgb || cap_bytes < cap->frame_bytes) {
        set_err("video frame buffer too small (%zu < %zu)", cap_bytes,
                cap->frame_bytes);
        kl_mutex_unlock(cap->mu);
        return -1;
    }
    memcpy(rgb, cap->slot[cap->pub], cap->frame_bytes);
    if (meta) {
        meta->width = cap->width;
        meta->height = cap->height;
        meta->channels = 3;
        meta->len = cap->frame_bytes;
        meta->seq = cap->seq;
        meta->timestamp_ms = cap->pts_ms;
    }
    kl_mutex_unlock(cap->mu);
    return 1;
}

int video_capture_latest(VideoCapture *cap, unsigned char *rgb,
                         size_t cap_bytes, VideoFrame *meta) {
    return video_capture_wait(cap, 0, rgb, cap_bytes, meta, 0);
}

unsigned long long video_capture_seq(VideoCapture *cap) {
    if (!cap || !cap->mu) return 0;
    kl_mutex_lock(cap->mu);
    unsigned long long s = cap->seq;
    kl_mutex_unlock(cap->mu);
    return s;
}

int video_capture_size(const VideoCapture *cap, int *width, int *height,
                       int *fps) {
    if (!cap) return 0;
    if (width) *width = cap->width;
    if (height) *height = cap->height;
    if (fps) *fps = cap->fps;
    return 1;
}
