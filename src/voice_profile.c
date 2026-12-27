// voice_profile.c — see include/voice_profile.h.
#include "voice_profile.h"

#include "kl_compat.h"
#include "kl_platform.h"
#include "kl_util.h"
#include "speaker.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VP_MAX_PRINTS 256
#define VP_MAX_DIM 4096
#define VP_MAX_FILE (16u << 20)

typedef struct {
    char name[VP_NAME_MAX];
    float *vec;
    int dim;
} VpEntry;

struct VoiceBook {
    VpEntry *e;
    int n, cap;
};

const char *voice_profile_path(void) {
    static char path[1024];
    const char *env = getenv("KEPLER_VOICE_PROFILE");
    if (env && *env) return env;
    char dir[768];
    if (kl_platform_app_dir(KLLM_APPDIR_DATA, "kepler", dir, sizeof dir) != 0)
        snprintf(dir, sizeof dir, ".");
    snprintf(path, sizeof path, "%s/voices/reference.json", dir);
    return path;
}

int voice_profile_valid_name(const char *name) {
    if (!name || !*name) return 0;
    size_t n = strlen(name);
    if (n >= VP_NAME_MAX) return 0;
    const char *s = name;
    while (isspace((unsigned char)*s)) s++;
    if (!*s) return 0;
    const char *e = name + n;
    while (e > s && isspace((unsigned char)e[-1])) e--;
    if (e - s > 60) return 0;
    for (const char *p = name; p < name + n; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20 || c == 0x7f) return 0;
        if (c == ':' || c == '"' || c == '\\' || c == '[' || c == ']') return 0;
    }
    return 1;
}

static void trim_name(const char *in, char out[VP_NAME_MAX]) {
    const char *s = in;
    while (isspace((unsigned char)*s)) s++;
    const char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) e--;
    size_t n = (size_t)(e - s);
    if (n >= VP_NAME_MAX) n = VP_NAME_MAX - 1;
    memcpy(out, s, n);
    out[n] = 0;
}

VoiceBook *voice_book_load(char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    VoiceBook *b = calloc(1, sizeof *b);
    if (!b) {
        if (err) snprintf(err, cap, "voice profiles: out of memory");
        return NULL;
    }
    const char *path = voice_profile_path();
    FILE *f = fopen(path, "rb");
    if (!f) {
        if (errno == ENOENT) return b;
        if (err) snprintf(err, cap, "cannot open %s: %s", path, strerror(errno));
        voice_book_free(b);
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); if (err) snprintf(err, cap, "cannot read voice profiles"); voice_book_free(b); return NULL; }
    long sz = ftell(f);
    if (sz < 0 || (unsigned long)sz > VP_MAX_FILE) {
        fclose(f);
        if (err) snprintf(err, cap, "voice profile file is too large");
        voice_book_free(b);
        return NULL;
    }
    rewind(f);
    char *text = malloc((size_t)sz + 1);
    if (!text) { fclose(f); voice_book_free(b); if (err) snprintf(err, cap, "out of memory"); return NULL; }
    size_t got = fread(text, 1, (size_t)sz, f);
    fclose(f);
    text[got] = 0;

    // Minimal parser for the shape we write: {"voices":[{"name":"...",
    // "embedding":[v0,v1,...]},...]}. Unknown keys are skipped.
    const char *p = text;
    const char *voices = strstr(p, "\"voices\"");
    if (voices) {
        p = strchr(voices, '[');
        if (!p) {
            if (err) snprintf(err, cap, "voice profiles: missing voices array");
            free(text);
            voice_book_free(b);
            return NULL;
        }
        p++;
        while (*p) {
            p = strchr(p, '{');
            if (!p) break;
            const char *end = strchr(p, '}');
            if (!end) break;
            const char *obj = p;
            // Find "name":"..." within this object (bounded by `end`).
            const char *q = strstr(obj, "\"name\"");
            char name[VP_NAME_MAX] = {0};
            if (q && q < end) {
                q = strchr(q, ':');
                if (q && q < end) {
                    q++;
                    while (q < end && isspace((unsigned char)*q)) q++;
                    if (q < end && *q == '"') {
                        q++;
                        size_t j = 0;
                        while (q < end && *q != '"') {
                            if (*q == '\\' && q + 1 < end) q++;
                            if (j + 1 < sizeof name) name[j++] = *q;
                            q++;
                        }
                        name[j] = 0;
                    }
                }
            }
            const char *em = strstr(obj, "\"embedding\"");
            float *vec = NULL;
            int dim = 0, vcap = 0;
            if (em && em < end) {
                const char *a = strchr(em, '[');
                if (a && a < end) {
                    a++;
                    while (a < end && *a != ']') {
                        while (a < end && (isspace((unsigned char)*a) || *a == ',')) a++;
                        if (a >= end || *a == ']') break;
                        char *next = NULL;
                        errno = 0;
                        double v = strtod(a, &next);
                        if (errno || next == a || !isfinite(v)) break;
                        a = next;
                        if (dim == vcap) {
                            int nc = vcap ? vcap * 2 : 256;
                            if (nc > VP_MAX_DIM) nc = VP_MAX_DIM;
                            if (nc <= dim) break;
                            float *nv = realloc(vec, (size_t)nc * sizeof *nv);
                            if (!nv) break;
                            vec = nv;
                            vcap = nc;
                        }
                        vec[dim++] = (float)v;
                    }
                }
            }
            int ok = 0;
            if (dim > 0 && name[0] && b->n < VP_MAX_PRINTS) {
                char e2[128] = {0};
                ok = voice_book_add(b, name, vec, dim, e2, sizeof e2) == 0;
            }
            free(vec);
            p = end + 1;
            if (!ok && name[0]) {
                // malformed entry: keep parsing? fail loudly so bad files are noticed.
                if (err) snprintf(err, cap, "voice profiles: invalid entry '%s'", name);
                free(text);
                voice_book_free(b);
                return NULL;
            }
        }
    }
    free(text);
    return b;
}

