// speaker.c — see include/speaker.h.
#include "speaker.h"
#include "pipeline.h"
#include "pipelines.h"
#include "model_dir.h"
#include "kl_platform.h"
#include "kl_compat.h"

#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define SPK_RATE    16000
#define SPK_FRAME   400      // 25 ms
#define SPK_HOP     160      // 10 ms
#define SPK_NFFT    512      // next power of two
#define SPK_NBINS   256      // nfft / 2, Kaldi skips the Nyquist bin
#define SPK_NMEL    80
#define SPK_LOW     20.0f
#define SPK_HIGH    7600.0f
#define SPK_EMB_MAX 4096

struct SpeakerEngine {
    OnnxPipeline pipe;
    int dim;
};

static double hz_to_mel(double f) {
    return 1127.0 * log(1.0 + f / 700.0);
}

// In-place radix-2 FFT, same convention as audio_front.c (sum x[n]e^-iwt).
static void fft512(double *re, double *im) {
    const int n = SPK_NFFT;
    for (int i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            double tr = re[i]; re[i] = re[j]; re[j] = tr;
            double ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
    }
    for (int len = 2; len <= n; len <<= 1) {
        double ang = -2.0 * M_PI / len;
        double wr = cos(ang), wi = sin(ang);
        for (int i = 0; i < n; i += len) {
            double cr = 1.0, ci = 0.0;
            for (int k = 0; k < len / 2; k++) {
                int a = i + k, b = a + len / 2;
                double xr = re[b] * cr - im[b] * ci;
                double xi = re[b] * ci + im[b] * cr;
                re[b] = re[a] - xr; im[b] = im[a] - xi;
                re[a] += xr;        im[a] += xi;
                double nr = cr * wr - ci * wi;
                ci = cr * wi + ci * wr;
                cr = nr;
            }
        }
    }
}

static void build_mel(float *w) {
    const double fft_bin_width = (double)SPK_RATE / SPK_NFFT;
    const double mel_lo = hz_to_mel(SPK_LOW);
    const double mel_hi = hz_to_mel(SPK_HIGH);
    const double delta = (mel_hi - mel_lo) / (SPK_NMEL + 1);
    for (int m = 0; m < SPK_NMEL; m++) {
        double left = mel_lo + m * delta;
        double center = mel_lo + (m + 1) * delta;
        double right = mel_lo + (m + 2) * delta;
        for (int k = 0; k < SPK_NBINS; k++) {
            double mel = hz_to_mel(fft_bin_width * k);
            float v = 0.0f;
            if (mel > left && mel < right) {
                if (mel <= center) v = (float)((mel - left) / (center - left));
                else v = (float)((right - mel) / (right - center));
            }
            w[(size_t)m * SPK_NBINS + k] = v;
        }
    }
}

