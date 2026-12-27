// perception_engine.h — native ONNX face detection (YuNet) and embeddings
// (SFace) plus the small pure helpers used by the always-on vision worker.
//
// The actual model files are installed by `kepler vision pull` and found by
// perception_resolve(). YuNet is required to open an engine; SFace is optional
// so systems that only want presence/unknown-face events still work.
#ifndef KLLM_PERCEPTION_ENGINE_H
#define KLLM_PERCEPTION_ENGINE_H

#include <stddef.h>

typedef struct PerceptionEngine PerceptionEngine;

// A detected face in source frame pixels. Landmarks follow YuNet order:
// right eye, left eye, nose tip, right mouth corner, left mouth corner.
typedef struct {
    float x, y, w, h;
    float score;
    float landmarks[5][2];
} PerceptionFace;

// Abstract detector/embedder so tests and future backends do not need ONNX.
// `embed` fills out[0..dim) with an L2-normalised embedding; it may be NULL
// when face embeddings are unavailable.
typedef struct {
    void *ctx;
    int (*detect)(void *ctx, const unsigned char *rgb, int w, int h,
                  PerceptionFace *out, int max, char *err, size_t cap);
    int (*embed)(void *ctx, const unsigned char *rgb, int w, int h,
                 const PerceptionFace *face, float *out, int out_cap,
                 int *dim, char *err, size_t err_cap);
    void (*close)(void *ctx);
} PerceptionBackend;

// Open installed heads. Fails when YuNet is not ready; a missing/invalid
// SFace graph leaves embeddings unavailable (perception_engine_has_sface).
PerceptionEngine *perception_engine_open(char *err, size_t cap);
void perception_engine_free(PerceptionEngine *e);
int perception_engine_has_sface(const PerceptionEngine *e);
// Detection score threshold (default 0.9) and NMS IoU threshold (0.3).
void perception_engine_set_thresholds(PerceptionEngine *e, float score,
                                      float nms);
// Bind callbacks over the engine. The returned backend is borrowed and stays
// valid until perception_engine_free(); close is NULL (caller owns engine).
PerceptionBackend perception_engine_backend(PerceptionEngine *e);

// ---- pure helpers (unit-tested without models) -----------------------------

// Preprocess an RGB24 frame for YuNet: aspect-preserving letterbox into
// in_w x in_h, BGR planar float in [0,255] (OpenCV blobFromImage semantics).
// Returns the scale and top-left padding used for mapping boxes back.
int yunet_preprocess(const unsigned char *rgb, int w, int h, int in_w,
                     int in_h, float *blob, float *scale, float *off_x,
                     float *off_y);

// Decode one stride grid of YuNet outputs (n = rows*cols anchors) into
// canvas-pixel faces with score >= threshold. Returns the number appended.
int yunet_decode_grid(const float *cls, const float *obj, const float *bbox,
                      const float *kps, int rows, int cols, int stride,
                      float score_threshold, PerceptionFace *out, int max);

// Map face boxes and landmarks from the letterbox canvas back to the source
// frame.
void yunet_map_to_source(PerceptionFace *faces, int n, float scale,
                         float off_x, float off_y);

float perception_iou(const PerceptionFace *a, const PerceptionFace *b);

// Sort by score descending and suppress overlapping boxes (IoU > threshold)
// in place. Returns the number of surviving faces at the front of `faces`.
int perception_nms(PerceptionFace *faces, int n, float iou_threshold);

// Similarity transform (2x3 row-major matrix m) mapping the 5 source
// landmarks onto the ArcFace template of size out_size (112 standard).
// Returns 0 or -1 when the landmarks are degenerate.
int face_similarity_transform(const float landmarks[5][2], float out_size,
                              double m[6]);

// Align a face into out_size x out_size and build the SFace input blob:
// RGB planar float in [0,255] (OpenCV blobFromImage(swapRB=true)).
// Falls back to a bbox crop if landmark alignment is degenerate.
int sface_preprocess(const unsigned char *rgb, int w, int h,
                     const PerceptionFace *face, int out_size, float *blob);

// Laplacian variance of the aligned planar RGB blob (sharpness quality gate).
float perception_sharpness(const float *blob, int out_size);

#endif // KLLM_PERCEPTION_ENGINE_H
