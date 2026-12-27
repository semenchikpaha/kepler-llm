// perception.c — lightweight perception model discovery (see perception.h).
#include "perception.h"

#include "kl_platform.h"
#include "kl_util.h"
#include "manifest.h"
#include "model_dir.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *key;
    const char *family;
    const char *env_model;
    const char *default_dir;
    const char *default_graph;
    int input_width;
    int input_height;
    int output_dim;
} PerceptionSpec;

static const PerceptionSpec g_specs[PERCEPTION_FAMILY_COUNT] = {
    { "yunet", "yunet", "KEPLER_YUNET_MODEL", "yunet", "model.onnx",
      640, 640, 0 },
    { "sface", "sface", "KEPLER_SFACE_MODEL", "sface", "model.onnx",
      112, 112, 128 },
    { "person", "mediapipe-person", "KEPLER_PERSON_MODEL", "person",
      "model.onnx", 224, 224, 0 },
    { "nanodet", "nanodet", "KEPLER_NANODET_MODEL", "nanodet", "model.onnx",
      416, 416, 0 },
};

static const PerceptionSpec *spec_find(const char *key_or_family) {
    if (!key_or_family) return NULL;
    for (int i = 0; i < PERCEPTION_FAMILY_COUNT; i++) {
        if (!strcmp(key_or_family, g_specs[i].key) ||
            !strcmp(key_or_family, g_specs[i].family))
            return &g_specs[i];
    }
    // Common aliases from the package/README naming.
    if (!strcmp(key_or_family, "mediapipe")) return &g_specs[2];
    if (!strcmp(key_or_family, "face")) return &g_specs[0];
    if (!strcmp(key_or_family, "face_embedding")) return &g_specs[1];
    return NULL;
}

const char *perception_family_at(int i) {
    return i >= 0 && i < PERCEPTION_FAMILY_COUNT ? g_specs[i].family : NULL;
}

const char *perception_family_for_key(const char *key) {
    const PerceptionSpec *s = spec_find(key);
    return s ? s->family : NULL;
}

const char *perception_key_for_family(const char *family) {
    const PerceptionSpec *s = spec_find(family);
    return s ? s->key : NULL;
}

static int have_file(const char *path) {
    KlFileInfo fi;
    return path && *path && kl_file_info(path, &fi) == 0 && fi.regular;
}

static void status_from_model(const PerceptionSpec *spec, const char *model,
                              PerceptionStatus *st) {
    snprintf(st->key, sizeof st->key, "%s", spec->key);
    snprintf(st->family, sizeof st->family, "%s", spec->family);
    snprintf(st->model, sizeof st->model, "%s", model);
    if (model_is_dir(model)) {
        snprintf(st->dir, sizeof st->dir, "%s", model);
    } else {
        kl_path_dirname(model, st->dir, sizeof st->dir);
    }
    model_manifest_path(model, NULL, st->manifest, sizeof st->manifest);
    st->input_width = spec->input_width;
    st->input_height = spec->input_height;
    st->output_dim = spec->output_dim;

    KeplerManifest mf;
    char merr[256];
    int mrc = manifest_load(&mf, st->manifest, merr, sizeof merr);
    if (mrc < 0) {
        snprintf(st->problem, sizeof st->problem, "bad manifest %s: %s",
                 st->manifest, merr);
        return;
    }
    const char *mg = mrc == 0 ? manifest_get(&mf, "graph") : NULL;
    if (mg && *mg) {
        model_side_path(model, mg, st->graph, sizeof st->graph);
    } else if (model_is_dir(model)) {
        model_side_path(model, spec->default_graph, st->graph,
                        sizeof st->graph);
    } else {
        snprintf(st->graph, sizeof st->graph, "%s", model);
    }
    if (mrc == 0) {
        const char *mk = manifest_get(&mf, "kind");
        if (mk && *mk && strcmp(mk, "perception")) {
            snprintf(st->problem, sizeof st->problem,
                     "manifest kind is '%s', expected 'perception'", mk);
            manifest_free(&mf);
            return;
        }
        const char *mfam = manifest_get(&mf, "family");
        if (mfam && *mfam && strcmp(mfam, spec->family)) {
            snprintf(st->problem, sizeof st->problem,
                     "manifest family is '%s', expected '%s'", mfam,
                     spec->family);
            manifest_free(&mf);
            return;
        }
        int w = manifest_int(&mf, "input_width", spec->input_width);
        int h = manifest_int(&mf, "input_height", spec->input_height);
        int d = manifest_int(&mf, "output_dim", spec->output_dim);
        if (w > 0 && w <= 4096) st->input_width = w;
        if (h > 0 && h <= 4096) st->input_height = h;
        if (d >= 0 && d <= 4096) st->output_dim = d;
        manifest_free(&mf);
    }
    if (!st->graph[0] || !have_file(st->graph)) {
        snprintf(st->problem, sizeof st->problem, "graph missing: %s",
                 st->graph[0] ? st->graph : spec->default_graph);
        return;
    }
    st->ready = 1;
}