// Kaldi fbank features for one clip, row-major [T][80], global mean removed.
static float *spk_fbank(const float *pcm, int n, int *T_out) {
    *T_out = 0;
    if (!pcm || n <= 0) return NULL;
    int T = (n + SPK_HOP / 2) / SPK_HOP;
    if (T <= 0) return NULL;
    if (T > 20000) T = 20000;
    float *feat = malloc((size_t)T * SPK_NMEL * sizeof *feat);
    float *mel = malloc((size_t)SPK_NMEL * SPK_NBINS * sizeof *mel);
    double *win = malloc(SPK_FRAME * sizeof *win);
    double *frame = malloc(SPK_NFFT * sizeof *frame);
    double *im = malloc(SPK_NFFT * sizeof *im);
    double *power = malloc(SPK_NBINS * sizeof *power);
    if (!feat || !mel || !win || !frame || !im || !power) {
        free(feat); free(mel); free(win); free(frame); free(im); free(power);
        return NULL;
    }
    build_mel(mel);
    const double a = 2.0 * M_PI / (SPK_FRAME - 1);
    for (int i = 0; i < SPK_FRAME; i++) {
        double c = 0.5 - 0.5 * cos(a * i);
        win[i] = pow(c, 0.85);
    }
    for (int t = 0; t < T; t++) {
        int64_t mid = (int64_t)SPK_HOP * t + SPK_HOP / 2;
        int64_t start = mid - SPK_FRAME / 2;
        double sum = 0.0;
        for (int s = 0; s < SPK_FRAME; s++) {
            int64_t idx = start + s;
            while (idx < 0 || idx >= n) {
                if (idx < 0) idx = -idx - 1;
                else idx = 2LL * n - 1 - idx;
            }
            frame[s] = (double)pcm[idx];
            sum += frame[s];
        }
        double mean = sum / SPK_FRAME;
        for (int s = 0; s < SPK_FRAME; s++) frame[s] -= mean;
        for (int s = SPK_FRAME - 1; s > 0; s--) frame[s] -= 0.97 * frame[s - 1];
        frame[0] -= 0.97 * frame[0];
        for (int s = 0; s < SPK_FRAME; s++) frame[s] *= win[s];
        for (int s = SPK_FRAME; s < SPK_NFFT; s++) frame[s] = 0.0;
        memset(im, 0, SPK_NFFT * sizeof *im);
        fft512(frame, im);
        for (int k = 0; k < SPK_NBINS; k++)
            power[k] = frame[k] * frame[k] + im[k] * im[k];
        float *row = feat + (size_t)t * SPK_NMEL;
        for (int m = 0; m < SPK_NMEL; m++) {
            float e = 0.0f;
            const float *w = mel + (size_t)m * SPK_NBINS;
            for (int k = 0; k < SPK_NBINS; k++) e += w[k] * (float)power[k];
            if (e < FLT_EPSILON) e = FLT_EPSILON;
            row[m] = logf(e);
        }
    }
    for (int m = 0; m < SPK_NMEL; m++) {
        double mean = 0.0;
        for (int t = 0; t < T; t++) mean += feat[(size_t)t * SPK_NMEL + m];
        mean /= T;
        for (int t = 0; t < T; t++) feat[(size_t)t * SPK_NMEL + m] -= (float)mean;
    }
    free(mel); free(win); free(frame); free(im); free(power);
    *T_out = T;
    return feat;
}

static const char *speaker_hf_snapshot(char *buf, size_t cap) {
    char home[512], base[512];
    if (kl_platform_home_dir(home, sizeof home) != 0) return NULL;
    if (snprintf(base, sizeof base,
                 "%s/.cache/huggingface/hub/models--csukuangfj--speaker-embedding-models/"
                 "snapshots", home) >= (int)sizeof base)
        return NULL;
    KlDirList list;
    if (kl_dir_list(base, NULL, 0, &list, NULL, 0) != 0) return NULL;
    const char *found = NULL;
    for (size_t i = 0; i < list.count && !found; i++) {
        char cand[512];
        if (snprintf(cand, sizeof cand, "%s/%s/"
                     "3dspeaker_speech_campplus_sv_zh_en_16k-common_advanced.onnx",
                     base, list.names[i]) >= (int)sizeof cand)
            continue;
        if (!kl_file_regular(cand)) continue;
        snprintf(buf, cap, "%s", cand);
        found = buf;
    }
    kl_dir_list_free(&list);
    return found;
}

const char *speaker_default_model(void) {
    static char buf[PIPELINE_PATH];
    const KllmPipelineKind *k = kllm_pipeline_find("speaker");
    const char *e = k ? getenv(k->env_model) : NULL;
    if (e && *e) return e;
    char dir[PIPELINE_PATH];
    if (kllm_pipeline_find_installed(k, dir, sizeof dir))
        return snprintf(buf, sizeof buf, "%s", dir) < (int)sizeof buf ? buf : NULL;
    return speaker_hf_snapshot(buf, sizeof buf);
}

SpeakerEngine *speaker_open(const char *path, char *err, size_t cap) {
    const char *m = path && *path ? path : speaker_default_model();
    if (!m || !*m) {
        if (err) snprintf(err, cap, "speaker: no model (run: kepler voice pull speaker-campplus)");
        return NULL;
    }
    SpeakerEngine *s = calloc(1, sizeof *s);
    if (!s) {
        if (err) snprintf(err, cap, "speaker: oom");
        return NULL;
    }
    char e[512] = {0};
    char mp[PIPELINE_PATH];
    model_manifest_path(m, "KEPLER_SPEAKER_MANIFEST", mp, sizeof mp);
    if (!model_is_dir(m) && !kl_file_regular(mp)) {
        // A bare ONNX path (probes, ad-hoc experiments) needs no manifest.
        snprintf(s->pipe.graph, sizeof s->pipe.graph, "%s", m);
        s->pipe.model = onnx_load(m, e, sizeof e);
        if (s->pipe.model) s->pipe.exec = ox_create_cpu(s->pipe.model, e, sizeof e);
        if (!s->pipe.model || !s->pipe.exec) {
            if (err) snprintf(err, cap, "speaker: %s", e[0] ? e : "load failed");
            pipeline_close(&s->pipe);
            free(s);
            return NULL;
        }
    } else if (pipeline_resolve_kind(&s->pipe, "speaker", m, e, sizeof e) ||
               pipeline_open_cpu(&s->pipe, e, sizeof e)) {
        if (err) snprintf(err, cap, "speaker: %s", e);
        pipeline_close(&s->pipe);
        free(s);
        return NULL;
    }
    const OnnxModel *om = s->pipe.model;
    int dim = om && om->n_outputs > 0
              ? (int)om->outputs[0].dims[om->outputs[0].n_dims - 1] : 0;
    if (dim <= 0 || dim > SPK_EMB_MAX) {
        if (err) snprintf(err, cap, "speaker: bad output dimension %d", dim);
        pipeline_close(&s->pipe);
        free(s);
        return NULL;
    }
    s->dim = dim;
    return s;
}

