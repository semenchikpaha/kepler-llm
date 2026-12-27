// perception_engine.c — see include/perception_engine.h.
#include "perception_engine.h"

#include "onnx.h"
#include "onnx_exec.h"
#include "perception.h"
#include "kl_platform.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PE_FACE_MAX 128
#define PE_ARCFACE_SIZE 112

struct PerceptionEngine {
    OnnxModel *ymodel;
    OnnxExec *yexec;
    char y_in[128];
    int in_w, in_h;
    float *ybuf;

    OnnxModel *smodel;
    OnnxExec *sexec;
    char s_in[128];
    char s_out[128];
    int s_size;
    int s_dim;
    float *sbuf;
    float score_threshold;
    float nms_threshold;
};

// ---- pure helpers ----------------------------------------------------------

static float clampf(float x, float lo, float hi) {
    return x < lo ? lo : (x > hi ? hi : x);
}

int yunet_preprocess(const unsigned char *rgb, int w, int h, int in_w,
                     int in_h, float *blob, float *scale, float *off_x,
                     float *off_y) {
    if (!rgb || !blob || w <= 0 || h <= 0 || in_w <= 0 || in_h <= 0)
        return -1;
    double sx = (double)in_w / (double)w;
    double sy = (double)in_h / (double)h;
    double s = sx < sy ? sx : sy;
    double ox = ((double)in_w - (double)w * s) * 0.5;
    double oy = ((double)in_h - (double)h * s) * 0.5;
    if (scale) *scale = (float)s;
    if (off_x) *off_x = (float)ox;
    if (off_y) *off_y = (float)oy;
    size_t plane = (size_t)in_w * (size_t)in_h;
    memset(blob, 0, plane * 3 * sizeof *blob);
    for (int cy = 0; cy < in_h; cy++) {
        double sy_f = ((double)cy + 0.5 - oy) / s - 0.5;
        for (int cx = 0; cx < in_w; cx++) {
            double sx_f = ((double)cx + 0.5 - ox) / s - 0.5;
            if (sx_f < -0.5 || sy_f < -0.5 || sx_f > w - 0.5 ||
                sy_f > h - 0.5)
                continue;
            double fx = sx_f < 0 ? 0 : (sx_f > w - 1 ? w - 1 : sx_f);
            double fy = sy_f < 0 ? 0 : (sy_f > h - 1 ? h - 1 : sy_f);
            int x0 = (int)floor(fx), y0 = (int)floor(fy);
            int x1 = x0 + 1 < w ? x0 + 1 : x0;
            int y1 = y0 + 1 < h ? y0 + 1 : y0;
            double tx = fx - x0, ty = fy - y0;
            const unsigned char *p00 = rgb + ((size_t)y0 * w + x0) * 3;
            const unsigned char *p10 = rgb + ((size_t)y0 * w + x1) * 3;
            const unsigned char *p01 = rgb + ((size_t)y1 * w + x0) * 3;
            const unsigned char *p11 = rgb + ((size_t)y1 * w + x1) * 3;
            float val[3];
            for (int c = 0; c < 3; c++) {
                double top = p00[c] * (1.0 - tx) + p10[c] * tx;
                double bot = p01[c] * (1.0 - tx) + p11[c] * tx;
                val[c] = (float)(top * (1.0 - ty) + bot * ty);
            }
            size_t idx = (size_t)cy * (size_t)in_w + (size_t)cx;
            blob[idx] = val[2];                 // B
            blob[plane + idx] = val[1];         // G
            blob[plane * 2 + idx] = val[0];     // R
        }
    }
    return 0;
}