void voice_book_free(VoiceBook *b) {
    if (!b) return;
    for (int i = 0; i < b->n; i++) free(b->e[i].vec);
    free(b->e);
    free(b);
}

int voice_book_add(VoiceBook *b, const char *name, const float *vec, int dim,
                   char *err, size_t cap) {
    if (!b || !name || !vec) {
        if (err) snprintf(err, cap, "voice profile: missing input");
        return -1;
    }
    if (!voice_profile_valid_name(name)) {
        if (err) snprintf(err, cap,
                          "voice profile: name must be 1..60 printable chars without : \" \\ [ ]");
        return -1;
    }
    if (dim <= 0 || dim > VP_MAX_DIM) {
        if (err) snprintf(err, cap, "voice profile: bad embedding size %d", dim);
        return -1;
    }
    if (b->n >= VP_MAX_PRINTS) {
        if (err) snprintf(err, cap, "voice profile: too many prints (max %d)", VP_MAX_PRINTS);
        return -1;
    }
    double ss = 0.0;
    for (int i = 0; i < dim; i++) {
        if (!isfinite(vec[i])) {
            if (err) snprintf(err, cap, "voice profile: embedding has a non-finite value");
            return -1;
        }
        ss += (double)vec[i] * vec[i];
    }
    if (ss <= 1e-24) {
        if (err) snprintf(err, cap, "voice profile: embedding is all zeros");
        return -1;
    }
    if (b->n == b->cap) {
        int nc = b->cap ? b->cap * 2 : 8;
        VpEntry *ne = realloc(b->e, (size_t)nc * sizeof *ne);
        if (!ne) {
            if (err) snprintf(err, cap, "voice profile: out of memory");
            return -1;
        }
        b->e = ne;
        b->cap = nc;
    }
    char clean[VP_NAME_MAX];
    trim_name(name, clean);
    if (!voice_profile_valid_name(clean)) {
        if (err) snprintf(err, cap, "voice profile: invalid name");
        return -1;
    }
    VpEntry *e = &b->e[b->n];
    memset(e, 0, sizeof *e);
    snprintf(e->name, sizeof e->name, "%s", clean);
    e->vec = malloc((size_t)dim * sizeof *e->vec);
    if (!e->vec) {
        if (err) snprintf(err, cap, "voice profile: out of memory");
        return -1;
    }
    double inv = 1.0 / sqrt(ss);
    for (int i = 0; i < dim; i++) e->vec[i] = (float)(vec[i] * inv);
    e->dim = dim;
    b->n++;
    return 0;
}

int voice_book_forget(VoiceBook *b, const char *name) {
    if (!b || !name) return 0;
    char clean[VP_NAME_MAX];
    trim_name(name, clean);
    int removed = 0, w = 0;
    for (int i = 0; i < b->n; i++) {
        if (!strcmp(b->e[i].name, clean)) {
            free(b->e[i].vec);
            removed++;
            continue;
        }
        if (w != i) b->e[w] = b->e[i];
        w++;
    }
    b->n = w;
    return removed > 0;
}

int voice_book_count(const VoiceBook *b) { return b ? b->n : 0; }

const char *voice_book_name(const VoiceBook *b, int i) {
    return b && i >= 0 && i < b->n ? b->e[i].name : NULL;
}

const float *voice_book_vec(const VoiceBook *b, int i, int *dim) {
    if (!b || i < 0 || i >= b->n) {
        if (dim) *dim = 0;
        return NULL;
    }
    if (dim) *dim = b->e[i].dim;
    return b->e[i].vec;
}

int voice_book_unique_count(const VoiceBook *b) {
    if (!b) return 0;
    int n = 0;
    for (int i = 0; i < b->n; i++) {
        int seen = 0;
        for (int j = 0; j < i; j++)
            if (!strcmp(b->e[i].name, b->e[j].name)) { seen = 1; break; }
        if (!seen) n++;
    }
    return n;
}

