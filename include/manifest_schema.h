// manifest_schema.h — cold-path description of the flat per-model kepler.json.
//
// Loaders stay permissive: unknown keys and newer sections are ignored so an
// older build can read a newer manifest. This table is for validation and
// diagnostics: it names each documented key, which pipeline kinds use it,
// its expected scalar type and what it means. `kepler debug manifest` and
// tools/model_info use it to report typos, misplaced keys and type mistakes
// before a model is opened.
#ifndef KLLM_MANIFEST_SCHEMA_H
#define KLLM_MANIFEST_SCHEMA_H

#include "manifest.h"

// One bit per pipeline kind registered in include/pipelines.h.
#define KLLM_MKIND_TTS    (1u << 0)
#define KLLM_MKIND_ASR    (1u << 1)
#define KLLM_MKIND_VAD    (1u << 2)
#define KLLM_MKIND_VISION (1u << 3)
#define KLLM_MKIND_AUDIO  (1u << 4)
#define KLLM_MKIND_SPEAKER (1u << 5)
#define KLLM_MKIND_PERCEPTION (1u << 6)
#define KLLM_MKIND_ALL    (KLLM_MKIND_TTS | KLLM_MKIND_ASR | KLLM_MKIND_VAD | \
                           KLLM_MKIND_VISION | KLLM_MKIND_AUDIO | \
                           KLLM_MKIND_SPEAKER | KLLM_MKIND_PERCEPTION)

typedef enum {
    KLLM_MANIFEST_STRING = 0,   // scalar text
    KLLM_MANIFEST_INT,          // base-10 integer
    KLLM_MANIFEST_INT_OR_STRING // e.g. speaker: number or voice name
} KllmManifestType;

typedef struct {
    const char *key;
    unsigned kind_mask;
    KllmManifestType type;
    const char *semantics;
} KllmManifestKeyInfo;

int kllm_manifest_key_count(void);
const KllmManifestKeyInfo *kllm_manifest_key_at(int i);
// Exact match on key, or NULL.
const KllmManifestKeyInfo *kllm_manifest_key_find(const char *key);
// Pipeline kind name -> KLLM_MKIND_* bit, or 0 for an unknown kind.
unsigned kllm_manifest_kind_bit(const char *kind);
const char *kllm_manifest_type_name(KllmManifestType type);

typedef struct {
    const char *level;    // "error" or "warning"
    const char *key;      // offending key, or NULL for a whole-manifest check
    const char *message;  // valid only during the callback
} KllmManifestDiag;

typedef void (*KllmManifestDiagFn)(void *ctx, const KllmManifestDiag *d);

// Check a loaded manifest against the schema for `expected_kind` (may be
// NULL/empty when the caller does not know the pipeline kind). Emits
// diagnostics through `fn` (may be NULL) and returns the number of errors.
// Warnings do not fail validation: unknown keys, keys used by another
// pipeline, non-integer values for integer keys, duplicate keys and unknown
// families are warnings, matching the permissive loader contract.
int kllm_manifest_check(const KeplerManifest *m, const char *expected_kind,
                        KllmManifestDiagFn fn, void *ctx);

#endif