int yunet_decode_grid(const float *cls, const float *obj, const float *bbox,
                      const float *kps, int rows, int cols, int stride,
                      float score_threshold, PerceptionFace *out, int max) {
    if (!cls || !obj || !bbox || !kps || !out || rows <= 0 || cols <= 0 ||
        stride <= 0 || max <= 0)
        return 0;
    int count = 0;
    for (int r = 0; r < rows && count < max; r++) {
        for (int c = 0; c < cols && count < max; c++) {
            size_t idx = (size_t)r * (size_t)cols + (size_t)c;
            float cls_s = clampf(cls[idx], 0.0f, 1.0f);
            float obj_s = clampf(obj[idx], 0.0f, 1.0f);
            float score = sqrtf(cls_s * obj_s);
            if (score < score_threshold) continue;
            float bx = bbox[idx * 4 + 0];
            float by = bbox[idx * 4 + 1];
            float bw = bbox[idx * 4 + 2];
            float bh = bbox[idx * 4 + 3];
            if (!isfinite(bx) || !isfinite(by) || !isfinite(bw) ||
                !isfinite(bh))
                continue;
            if (bw > 20.0f) bw = 20.0f;
            if (bw < -20.0f) bw = -20.0f;
            if (bh > 20.0f) bh = 20.0f;
            if (bh < -20.0f) bh = -20.0f;
            float fw = expf(bw) * (float)stride;
            float fh = expf(bh) * (float)stride;
            if (!isfinite(fw) || !isfinite(fh) || fw <= 0.0f || fh <= 0.0f)
                continue;
            PerceptionFace f;
            memset(&f, 0, sizeof f);
            float cx = ((float)c + bx) * (float)stride;
            float cy = ((float)r + by) * (float)stride;
            f.x = cx - fw * 0.5f;
            f.y = cy - fh * 0.5f;
            f.w = fw;
            f.h = fh;
            f.score = score;
            for (int n = 0; n < 5; n++) {
                f.landmarks[n][0] =
                    (kps[idx * 10 + (size_t)n * 2] + (float)c) * (float)stride;
                f.landmarks[n][1] =
                    (kps[idx * 10 + (size_t)n * 2 + 1] + (float)r) *
                    (float)stride;
            }
            out[count++] = f;
        }
    }
    return count;
}

void yunet_map_to_source(PerceptionFace *faces, int n, float scale,
                         float off_x, float off_y) {
    if (!faces || scale <= 1e-9f) return;
    for (int i = 0; i < n; i++) {
        PerceptionFace *f = &faces[i];
        f->x = (f->x - off_x) / scale;
        f->y = (f->y - off_y) / scale;
        f->w /= scale;
        f->h /= scale;
        for (int k = 0; k < 5; k++) {
            f->landmarks[k][0] = (f->landmarks[k][0] - off_x) / scale;
            f->landmarks[k][1] = (f->landmarks[k][1] - off_y) / scale;
        }
    }
}

float perception_iou(const PerceptionFace *a, const PerceptionFace *b) {
    if (!a || !b || a->w <= 0 || a->h <= 0 || b->w <= 0 || b->h <= 0) return 0;
    float x1 = a->x > b->x ? a->x : b->x;
    float y1 = a->y > b->y ? a->y : b->y;
    float ax2 = a->x + a->w, ay2 = a->y + a->h;
    float bx2 = b->x + b->w, by2 = b->y + b->h;
    float x2 = ax2 < bx2 ? ax2 : bx2;
    float y2 = ay2 < by2 ? ay2 : by2;
    float iw = x2 - x1, ih = y2 - y1;
    if (iw <= 0 || ih <= 0) return 0;
    float inter = iw * ih;
    float uni = a->w * a->h + b->w * b->h - inter;
    return uni > 0 ? inter / uni : 0;
}

static void sort_faces_desc(PerceptionFace *f, int n) {
    for (int i = 1; i < n; i++) {
        PerceptionFace key = f[i];
        int j = i - 1;
        while (j >= 0 && f[j].score < key.score) {
            f[j + 1] = f[j];
            j--;
        }
        f[j + 1] = key;
    }
}

int perception_nms(PerceptionFace *faces, int n, float iou_threshold) {
    if (!faces || n <= 0) return 0;
    sort_faces_desc(faces, n);
    int keep = 0;
    for (int i = 0; i < n; i++) {
        int suppressed = 0;
        for (int j = 0; j < keep; j++) {
            if (perception_iou(&faces[i], &faces[j]) > iou_threshold) {
                suppressed = 1;
                break;
            }
        }
        if (!suppressed) faces[keep++] = faces[i];
    }
    return keep;
}

