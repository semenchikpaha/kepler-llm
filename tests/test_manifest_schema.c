// test_manifest_schema — the documented kepler.json keys stay complete and
// diagnostics catch typos, misplaced keys and bad integer values without
// making the permissive loader stricter.
#include "manifest_schema.h"
#include "pipelines.h"
#include "kl_platform.h"
#include "test_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;
static void check(int ok, const char *what) {
    if (!ok) { printf("FAIL %s\n", what); fails++; }
    else     printf("ok   %s\n", what);
}

typedef struct {
    int n;
    char level[16][16];
    char key[16][64];
    char msg[16][160];
} Diags;

static void collect(void *ctx, const KllmManifestDiag *d) {
    Diags *l = ctx;
    if (l->n >= 16) return;
    snprintf(l->level[l->n], sizeof l->level[0], "%s", d->level ? d->level : "");
    snprintf(l->key[l->n], sizeof l->key[0], "%s", d->key ? d->key : "");
    snprintf(l->msg[l->n], sizeof l->msg[0], "%s", d->message ? d->message : "");
    l->n++;
}

static int has_diag(const Diags *l, const char *level, const char *key,
                    const char *substr) {
    for (int i = 0; i < l->n; i++) {
        if (level && strcmp(l->level[i], level)) continue;
        if (key && strcmp(l->key[i], key)) continue;
        if (substr && !strstr(l->msg[i], substr)) continue;
        return 1;
    }
    return 0;
}

static int load_tmp(KeplerManifest *m, const char *text) {
    static char path[512];
    if (kl_temp_file_create("test_manifest_schema", ".json", path,
                            sizeof path, NULL, 0) != 0)
        return -1;
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    fputs(text, f);
    fclose(f);
    char err[256] = "";
    int rc = manifest_load(m, path, err, sizeof err);
    kl_file_remove(path, NULL, 0);
    return rc;
}

static int run_check(const char *text, const char *kind, Diags *diags) {
    KeplerManifest m;
    if (load_tmp(&m, text) != 0) return -99;
    memset(diags, 0, sizeof *diags);
    int errors = kllm_manifest_check(&m, kind, collect, diags);
    manifest_free(&m);
    return errors;
}