static void resolve_model(const PerceptionSpec *spec, const char *model,
                          PerceptionStatus *st) {
    memset(st, 0, sizeof *st);
    st->found = 1;
    status_from_model(spec, model, st);
}

void perception_resolve(const char *family, PerceptionStatus *st) {
    if (!st) return;
    memset(st, 0, sizeof *st);
    const PerceptionSpec *spec = spec_find(family);
    if (!spec) {
        snprintf(st->problem, sizeof st->problem,
                 "unknown perception family '%s'", family ? family : "");
        return;
    }
    snprintf(st->key, sizeof st->key, "%s", spec->key);
    snprintf(st->family, sizeof st->family, "%s", spec->family);
    st->input_width = spec->input_width;
    st->input_height = spec->input_height;
    st->output_dim = spec->output_dim;

    const char *env = getenv(spec->env_model);
    if (env && *env) {
        resolve_model(spec, env, st);
        return;
    }

    char root[PERCEPTION_PATH_MAX], base[PERCEPTION_PATH_MAX];
    if (kl_platform_app_dir(KLLM_APPDIR_DATA, "kepler", root, sizeof root) != 0) {
        snprintf(st->problem, sizeof st->problem,
                 "no model (run: kepler vision pull %s)", spec->key);
        return;
    }
    snprintf(base, sizeof base, "%s/perception", root);

    // Preferred directory first (what `kepler vision pull` creates).
    char pref[PERCEPTION_PATH_MAX];
    snprintf(pref, sizeof pref, "%s/%s", base, spec->default_dir);
    if (model_is_dir(pref)) {
        resolve_model(spec, pref, st);
        if (st->ready) return;
        // A broken preferred directory is reported if nothing else matches.
    }

    // Then any immediate subdirectory whose manifest names this family.
    KlDirList list;
    if (kl_dir_list(base, NULL, 0, &list, NULL, 0) == 0) {
        for (size_t i = 0; i < list.count; i++) {
            char cand[PERCEPTION_PATH_MAX];
            snprintf(cand, sizeof cand, "%s/%s", base, list.names[i]);
            if (!model_is_dir(cand)) continue;
            if (!strcmp(cand, pref)) continue;
            char mp[PERCEPTION_PATH_MAX], merr[128];
            model_manifest_path(cand, NULL, mp, sizeof mp);
            KeplerManifest mf;
            if (manifest_load(&mf, mp, merr, sizeof merr) != 0) continue;
            const char *mk = manifest_get(&mf, "kind");
            const char *mfam = manifest_get(&mf, "family");
            int match = mk && !strcmp(mk, "perception") && mfam &&
                        !strcmp(mfam, spec->family);
            manifest_free(&mf);
            if (!match) continue;
            resolve_model(spec, cand, st);
            if (st->ready) {
                kl_dir_list_free(&list);
                return;
            }
        }
        kl_dir_list_free(&list);
    }

    if (!st->found) {
        snprintf(st->problem, sizeof st->problem,
                 "no model (run: kepler vision pull %s)", spec->key);
    }
}

int perception_find_dir(const char *family, char *out, size_t cap) {
    PerceptionStatus st;
    perception_resolve(family, &st);
    if (!st.ready) return 0;
    if (out && cap) snprintf(out, cap, "%s", st.dir);
    return 1;
}