void speaker_close(SpeakerEngine *s) {
    if (!s) return;
    pipeline_close(&s->pipe);
    free(s);
}

int speaker_dim(const SpeakerEngine *s) { return s ? s->dim : 0; }

int speaker_embed_f32(SpeakerEngine *s, const float *pcm, int n, float *out,
                      char *err, size_t cap) {
    if (!s || !out) {
        if (err) snprintf(err, cap, "speaker: null engine/output");
        return -1;
    }
    memset(out, 0, (size_t)s->dim * sizeof *out);
    int T = 0;
    float *feat = spk_fbank(pcm, n, &T);
    if (!feat || T <= 0) {
        free(feat);
        if (!pcm || n <= 0) {
            if (err) snprintf(err, cap, "speaker: empty audio");
            return -1;
        }
        return 0;   // too short for one frame: zero fingerprint
    }
    const OnnxModel *om = s->pipe.model;
    const OnnxValue *in = om && om->n_inputs > 0 ? &om->inputs[0] : NULL;
    const OnnxValue *ov = om && om->n_outputs > 0 ? &om->outputs[0] : NULL;
    if (!in || !ov) {
        free(feat);
        if (err) snprintf(err, cap, "speaker: graph has no input/output");
        return -1;
    }
    int64_t dims[3] = { 1, T, SPK_NMEL };
    char e[512] = {0};
    if (ox_set_input(s->pipe.exec, in->name, ONNX_FLOAT, dims, 3, feat)) {
        free(feat);
        if (err) snprintf(err, cap, "speaker: input %s rejected", in->name);
        return -1;
    }
    free(feat);
    if (ox_run(s->pipe.exec, e, sizeof e)) {
        if (err) snprintf(err, cap, "speaker: run: %s", e);
        return -1;
    }
    const OtTensor *t = ox_get(s->pipe.exec, ov->name);
    if (!t || t->dtype != ONNX_FLOAT || t->nelem < (size_t)s->dim) {
        if (err) snprintf(err, cap, "speaker: bad embedding output");
        return -1;
    }
    const float *src = t->data;
    double norm = 0.0;
    for (int i = 0; i < s->dim; i++) norm += (double)src[i] * src[i];
    norm = sqrt(norm);
    if (norm > 1e-12)
        for (int i = 0; i < s->dim; i++) out[i] = (float)(src[i] / norm);
    return 0;
}

int speaker_embed(SpeakerEngine *s, const short *pcm, int n, float *out,
                  char *err, size_t cap) {
    if (!pcm || n <= 0) {
        if (out && s) memset(out, 0, (size_t)s->dim * sizeof *out);
        if (err) snprintf(err, cap, "speaker: empty audio");
        return -1;
    }
    float *f = malloc((size_t)n * sizeof *f);
    if (!f) {
        if (err) snprintf(err, cap, "speaker: oom");
        return -1;
    }
    for (int i = 0; i < n; i++) f[i] = (float)pcm[i] / 32768.0f;
    int rc = speaker_embed_f32(s, f, n, out, err, cap);
    free(f);
    return rc;
}

float speaker_cosine(const float *a, const float *b, int dim) {
    if (!a || !b || dim <= 0) return 0.0f;
    double na = 0.0, nb = 0.0, dot = 0.0;
    for (int i = 0; i < dim; i++) {
        na += (double)a[i] * a[i];
        nb += (double)b[i] * b[i];
        dot += (double)a[i] * b[i];
    }
    if (na <= 1e-24 || nb <= 1e-24) return 0.0f;
    return (float)(dot / sqrt(na * nb));
}