int main(void) {
    int n = kllm_manifest_key_count();
    check(n >= 25, "schema lists the documented manifest keys");
    check(kllm_manifest_key_at(-1) == NULL && kllm_manifest_key_at(n) == NULL,
          "key table bounds are enforced");

    int dup = 0;
    unsigned all_bits = 0;
    for (int i = 0; i < n; i++) {
        const KllmManifestKeyInfo *k = kllm_manifest_key_at(i);
        check(k && k->key && *k->key && k->semantics && *k->semantics,
              "key and semantics are set");
        check(k && k->kind_mask != 0 && (k->kind_mask & ~KLLM_MKIND_ALL) == 0,
              "kind mask only names registered pipelines");
        check(k && k->type >= KLLM_MANIFEST_STRING &&
              k->type <= KLLM_MANIFEST_INT_OR_STRING,
              "value type is valid");
        if (k) all_bits |= k->kind_mask;
        for (int j = 0; j < i; j++) {
            const KllmManifestKeyInfo *g = kllm_manifest_key_at(j);
            if (g && k && !strcmp(g->key, k->key)) dup++;
        }
        check(k && kllm_manifest_key_find(k->key) == k,
              "lookup finds its own key");
    }
    check(!dup, "no duplicate schema key");
    check(all_bits == KLLM_MKIND_ALL, "every pipeline kind has documented keys");

    for (int i = 0; i < kllm_pipeline_count(); i++) {
        const KllmPipelineKind *p = kllm_pipeline_at(i);
        check(p && kllm_manifest_kind_bit(p->kind) != 0,
              "every registered pipeline kind has a schema bit");
    }
    check(kllm_manifest_kind_bit("bogus") == 0 &&
          kllm_manifest_kind_bit(NULL) == 0,
          "unknown pipeline kind has no bit");
    check(kllm_manifest_key_find(NULL) == NULL &&
          kllm_manifest_key_find("") == NULL &&
          kllm_manifest_key_find("nope") == NULL,
          "lookup rejects NULL, empty and unknown keys");

    const KllmManifestKeyInfo *graph = kllm_manifest_key_find("graph");
    const KllmManifestKeyInfo *mmproj = kllm_manifest_key_find("mmproj");
    const KllmManifestKeyInfo *decoder = kllm_manifest_key_find("decoder");
    const KllmManifestKeyInfo *rate = kllm_manifest_key_find("rate");
    const KllmManifestKeyInfo *speaker = kllm_manifest_key_find("speaker");
    check(graph && (graph->kind_mask & KLLM_MKIND_ASR) &&
          !(graph->kind_mask & KLLM_MKIND_VISION),
          "graph belongs to onnx pipelines, not vision");
    check(mmproj && (mmproj->kind_mask & (KLLM_MKIND_VISION | KLLM_MKIND_AUDIO)) &&
          !(mmproj->kind_mask & KLLM_MKIND_TTS),
          "mmproj belongs to vision/audio only");
    check(decoder && decoder->kind_mask == KLLM_MKIND_ASR &&
          rate && rate->kind_mask == KLLM_MKIND_TTS &&
          rate->type == KLLM_MANIFEST_INT,
          "decoder/rate are scoped to asr/tts");
    check(speaker && speaker->type == KLLM_MANIFEST_INT_OR_STRING,
          "speaker accepts a number or a voice name");
    check(!strcmp(kllm_manifest_type_name(KLLM_MANIFEST_STRING), "string") &&
          !strcmp(kllm_manifest_type_name(KLLM_MANIFEST_INT), "int") &&
          !strcmp(kllm_manifest_type_name(KLLM_MANIFEST_INT_OR_STRING),
                  "int|string") &&
          !strcmp(kllm_manifest_type_name((KllmManifestType)99), "unknown"),
          "type names are printable");

    Diags d;
    int err = run_check("{\"kind\":\"tts\",\"family\":\"vits\","
                        "\"graph\":\"model.onnx\",\"rate\":16000,"
                        "\"speaker\":\"xenia\"}", "tts", &d);
    check(err == 0 && d.n == 0, "a valid tts manifest has no diagnostics");
    err = run_check("{\"kind\":\"tts\",\"rate\":48000,\"speaker\":4}",
                    "tts", &d);
    check(err == 0 && d.n == 0, "numeric speaker and rate are clean");

    err = run_check("{\"kind\":\"tts\",\"rate\":\"fast\"}", "tts", &d);
    check(err == 0 && has_diag(&d, "warning", "rate", "integer"),
          "non-integer value for an int key warns");

    err = run_check("{\"kind\":\"tts\",\"raet\":16000}", "tts", &d);
    check(err == 0 && has_diag(&d, "warning", "raet", "schema"),
          "unknown key warns about the schema");

    err = run_check("{\"kind\":\"tts\",\"mmproj\":\"m.gguf\"}", "tts", &d);
    check(err == 0 && has_diag(&d, "warning", "mmproj", "not used"),
          "key from another pipeline warns");

    err = run_check("{\"kind\":\"asr\",\"graph\":\"g.onnx\"}", "tts", &d);
    check(err == 1 && has_diag(&d, "error", "kind", "expected 'tts'"),
          "kind mismatch is an error");

    err = run_check("{\"kind\":\"tts\",\"family\":\"nope\"}", "tts", &d);
    check(err == 0 && has_diag(&d, "warning", "family", "unknown family"),
          "unknown family warns");

    err = run_check("{\"kind\":\"tts\",\"rate\":16000,\"rate\":8000}",
                    "tts", &d);
    check(err == 0 && has_diag(&d, "warning", "rate", "duplicate"),
          "duplicate key warns");

    err = run_check("{\"mystery\":1}", NULL, &d);
    check(err == 0 && has_diag(&d, "warning", "mystery", "schema") &&
          d.n == 1, "without a kind only unknown keys are reported");

    check(kllm_manifest_check(NULL, "tts", NULL, NULL) == 0,
          "NULL manifest is a no-op");

    printf(fails ? "test_manifest_schema: %d failure(s)\n"
                 : "test_manifest_schema: all checks passed\n", fails);
    return fails ? 1 : 0;
}