int face_similarity_transform(const float landmarks[5][2], float out_size,
                              double m[6]) {
    static const double dst112[5][2] = {
        { 38.2946, 51.6963 }, { 73.5318, 51.5014 }, { 56.0252, 71.7366 },
        { 41.5493, 92.3655 }, { 70.7299, 92.2041 },
    };
    if (!landmarks || !m) return -1;
    if (out_size <= 0.0f) out_size = (float)PE_ARCFACE_SIZE;
    double k = (double)out_size / 112.0;
    double sx = 0, sy = 0, dx = 0, dy = 0;
    for (int i = 0; i < 5; i++) {
        if (!isfinite(landmarks[i][0]) || !isfinite(landmarks[i][1]))
            return -1;
        sx += landmarks[i][0];
        sy += landmarks[i][1];
        dx += dst112[i][0] * k;
        dy += dst112[i][1] * k;
    }
    sx /= 5.0; sy /= 5.0; dx /= 5.0; dy /= 5.0;
    double num_re = 0, num_im = 0, den = 0;
    for (int i = 0; i < 5; i++) {
        double cx = (double)landmarks[i][0] - sx;
        double cy = (double)landmarks[i][1] - sy;
        double wx = dst112[i][0] * k - dx;
        double wy = dst112[i][1] * k - dy;
        num_re += wx * cx + wy * cy;
        num_im += wy * cx - wx * cy;
        den += cx * cx + cy * cy;
    }
    if (den < 1e-9) return -1;
    double a_re = num_re / den, a_im = num_im / den;
    if (a_re * a_re + a_im * a_im < 1e-12) return -1;
    double tx = dx - (a_re * sx - a_im * sy);
    double ty = dy - (a_im * sx + a_re * sy);
    m[0] = a_re; m[1] = -a_im; m[2] = tx;
    m[3] = a_im; m[4] = a_re;  m[5] = ty;
    return 0;
}

static void sample_rgb(const unsigned char *rgb, int w, int h, double x,
                       double y, float out[3]) {
    if (!rgb || x < -0.5 || y < -0.5 || x > w - 0.5 || y > h - 0.5) {
        out[0] = out[1] = out[2] = 0;
        return;
    }
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x > w - 1) x = w - 1;
    if (y > h - 1) y = h - 1;
    int x0 = (int)floor(x), y0 = (int)floor(y);
    int x1 = x0 + 1 < w ? x0 + 1 : x0;
    int y1 = y0 + 1 < h ? y0 + 1 : y0;
    double tx = x - x0, ty = y - y0;
    const unsigned char *p00 = rgb + ((size_t)y0 * w + x0) * 3;
    const unsigned char *p10 = rgb + ((size_t)y0 * w + x1) * 3;
    const unsigned char *p01 = rgb + ((size_t)y1 * w + x0) * 3;
    const unsigned char *p11 = rgb + ((size_t)y1 * w + x1) * 3;
    for (int c = 0; c < 3; c++) {
        double top = p00[c] * (1.0 - tx) + p10[c] * tx;
        double bot = p01[c] * (1.0 - tx) + p11[c] * tx;
        out[c] = (float)(top * (1.0 - ty) + bot * ty);
    }
}