static int unique_first(const VoiceBook *b, int u) {
    int n = 0;
    for (int i = 0; i < b->n; i++) {
        int seen = 0;
        for (int j = 0; j < i; j++)
            if (!strcmp(b->e[i].name, b->e[j].name)) { seen = 1; break; }
        if (!seen) {
            if (n == u) return i;
            n++;
        }
    }
    return -1;
}

const char *voice_book_unique_name(const VoiceBook *b, int u) {
    int i = unique_first(b, u);
    return i < 0 ? NULL : b->e[i].name;
}

int voice_book_unique_prints(const VoiceBook *b, int u) {
    int i = unique_first(b, u);
    if (i < 0) return 0;
    int c = 0;
    for (int j = 0; j < b->n; j++)
        if (!strcmp(b->e[j].name, b->e[i].name)) c++;
    return c;
}

// Normalised average of every print stored for unique person `u`. Returns 0
// when the dimensions of the prints disagree (treated as no match).
static int person_mean(const VoiceBook *b, int u, float *out, int *dim_out) {
    int first = unique_first(b, u);
    if (first < 0) return -1;
    int dim = b->e[first].dim;
    double *acc = calloc((size_t)dim, sizeof *acc);
    if (!acc) return -1;
    const char *name = b->e[first].name;
    int count = 0;
    for (int i = 0; i < b->n; i++) {
        if (strcmp(b->e[i].name, name) || b->e[i].dim != dim) continue;
        for (int d = 0; d < dim; d++) acc[d] += b->e[i].vec[d];
        count++;
    }
    double ss = 0.0;
    for (int d = 0; d < dim; d++) {
        acc[d] /= count;
        ss += acc[d] * acc[d];
    }
    if (ss <= 1e-24) { free(acc); return -1; }
    double inv = 1.0 / sqrt(ss);
    for (int d = 0; d < dim; d++) out[d] = (float)(acc[d] * inv);
    free(acc);
    *dim_out = dim;
    return 0;
}

int voice_book_identify(const VoiceBook *b, const float *vec, int dim,
                        float threshold, float margin) {
    if (!b || !vec || dim <= 0 || b->n == 0) return -1;
    double ss = 0.0;
    for (int d = 0; d < dim; d++) ss += (double)vec[d] * vec[d];
    if (ss <= 1e-24) return -1;
    float *query = malloc((size_t)dim * sizeof *query);
    float *mean = malloc((size_t)dim * sizeof *mean);
    if (!query || !mean) { free(query); free(mean); return -1; }
    double inv = 1.0 / sqrt(ss);
    for (int d = 0; d < dim; d++) query[d] = (float)(vec[d] * inv);

    int nu = voice_book_unique_count(b);
    int best = -1;
    float best_s = -2.0f, second_s = -2.0f;
    for (int u = 0; u < nu; u++) {
        int md = 0;
        if (person_mean(b, u, mean, &md) || md != dim) continue;
        float s = speaker_cosine(query, mean, dim);
        if (s > best_s) {
            second_s = best_s;
            best_s = s;
            best = u;
        } else if (s > second_s) {
            second_s = s;
        }
    }
    free(query);
    free(mean);
    if (best < 0 || best_s < threshold) return -1;
    if (nu > 1 && best_s - second_s < margin) return -1;
    return best;
}

typedef struct {
    const VoiceBook *b;
} SaveCtx;

static int write_book_json(FILE *f, void *ctx) {
    const VoiceBook *b = ctx;
    if (fputs("{\n  \"version\": 1,\n  \"voices\": [\n", f) == EOF) return -1;
    for (int i = 0; i < b->n; i++) {
        const VpEntry *e = &b->e[i];
        if (fprintf(f, "    {\"name\": \"%s\", \"embedding\": [", e->name) < 0)
            return -1;
        for (int d = 0; d < e->dim; d++) {
            if (fprintf(f, "%s%.7g", d ? ", " : "", e->vec[d]) < 0) return -1;
        }
        if (fprintf(f, "]}%s\n", i + 1 < b->n ? "," : "") < 0) return -1;
    }
    if (fputs("  ]\n}\n", f) == EOF) return -1;
    return 0;
}

int voice_book_save(const VoiceBook *b, char *err, size_t cap) {
    if (!b) {
        if (err) snprintf(err, cap, "voice profiles: no book");
        return -1;
    }
    const char *path = voice_profile_path();
    char dir[1024];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = 0;
        if (dir[0]) kl_mkdir_p(dir);
    }
    char werr[256] = {0};
    if (kl_write_file_atomic_mode(path, write_book_json, (void *)b, 0600,
                                  werr, sizeof werr) != 0) {
        if (err) snprintf(err, cap, "cannot save %s: %s", path,
                          werr[0] ? werr : "write failed");
        return -1;
    }
    return 0;
}
