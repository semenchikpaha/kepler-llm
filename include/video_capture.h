// video_capture.h — low-rate camera capture with a latest-frame ring.
//
// The always-on vision path runs at ~1 fps and never queues old frames: a
// background producer thread publishes each new RGB24 frame into one of two
// slots and consumers always receive the newest complete frame. Frames older
// than the newest are dropped. No image is written to disk.
//
// Sources (`source` argument, or KEPLER_VIDEO_SRC when NULL/empty):
//   synthetic | test  deterministic in-process pattern (CI, no camera)
//   v4l2[:DEV]        Linux camera via a child ffmpeg (default /dev/video0)
//   dshow:NAME        Windows camera via a child ffmpeg
//   ffmpeg:INPUT      any ffmpeg input specification
// Without KEPLER_VIDEO_SRC the POSIX default is v4l2:/dev/video0 when that
// device is readable, otherwise synthetic; explicit sources always win.
// ffmpeg is a runtime option (like arecord for audio); no capture headers or
// libraries are required at build time.
#ifndef KLLM_VIDEO_CAPTURE_H
#define KLLM_VIDEO_CAPTURE_H

#include <stddef.h>

typedef struct VideoCapture VideoCapture;

typedef struct {
    int width;
    int height;
    int channels;                 // always 3 (RGB24)
    size_t len;                   // width * height * 3
    unsigned long long seq;       // 1-based frame number, monotonically rising
    long long timestamp_ms;       // monotonic capture time
} VideoFrame;

// Open capture at width x height, fps frames per second. `source` may be NULL
// or empty to use KEPLER_VIDEO_SRC (default "synthetic"). Returns NULL and
// sets video_error() when the source is invalid or the producer cannot start.
VideoCapture *video_capture_open(const char *source, int width, int height,
                                 int fps);
void video_capture_close(VideoCapture *cap);
const char *video_error(void);

// Wait until a frame newer than `after_seq` is available, then copy the latest
// RGB24 frame into `rgb` (capacity `cap_bytes`; at least width*height*3).
// Pass after_seq = 0 to take the
// newest frame even if it was already published). Intermediate frames may be
// skipped when the consumer is slower than the producer. `timeout_ms` is the
// maximum wait; 0 checks without waiting.
// Returns 1 and fills rgb/meta, 0 on timeout/no newer frame, -1 on error or
// closed capture (video_error() has the reason).
int video_capture_wait(VideoCapture *cap, unsigned long long after_seq,
                       unsigned char *rgb, size_t cap_bytes, VideoFrame *meta,
                       int timeout_ms);

// Non-blocking convenience: copy the newest published frame (if any).
int video_capture_latest(VideoCapture *cap, unsigned char *rgb,
                         size_t cap_bytes, VideoFrame *meta);

// Sequence number of the newest published frame (0 before the first frame).
unsigned long long video_capture_seq(VideoCapture *cap);

// Dimensions of the open capture, or 0 for a NULL capture.
int video_capture_size(const VideoCapture *cap, int *width, int *height,
                       int *fps);

#endif // KLLM_VIDEO_CAPTURE_H