int sface_preprocess(const unsigned char *rgb, int w, int h,
                     const PerceptionFace *face, int out_size, float *blob) {
    if (!rgb || !face || !blob || w <= 0 || h <= 0) return -1;
    if (out_size <= 0) out_size = PE_ARCFACE_SIZE;
    double m[6];
    if (face_similarity_transform(face->landmarks, (float)out_size, m) != 0) {
        if (face->w <= 0 || face->h <= 0) return -1;
        double side = face->w > face->h ? face->w : face->h;
        double k = (double)out_size / (side * 1.15);
        double cx = face->x + face->w * 0.5, cy = face->y + face->h * 0.5;
        m[0] = k; m[1] = 0; m[2] = (double)out_size * 0.5 - k * cx;
        m[3] = 0; m[4] = k; m[5] = (double)out_size * 0.5 - k * cy;
    }
    double det = m[0] * m[4] - m[1] * m[3];
    if (fabs(det) < 1e-12) return -1;
    size_t plane = (size_t)out_size * (size_t)out_size;
    for (int y = 0; y < out_size; y++) {
        for (int x = 0; x < out_size; x++) {
            double px = (double)x - m[2];
            double py = (double)y - m[5];
            double sx = (m[4] * px - m[1] * py) / det;
            double sy = (-m[3] * px + m[0] * py) / det;
            float v[3];
            sample_rgb(rgb, w, h, sx, sy, v);
            size_t idx = (size_t)y * (size_t)out_size + (size_t)x;
            blob[idx] = v[0];
            blob[plane + idx] = v[1];
            blob[plane * 2 + idx] = v[2];
        }
    }
    return 0;
}

float perception_sharpness(const float *blob, int out_size) {
    if (!blob || out_size < 3) return 0.0f;
    size_t plane = (size_t)out_size * (size_t)out_size;
    double sum = 0.0, sum2 = 0.0;
    int n = 0;
    for (int y = 1; y < out_size - 1; y++) {
        for (int x = 1; x < out_size - 1; x++) {
            size_t idx = (size_t)y * (size_t)out_size + (size_t)x;
            double g[5];
            const size_t off[5] = { idx, idx - (size_t)out_size,
                                    idx + (size_t)out_size, idx - 1, idx + 1 };
            for (int k = 0; k < 5; k++) {
                size_t o = off[k];
                g[k] = 0.299 * blob[o] + 0.587 * blob[plane + o] +
                       0.114 * blob[plane * 2 + o];
            }
            double lap = 4.0 * g[0] - g[1] - g[2] - g[3] - g[4];
            sum += lap;
            sum2 += lap * lap;
            n++;
        }
    }
    if (n <= 0) return 0.0f;
    double mean = sum / n;
    double var = sum2 / n - mean * mean;
    return var > 0 ? (float)var : 0.0f;
}

// ---- engine ----------------------------------------------------------------

static int first_float_input(const OnnxModel *m, char *name, size_t cap) {
    if (!m || m->n_inputs <= 0) return -1;
    const OnnxValue *in = &m->inputs[0];
    if (in->dtype != ONNX_FLOAT) return -1;
    snprintf(name, cap, "%s", in->name ? in->name : "");
    return 0;
}

