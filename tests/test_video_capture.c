// test_video_capture — synthetic video source, latest-frame ring semantics,
// timeouts, buffer validation and source selection without any camera.
#include "video_capture.h"
#include "kl_platform.h"
#include "kl_util.h"
#include "test_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;

static void check(int ok, const char *what) {
    if (!ok) { printf("FAIL %s\n", what); fails++; }
    else      printf("ok   %s\n", what);
}

static int marker_matches(const unsigned char *rgb, unsigned long long seq) {
    return rgb[0] == (unsigned char)(seq & 0xff) &&
           rgb[1] == (unsigned char)((seq >> 8) & 0xff) &&
           rgb[2] == 0x5a;
}

int main(void) {
    kl_env_set("KEPLER_VIDEO_SRC", NULL);
    video_capture_close(NULL);
    check(1, "close(NULL) is safe");

    check(video_capture_open("synthetic", 0, 48, 10) == NULL &&
          strstr(video_error(), "invalid geometry"),
          "zero width is rejected with a clear error");
    check(video_capture_open("synthetic", 64, 48, 0) == NULL &&
          strstr(video_error(), "invalid geometry"),
          "zero fps is rejected");
    check(video_capture_open("synthetic", 64, 48, 241) == NULL &&
          strstr(video_error(), "invalid geometry"),
          "unreasonably high fps is rejected");
    check(video_capture_open("synthetic", 70000, 4, 1) == NULL &&
          strstr(video_error(), "too large"),
          "oversized frame is rejected");
    // Scheme validation must not depend on whether ffmpeg happens to be
    // installed: reject unknown sources first, then report a missing ffmpeg
    // for a known source.
    char *saved_path = getenv("PATH") ? strdup(getenv("PATH")) : NULL;
    kl_env_set("PATH", "/nonexistent-kepler-path");
    check(video_capture_open("bogus:cam", 64, 48, 1) == NULL &&
          strstr(video_error(), "unknown video source"),
          "unknown source scheme is rejected");
    check(video_capture_open("v4l2", 64, 48, 1) == NULL &&
          strstr(video_error(), "ffmpeg not found"),
          "known ffmpeg source reports a missing ffmpeg");

    kl_env_set("KEPLER_VIDEO_SRC", "nope");
    check(video_capture_open(NULL, 64, 48, 1) == NULL &&
          strstr(video_error(), "unknown video source"),
          "KEPLER_VIDEO_SRC is consulted when source is NULL");
    kl_env_set("KEPLER_VIDEO_SRC", NULL);
    if (saved_path) {
        kl_env_set("PATH", saved_path);
        free(saved_path);
    } else {
        kl_env_set("PATH", NULL);
    }

    // ---- synthetic frames and metadata ----
    const int w = 64, h = 48;
    const size_t bytes = (size_t)w * h * 3;
    unsigned char *a = malloc(bytes), *b = malloc(bytes);
    check(a && b, "allocate frame buffers");
    kl_env_set("KEPLER_VIDEO_SRC", "synthetic");
    VideoCapture *cap = video_capture_open(NULL, w, h, 30);
    check(cap != NULL, "default source follows KEPLER_VIDEO_SRC");
    kl_env_set("KEPLER_VIDEO_SRC", NULL);
    int gw = 0, gh = 0, gfps = 0;
    check(video_capture_size(cap, &gw, &gh, &gfps) && gw == w && gh == h &&
          gfps == 30, "size reports geometry and fps");
    check(video_capture_size(NULL, &gw, &gh, &gfps) == 0,
          "size(NULL) reports failure");

    VideoFrame m1 = {0}, m2 = {0};
    int rc = video_capture_wait(cap, 0, a, bytes, &m1, 1000);
    check(rc == 1, "first frame arrives");
    check(m1.width == w && m1.height == h && m1.channels == 3 &&
          m1.len == bytes, "frame metadata matches the geometry");
    check(m1.seq >= 1 && marker_matches(a, m1.seq),
          "first frame carries the sequence marker");
    check(video_capture_seq(cap) >= m1.seq, "seq reports the newest frame");

    rc = video_capture_wait(cap, m1.seq, b, bytes, &m2, 1000);
    check(rc == 1 && m2.seq > m1.seq && marker_matches(b, m2.seq),
          "wait after_seq returns a strictly newer frame");
    check(memcmp(a, b, bytes) != 0, "successive synthetic frames differ");

    VideoFrame ml = {0};
    rc = video_capture_latest(cap, a, bytes, &ml);
    check(rc == 1 && ml.seq >= m2.seq && marker_matches(a, ml.seq),
          "latest returns the newest available frame without blocking");

    // Buffer validation: a too-small buffer is reported without consuming.
    check(video_capture_wait(cap, 0, a, bytes - 1, &ml, 0) == -1 &&
          strstr(video_error(), "too small"),
          "undersized buffer is rejected");
    check(video_capture_wait(cap, 0, NULL, bytes, &ml, 0) == -1 &&
          strstr(video_error(), "too small"),
          "NULL buffer is rejected");
    video_capture_close(cap);
    free(a);
    free(b);

    // ---- timeout with no newer frame ----
    cap = video_capture_open("test", 32, 32, 2);
    check(cap != NULL, "explicit test source opens");
    unsigned char small[32 * 32 * 3];
    VideoFrame mt = {0};
    rc = video_capture_wait(cap, 0, small, sizeof small, &mt, 1000);
    check(rc == 1 && mt.seq == 1 && marker_matches(small, 1),
          "slow source still delivers frame 1 immediately");
    long long t0 = kl_mono_ms();
    rc = video_capture_wait(cap, mt.seq, small, sizeof small, &mt, 60);
    long long elapsed = kl_mono_ms() - t0;
    check(rc == 0 && elapsed >= 40 && elapsed < 1000,
          "wait times out when no newer frame arrives");
    video_capture_close(cap);

    // ---- fast producer drops intermediate frames ----
    cap = video_capture_open("synthetic", 64, 48, 200);
    check(cap != NULL, "fast synthetic source opens");
    unsigned char *fast = malloc(bytes);
    VideoFrame f1 = {0}, f2 = {0};
    rc = video_capture_wait(cap, 0, fast, bytes, &f1, 1000);
    check(rc == 1, "fast source yields an initial frame");
    // Wait until the producer has advanced several frames, then ask for a
    // frame newer than f1. A latest-only ring returns the newest one, not the
    // oldest queued one; polling the sequence avoids depending on scheduler
    // tick granularity on Windows.
    unsigned long long target = f1.seq + 4;
    long long poll_deadline = kl_mono_ms() + 2000;
    while (video_capture_seq(cap) < target &&
           kl_mono_ms() < poll_deadline)
        kl_sleep_ms(5);
    unsigned long long seen = video_capture_seq(cap);
    rc = video_capture_wait(cap, f1.seq, fast, bytes, &f2, 1000);
    check(seen >= target && rc == 1 && f2.seq > f1.seq &&
          marker_matches(fast, f2.seq),
          "fast source yields a newer frame after sleeping");
    check(rc == 1 && f2.seq >= seen,
          "latest-frame ring drops intermediate frames instead of queuing");
    // At 200 fps the producer may publish a frame between the snapshot above
    // and this non-blocking call; the invariant is that it never returns a
    // stale frame (rc 0, or a strictly newer frame).
    unsigned long long before = f2.seq;
    rc = video_capture_wait(cap, before, fast, bytes, &f2, 0);
    check(rc == 0 || (rc == 1 && f2.seq > before &&
                      marker_matches(fast, f2.seq)),
          "non-blocking wait returns nothing or a strictly newer frame");
    video_capture_close(cap);
    free(fast);

    // ---- tiny frames are legal ----
    cap = video_capture_open("synthetic", 1, 1, 50);
    check(cap != NULL, "1x1 capture opens");
    unsigned char px[3];
    VideoFrame mp = {0};
    rc = video_capture_wait(cap, 0, px, sizeof px, &mp, 1000);
    check(rc == 1 && mp.len == 3 && marker_matches(px, mp.seq),
          "1x1 frame has three bytes and a valid marker");
    video_capture_close(cap);

    printf(fails ? "test_video_capture: %d failure(s)\n"
                 : "test_video_capture: all checks passed\n", fails);
    return fails ? 1 : 0;
}
