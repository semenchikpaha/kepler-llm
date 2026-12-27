// manifest_schema.c — see manifest_schema.h.
#include "manifest_schema.h"

#include "families.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const KllmManifestKeyInfo k_keys[] = {
    { "kind", KLLM_MKIND_ALL, KLLM_MANIFEST_STRING,
      "pipeline kind: tts, asr, vad, vision, audio, speaker or perception" },
    { "family", KLLM_MKIND_ALL, KLLM_MANIFEST_STRING,
      "model family from include/families.h" },
    { "graph", KLLM_MKIND_TTS | KLLM_MKIND_ASR | KLLM_MKIND_VAD |
      KLLM_MKIND_SPEAKER | KLLM_MKIND_PERCEPTION, KLLM_MANIFEST_STRING,
      "main ONNX graph file" },
    { "mmproj", KLLM_MKIND_VISION | KLLM_MKIND_AUDIO, KLLM_MANIFEST_STRING,
      "multimodal projector GGUF file" },
    { "vocab", KLLM_MKIND_ASR, KLLM_MANIFEST_STRING,
      "tokenizer vocabulary file" },
    { "mel", KLLM_MKIND_ASR, KLLM_MANIFEST_STRING,
      "mel filterbank matrix file" },
    { "audio_input", KLLM_MKIND_ASR | KLLM_MKIND_VAD, KLLM_MANIFEST_STRING,
      "graph input name for mel features" },
    { "length_input", KLLM_MKIND_ASR | KLLM_MKIND_VAD, KLLM_MANIFEST_STRING,
      "graph input name for feature lengths" },
    { "logits_output", KLLM_MKIND_ASR | KLLM_MKIND_VAD, KLLM_MANIFEST_STRING,
      "graph output name for logits" },
    { "decoder", KLLM_MKIND_ASR, KLLM_MANIFEST_STRING,
      "RNN-T prediction network graph file" },
    { "joint", KLLM_MKIND_ASR, KLLM_MANIFEST_STRING,
      "RNN-T joint network graph file" },
    { "encoded_output", KLLM_MKIND_ASR, KLLM_MANIFEST_STRING,
      "RNN-T encoder output tensor name" },
    { "lengths_output", KLLM_MKIND_ASR, KLLM_MANIFEST_STRING,
      "RNN-T encoder lengths output tensor name" },
    { "max_tokens_per_step", KLLM_MKIND_ASR, KLLM_MANIFEST_INT,
      "RNN-T non-blank token limit per frame (1..1024, default 10)" },
    { "frontend", KLLM_MKIND_ASR, KLLM_MANIFEST_STRING,
      "streaming frontend graph file" },
    { "vocab_format", KLLM_MKIND_ASR, KLLM_MANIFEST_STRING,
      "vocabulary layout: indexed or lines" },
    { "future_context_ms", KLLM_MKIND_ASR, KLLM_MANIFEST_INT,
      "streaming right context in ms, multiple of 40 (default 640)" },
    { "text_input", KLLM_MKIND_TTS, KLLM_MANIFEST_STRING,
      "graph input name for token ids" },
    { "mask_input", KLLM_MKIND_TTS, KLLM_MANIFEST_STRING,
      "graph input name for the attention mask" },
    { "sid_input", KLLM_MKIND_TTS, KLLM_MANIFEST_STRING,
      "graph input name for the speaker id" },
    { "audio_output", KLLM_MKIND_TTS, KLLM_MANIFEST_STRING,
      "graph output name for the waveform" },
    { "dur_graph", KLLM_MKIND_TTS, KLLM_MANIFEST_STRING,
      "Silero duration predictor graph file" },
    { "pitch_graph", KLLM_MKIND_TTS, KLLM_MANIFEST_STRING,
      "Silero pitch predictor graph file" },
    { "vocoder_graph", KLLM_MKIND_TTS, KLLM_MANIFEST_STRING,
      "Silero vocoder graph file" },
    { "text_config", KLLM_MKIND_TTS, KLLM_MANIFEST_STRING,
      "Silero text frontend JSON file" },
    { "ngram_graph", KLLM_MKIND_TTS, KLLM_MANIFEST_STRING,
      "Silero ngram classifier graph file" },
    { "ngrams", KLLM_MKIND_TTS, KLLM_MANIFEST_STRING,
      "Silero ngram/accent table file" },
    { "rate", KLLM_MKIND_TTS, KLLM_MANIFEST_INT,
      "output sample rate in Hz" },
    { "text_profile", KLLM_MKIND_TTS, KLLM_MANIFEST_STRING,
      "text frontend profile: mms or grapheme" },
    { "speaker", KLLM_MKIND_TTS, KLLM_MANIFEST_INT_OR_STRING,
      "speaker number or voice name" },
    { "framework", KLLM_MKIND_SPEAKER, KLLM_MANIFEST_STRING,
      "embedding model framework (e.g. 3d-speaker)" },
    { "sample_rate", KLLM_MKIND_SPEAKER, KLLM_MANIFEST_INT,
      "expected input sample rate in Hz" },
    { "output_dim", KLLM_MKIND_SPEAKER | KLLM_MKIND_PERCEPTION,
      KLLM_MANIFEST_INT, "embedding vector length" },
    { "normalize_samples", KLLM_MKIND_SPEAKER, KLLM_MANIFEST_INT,
      "1 when samples must be scaled to [-1, 1]" },
    { "feature_normalize_type", KLLM_MKIND_SPEAKER, KLLM_MANIFEST_STRING,
      "feature normalisation (e.g. global-mean)" },
    { "input_width", KLLM_MKIND_PERCEPTION, KLLM_MANIFEST_INT,
      "graph input width in pixels" },
    { "input_height", KLLM_MKIND_PERCEPTION, KLLM_MANIFEST_INT,
      "graph input height in pixels" },
};
#define K_KEY_N ((int)(sizeof k_keys / sizeof k_keys[0]))