PerceptionEngine *perception_engine_open(char *err, size_t cap) {
    PerceptionStatus ys;
    perception_resolve("yunet", &ys);
    if (!ys.ready) {
        if (err) snprintf(err, cap, "yunet: %s",
                          ys.problem[0] ? ys.problem : "not installed");
        return NULL;
    }
    PerceptionEngine *e = calloc(1, sizeof *e);
    if (!e) {
        if (err) snprintf(err, cap, "perception engine: out of memory");
        return NULL;
    }
    e->score_threshold = 0.9f;
    e->nms_threshold = 0.3f;
    char e2[512] = "";
    e->ymodel = onnx_load(ys.graph, e2, sizeof e2);
    if (!e->ymodel || !(e->yexec = ox_create_cpu(e->ymodel, e2, sizeof e2))) {
        if (err) snprintf(err, cap, "yunet: %s", e2[0] ? e2 : "load failed");
        goto fail;
    }
    if (first_float_input(e->ymodel, e->y_in, sizeof e->y_in) != 0) {
        if (err) snprintf(err, cap, "yunet: graph has no float input");
        goto fail;
    }
    e->in_w = ys.input_width > 0 ? ys.input_width : 640;
    e->in_h = ys.input_height > 0 ? ys.input_height : 640;
    if ((e->in_w % 32) != 0 || (e->in_h % 32) != 0 || e->in_w > 4096 ||
        e->in_h > 4096) {
        if (err) snprintf(err, cap, "yunet: bad input size %dx%d", e->in_w,
                          e->in_h);
        goto fail;
    }
    e->ybuf = malloc((size_t)3 * (size_t)e->in_w * (size_t)e->in_h *
                     sizeof *e->ybuf);
    if (!e->ybuf) {
        if (err) snprintf(err, cap, "perception engine: out of memory");
        goto fail;
    }

    PerceptionStatus ss;
    perception_resolve("sface", &ss);
    if (ss.ready) {
        char serr[512] = "";
        e->smodel = onnx_load(ss.graph, serr, sizeof serr);
        if (e->smodel)
            e->sexec = ox_create_cpu(e->smodel, serr, sizeof serr);
        if (e->smodel && e->sexec &&
            first_float_input(e->smodel, e->s_in, sizeof e->s_in) == 0 &&
            e->smodel->n_outputs > 0) {
            snprintf(e->s_out, sizeof e->s_out, "%s",
                     e->smodel->outputs[0].name);
            const OnnxValue *ov = &e->smodel->outputs[0];
            int dim = ov->n_dims > 0 ? (int)ov->dims[ov->n_dims - 1] : 0;
            if (dim <= 0 && ss.output_dim > 0) dim = ss.output_dim;
            if (dim <= 0 || dim > 4096) dim = 128;
            e->s_dim = dim;
            e->s_size = ss.input_width > 0 ? ss.input_width : 112;
            if (e->s_size <= 0 || e->s_size > 1024) e->s_size = 112;
            e->sbuf = malloc((size_t)3 * (size_t)e->s_size *
                             (size_t)e->s_size * sizeof *e->sbuf);
            if (!e->sbuf) {
                // SFace is optional: drop it instead of failing detection.
                ox_free(e->sexec);
                onnx_free(e->smodel);
                e->sexec = NULL;
                e->smodel = NULL;
            }
        } else {
            ox_free(e->sexec);
            onnx_free(e->smodel);
            e->sexec = NULL;
            e->smodel = NULL;
        }
    }
    return e;

fail:
    perception_engine_free(e);
    return NULL;
}

void perception_engine_free(PerceptionEngine *e) {
    if (!e) return;
    ox_free(e->yexec);
    onnx_free(e->ymodel);
    ox_free(e->sexec);
    onnx_free(e->smodel);
    free(e->ybuf);
    free(e->sbuf);
    free(e);
}

int perception_engine_has_sface(const PerceptionEngine *e) {
    return e && e->sexec && e->sbuf && e->s_dim > 0;
}

void perception_engine_set_thresholds(PerceptionEngine *e, float score,
                                      float nms) {
    if (!e) return;
    if (score > 0.0f && score <= 1.0f) e->score_threshold = score;
    if (nms > 0.0f && nms <= 1.0f) e->nms_threshold = nms;
}

