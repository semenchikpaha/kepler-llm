// speaker.h — native CAM++ speaker embeddings and cosine clustering.
//
// The embedding model (3D-Speaker CAM++ exported to ONNX) takes Kaldi
// fbank features [T, 80] and returns a 192-dimensional voice fingerprint.
// Features use the sherpa-onnx configuration for this model: 25 ms Povey
// framed every 10 ms, reflection-padded edges, DC removal, pre-emphasis 0.97,
// 512-point FFT, 80 HTK mel bins from 20 to 7600 Hz, natural log with a hard
// float-epsilon floor, then per-dimension global mean subtraction.  The
// output is L2-normalised, so cosine similarity is a dot product.
#ifndef KLLM_SPEAKER_H
#define KLLM_SPEAKER_H

#include <stddef.h>

typedef struct SpeakerEngine SpeakerEngine;

// Default model directory: KEPLER_SPEAKER_ONNX, then an installed kind=speaker
// directory under ~/.local/share/kepler/speaker, then the Hugging Face cache.
// Returns a static/generated path or NULL.
const char *speaker_default_model(void);

// Open an ONNX speaker-embedding model (file or directory with kepler.json).
// NULL discovers the default model. Returns NULL with err filled.
SpeakerEngine *speaker_open(const char *path, char *err, size_t cap);
void speaker_close(SpeakerEngine *s);
int speaker_dim(const SpeakerEngine *s);

// Embed 16 kHz mono audio. `pcm` is signed 16-bit; the float variant takes
// samples in [-1, 1] (what sherpa-onnx feeds). `out` must hold
// speaker_dim() values and receives a unit vector (zeros when the clip has no
// complete feature frame). Returns 0, or -1 with err filled on failure.
int speaker_embed(SpeakerEngine *s, const short *pcm, int n, float *out,
                  char *err, size_t cap);
int speaker_embed_f32(SpeakerEngine *s, const float *pcm, int n, float *out,
                      char *err, size_t cap);

// Cosine similarity of two vectors (unit vectors give plain dot product).
float speaker_cosine(const float *a, const float *b, int dim);

// Agglomerative average-linkage clustering with cosine similarity.
// `vectors` is n consecutive rows of `dim` floats. Merging stops when the
// best average similarity drops below `threshold`, or when `count` > 0 and
// that many clusters remain. `labels` receives one cluster id per vector in
// 0..clusters-1; returns the cluster count (0 when n <= 0).
int speaker_cluster(const float *vectors, int n, int dim, float threshold,
                    int count, int *labels);

// Match each vector against known voice references (rows of `refs`).
// `out[i]` is 1..nrefs for the best match with cosine >= threshold and a
// margin over the runner-up >= margin, otherwise 0.
int speaker_identify(const float *vectors, int n, int dim,
                     const float *refs, int nrefs, float threshold,
                     float margin, int *out);

#endif // KLLM_SPEAKER_H