int kllm_manifest_key_count(void) { return K_KEY_N; }

const KllmManifestKeyInfo *kllm_manifest_key_at(int i) {
    return i >= 0 && i < K_KEY_N ? &k_keys[i] : NULL;
}

const KllmManifestKeyInfo *kllm_manifest_key_find(const char *key) {
    if (!key || !*key) return NULL;
    for (int i = 0; i < K_KEY_N; i++)
        if (!strcmp(k_keys[i].key, key)) return &k_keys[i];
    return NULL;
}

unsigned kllm_manifest_kind_bit(const char *kind) {
    if (!kind) return 0;
    if (!strcmp(kind, "tts"))    return KLLM_MKIND_TTS;
    if (!strcmp(kind, "asr"))    return KLLM_MKIND_ASR;
    if (!strcmp(kind, "vad"))    return KLLM_MKIND_VAD;
    if (!strcmp(kind, "vision")) return KLLM_MKIND_VISION;
    if (!strcmp(kind, "audio"))  return KLLM_MKIND_AUDIO;
    if (!strcmp(kind, "speaker")) return KLLM_MKIND_SPEAKER;
    if (!strcmp(kind, "perception")) return KLLM_MKIND_PERCEPTION;
    return 0;
}

const char *kllm_manifest_type_name(KllmManifestType type) {
    switch (type) {
        case KLLM_MANIFEST_STRING:        return "string";
        case KLLM_MANIFEST_INT:           return "int";
        case KLLM_MANIFEST_INT_OR_STRING: return "int|string";
        default:                          return "unknown";
    }
}

static int value_is_int(const char *s) {
    if (!s || !*s) return 0;
    errno = 0;
    char *end = NULL;
    long x = strtol(s, &end, 10);
    if (errno || end == s || *end) return 0;
    return x >= INT_MIN && x <= INT_MAX;
}

static void emit(KllmManifestDiagFn fn, void *ctx, const char *level,
                 const char *key, const char *msg) {
    if (!fn) return;
    KllmManifestDiag d = { level, key, msg };
    fn(ctx, &d);
}

int kllm_manifest_check(const KeplerManifest *m, const char *expected_kind,
                        KllmManifestDiagFn fn, void *ctx) {
    if (!m) return 0;
    int errors = 0;
    int has_kind = expected_kind && *expected_kind;
    unsigned kbit = has_kind ? kllm_manifest_kind_bit(expected_kind) : 0;
    char msg[256];

    const char *mk = manifest_get(m, "kind");
    if (has_kind && mk && *mk && strcmp(mk, expected_kind)) {
        snprintf(msg, sizeof msg, "manifest kind '%s', expected '%s'",
                 mk, expected_kind);
        emit(fn, ctx, "error", "kind", msg);
        errors++;
    }
    const char *fam = manifest_get(m, "family");
    if (has_kind && kbit && fam && *fam &&
        !kllm_family_find(expected_kind, fam)) {
        snprintf(msg, sizeof msg, "unknown family '%s' for kind '%s'",
                 fam, expected_kind);
        emit(fn, ctx, "warning", "family", msg);
    }

    for (int i = 0; i < m->n; i++) {
        const char *key = m->key[i];
        const char *val = m->val[i];
        int dup = 0;
        for (int j = 0; j < i; j++)
            if (!strcmp(m->key[j], key)) { dup = 1; break; }
        if (dup) {
            snprintf(msg, sizeof msg,
                     "duplicate key (the first value is used)");
            emit(fn, ctx, "warning", key, msg);
        }
        const KllmManifestKeyInfo *ki = kllm_manifest_key_find(key);
        if (!ki) {
            snprintf(msg, sizeof msg, "key is not in the manifest schema");
            emit(fn, ctx, "warning", key, msg);
            continue;
        }
        if (has_kind && kbit && !(ki->kind_mask & kbit)) {
            snprintf(msg, sizeof msg,
                     "key is not used by pipeline kind '%s'", expected_kind);
            emit(fn, ctx, "warning", key, msg);
        }
        if (ki->type == KLLM_MANIFEST_INT && !value_is_int(val)) {
            snprintf(msg, sizeof msg, "expected an integer, got '%s'", val);
            emit(fn, ctx, "warning", key, msg);
        }
    }
    return errors;
}