static int engine_detect(void *ctx, const unsigned char *rgb, int w, int h,
                         PerceptionFace *out, int max, char *err, size_t cap) {
    PerceptionEngine *e = ctx;
    if (!e || !e->yexec) {
        if (err) snprintf(err, cap, "yunet: engine not open");
        return -1;
    }
    if (!rgb || w <= 0 || h <= 0 || !out || max <= 0) return 0;
    float scale = 1.0f, off_x = 0, off_y = 0;
    if (yunet_preprocess(rgb, w, h, e->in_w, e->in_h, e->ybuf, &scale,
                         &off_x, &off_y) != 0) {
        if (err) snprintf(err, cap, "yunet: preprocess failed");
        return -1;
    }
    int64_t dims[4] = { 1, 3, e->in_h, e->in_w };
    char e2[512] = "";
    if (ox_set_input(e->yexec, e->y_in, ONNX_FLOAT, dims, 4, e->ybuf) != 0) {
        if (err) snprintf(err, cap, "yunet: input %s rejected", e->y_in);
        return -1;
    }
    if (ox_run(e->yexec, e2, sizeof e2) != 0) {
        if (err) snprintf(err, cap, "yunet run: %s", e2);
        return -1;
    }
    static const int strides[3] = { 8, 16, 32 };
    PerceptionFace tmp[PE_FACE_MAX];
    int have = 0;
    for (int i = 0; i < 3; i++) {
        char cname[32], oname[32], bname[32], kname[32];
        snprintf(cname, sizeof cname, "cls_%d", strides[i]);
        snprintf(oname, sizeof oname, "obj_%d", strides[i]);
        snprintf(bname, sizeof bname, "bbox_%d", strides[i]);
        snprintf(kname, sizeof kname, "kps_%d", strides[i]);
        const OtTensor *cl = ox_get(e->yexec, cname);
        const OtTensor *ob = ox_get(e->yexec, oname);
        const OtTensor *bb = ox_get(e->yexec, bname);
        const OtTensor *kp = ox_get(e->yexec, kname);
        int rows = e->in_h / strides[i], cols = e->in_w / strides[i];
        size_t n = (size_t)rows * (size_t)cols;
        if (!cl || !ob || !bb || !kp || cl->nelem != n || ob->nelem != n ||
            bb->nelem != n * 4 || kp->nelem != n * 10) {
            if (err) snprintf(err, cap, "yunet: unexpected output shape %s",
                              cname);
            return -1;
        }
        if (have >= PE_FACE_MAX) break;
        have += yunet_decode_grid((const float *)cl->data,
                                  (const float *)ob->data,
                                  (const float *)bb->data,
                                  (const float *)kp->data, rows, cols,
                                  strides[i], e->score_threshold, tmp + have,
                                  PE_FACE_MAX - have);
    }
    int kept = perception_nms(tmp, have, e->nms_threshold);
    if (kept > max) kept = max;
    if (kept > 0) {
        memcpy(out, tmp, (size_t)kept * sizeof *out);
        yunet_map_to_source(out, kept, scale, off_x, off_y);
    }
    return kept;
}

static int engine_embed(void *ctx, const unsigned char *rgb, int w, int h,
                        const PerceptionFace *face, float *out, int out_cap,
                        int *dim, char *err, size_t err_cap) {
    PerceptionEngine *e = ctx;
    if (!perception_engine_has_sface(e)) {
        if (err) snprintf(err, err_cap, "sface: model not available");
        return -1;
    }
    if (!out || !dim || out_cap < e->s_dim) {
        if (err) snprintf(err, err_cap, "sface: output buffer too small");
        return -1;
    }
    if (sface_preprocess(rgb, w, h, face, e->s_size, e->sbuf) != 0) {
        if (err) snprintf(err, err_cap, "sface: alignment failed");
        return -1;
    }
    int64_t dims[4] = { 1, 3, e->s_size, e->s_size };
    char e2[512] = "";
    if (ox_set_input(e->sexec, e->s_in, ONNX_FLOAT, dims, 4, e->sbuf) != 0) {
        if (err) snprintf(err, err_cap, "sface: input %s rejected", e->s_in);
        return -1;
    }
    if (ox_run(e->sexec, e2, sizeof e2) != 0) {
        if (err) snprintf(err, err_cap, "sface run: %s", e2);
        return -1;
    }
    const OtTensor *t = ox_get(e->sexec, e->s_out);
    if (!t || t->dtype != ONNX_FLOAT || t->nelem < (size_t)e->s_dim) {
        if (err) snprintf(err, err_cap, "sface: bad embedding output");
        return -1;
    }
    const float *src = t->data;
    double norm = 0.0;
    for (int i = 0; i < e->s_dim; i++) norm += (double)src[i] * src[i];
    norm = sqrt(norm);
    if (norm <= 1e-12) {
        if (err) snprintf(err, err_cap, "sface: zero embedding");
        return -1;
    }
    for (int i = 0; i < e->s_dim; i++) out[i] = (float)(src[i] / norm);
    *dim = e->s_dim;
    return 0;
}

PerceptionBackend perception_engine_backend(PerceptionEngine *e) {
    PerceptionBackend b;
    memset(&b, 0, sizeof b);
    b.ctx = e;
    b.detect = engine_detect;
    b.embed = engine_embed;
    b.close = NULL;
    return b;
}