int speaker_cluster(const float *vectors, int n, int dim, float threshold,
                    int count, int *labels) {
    if (n <= 0) return 0;
    if (!vectors || dim <= 0 || !labels) return 0;
    double *avg = malloc((size_t)n * (size_t)n * sizeof *avg);
    double *norm = malloc((size_t)n * sizeof *norm);
    int *sizes = malloc((size_t)n * sizeof *sizes);
    int *owner = malloc((size_t)n * sizeof *owner);
    int *alive = malloc((size_t)n * sizeof *alive);
    if (!avg || !norm || !sizes || !owner || !alive) {
        free(avg); free(norm); free(sizes); free(owner); free(alive);
        for (int i = 0; i < n; i++) labels[i] = 0;
        return 1;
    }
    for (int i = 0; i < n; i++) {
        double s = 0.0;
        for (int d = 0; d < dim; d++) {
            double v = vectors[(size_t)i * dim + d];
            s += v * v;
        }
        norm[i] = s > 1e-24 ? sqrt(s) : 1.0;
        sizes[i] = 1;
        owner[i] = i;
        alive[i] = 1;
    }
    for (int i = 0; i < n; i++)
        for (int j = 0; j < n; j++) {
            double dot = 0.0;
            for (int d = 0; d < dim; d++)
                dot += (double)vectors[(size_t)i * dim + d] *
                       vectors[(size_t)j * dim + d];
            avg[(size_t)i * n + j] = i == j ? -1e300 : dot / (norm[i] * norm[j]);
        }
    int groups = n;
    while (groups > 1) {
        int a = -1, b = -1;
        double best = -1e300;
        for (int i = 0; i < n; i++) if (alive[i])
            for (int j = i + 1; j < n; j++) if (alive[j]) {
                double v = avg[(size_t)i * n + j];
                if (v > best) { best = v; a = i; b = j; }
            }
        if (a < 0) break;
        if ((count > 0 && groups <= count) ||
            (count <= 0 && best < (double)threshold))
            break;
        double sa = sizes[a], sb = sizes[b];
        for (int j = 0; j < n; j++) if (alive[j] && j != a && j != b) {
            double v = (sa * avg[(size_t)a * n + j] + sb * avg[(size_t)b * n + j]) /
                       (sa + sb);
            avg[(size_t)a * n + j] = avg[(size_t)j * n + a] = v;
        }
        avg[(size_t)a * n + a] = -1e300;
        alive[b] = 0;
        sizes[a] += sizes[b];
        for (int i = 0; i < n; i++)
            if (owner[i] == b) owner[i] = a;
        groups--;
    }
    // Renumber roots in order of first appearance (deterministic).
    int roots[256];
    int *map = n > 256 ? malloc((size_t)n * sizeof *map) : NULL;
    int *map_local = map ? map : roots;
    if (n > 256 && !map) {
        free(avg); free(norm); free(sizes); free(owner); free(alive);
        for (int i = 0; i < n; i++) labels[i] = 0;
        return 1;
    }
    int nc = 0;
    for (int i = 0; i < n; i++) {
        int r = owner[i], found = -1;
        for (int c = 0; c < nc; c++) if (map_local[c] == r) { found = c; break; }
        if (found < 0) {
            map_local[nc] = r;
            found = nc++;
        }
        labels[i] = found;
    }
    free(map);
    free(avg); free(norm); free(sizes); free(owner); free(alive);
    return nc;
}

int speaker_identify(const float *vectors, int n, int dim,
                     const float *refs, int nrefs, float threshold,
                     float margin, int *out) {
    if (!vectors || !refs || !out || n <= 0 || nrefs <= 0 || dim <= 0) return 0;
    for (int i = 0; i < n; i++) {
        const float *v = vectors + (size_t)i * dim;
        int best = -1;
        float bs = -2.0f, ss = -2.0f;
        for (int r = 0; r < nrefs; r++) {
            float s = speaker_cosine(v, refs + (size_t)r * dim, dim);
            if (s > bs) { ss = bs; bs = s; best = r; }
            else if (s > ss) ss = s;
        }
        out[i] = (best >= 0 && bs >= threshold && (nrefs == 1 || bs - ss >= margin))
                 ? best + 1 : 0;
    }
    return 0;
}
