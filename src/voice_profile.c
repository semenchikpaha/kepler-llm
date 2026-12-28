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
    char role[VP_ROLE_MAX];
    char person[VP_PERSON_MAX];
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

static int role_valid(const char *role) {
    return role && (!strcmp(role, "owner") || !strcmp(role, "member") ||
                    !strcmp(role, "guest"));
}

// Copy the trimmed role; empty/unknown becomes "member". Returns 0 when the
// explicit role is malformed.
static int role_norm(const char *in, char out[VP_ROLE_MAX]) {
    out[0] = 0;
    if (!in || !*in) return 0;
    if (!role_valid(in)) return -1;
    snprintf(out, VP_ROLE_MAX, "%s", in);
    return 0;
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
            char role[VP_ROLE_MAX] = {0};
            const char *rl = strstr(obj, "\"role\"");
            if (rl && rl < end) {
                rl = strchr(rl, ':');
                if (rl && rl < end) {
                    rl++;
                    while (rl < end && isspace((unsigned char)*rl)) rl++;
                    if (rl < end && *rl == '"') {
                        rl++;
                        size_t j = 0;
                        while (rl < end && *rl != '"') {
                            if (*rl == '\\' && rl + 1 < end) rl++;
                            if (j + 1 < sizeof role) role[j++] = *rl;
                            rl++;
                        }
                        role[j] = 0;
                    }
                }
            }
            if (role[0] && !role_valid(role)) role[0] = 0;
            char person[VP_PERSON_MAX] = {0};
            const char *pr = strstr(obj, "\"person\"");
            if (pr && pr < end) {
                pr = strchr(pr, ':');
                if (pr && pr < end) {
                    pr++;
                    while (pr < end && isspace((unsigned char)*pr)) pr++;
                    if (pr < end && *pr == '"') {
                        pr++;
                        size_t j = 0;
                        while (pr < end && *pr != '"') {
                            if (*pr == '\\' && pr + 1 < end) pr++;
                            if (j + 1 < sizeof person) person[j++] = *pr;
                            pr++;
                        }
                        person[j] = 0;
                    }
                }
            }
            for (const unsigned char *q = (const unsigned char *)person; *q; q++)
                if (*q < 0x20 || *q == 0x7f || *q == '\\') { person[0] = 0; break; }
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
                ok = voice_book_add_role(b, name, role[0] ? role : NULL, vec,
                                         dim, e2, sizeof e2) == 0;
                if (ok && person[0])
                    (void)voice_book_set_person(b, name, person);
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
    return voice_book_add_role(b, name, NULL, vec, dim, err, cap);
}

static const char *book_owner_name(const VoiceBook *b) {
    if (!b) return NULL;
    for (int i = 0; i < b->n; i++)
        if (b->e[i].role[0] && !strcmp(b->e[i].role, "owner"))
            return b->e[i].name;
    return NULL;
}

static int book_has_person(const VoiceBook *b, const char *clean) {
    if (!b) return 0;
    for (int i = 0; i < b->n; i++)
        if (!strcmp(b->e[i].name, clean)) return 1;
    return 0;
}

int voice_book_add_role(VoiceBook *b, const char *name, const char *role,
                        const float *vec, int dim, char *err, size_t cap) {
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
    char clean[VP_NAME_MAX];
    trim_name(name, clean);
    if (!voice_profile_valid_name(clean)) {
        if (err) snprintf(err, cap, "voice profile: invalid name");
        return -1;
    }
    char want_role[VP_ROLE_MAX] = {0};
    if (role_norm(role, want_role) != 0) {
        if (err) snprintf(err, cap,
                          "voice profile: role must be owner, member or guest");
        return -1;
    }
    const char *existing_role = voice_book_role(b, clean);
    if (existing_role) {
        if (want_role[0] && strcmp(want_role, existing_role) != 0) {
            if (err) snprintf(err, cap,
                              "voice profile: \"%s\" is already %s; use explicit "
                              "role transfer", clean, existing_role);
            return -1;
        }
        snprintf(want_role, sizeof want_role, "%s", existing_role);
    } else {
        if (!want_role[0])
            snprintf(want_role, sizeof want_role, "%s",
                     book_owner_name(b) ? "member" : "owner");
        const char *owner = book_owner_name(b);
        if (!strcmp(want_role, "owner") && owner && strcmp(owner, clean) != 0) {
            if (err) snprintf(err, cap,
                              "voice profile: owner \"%s\" already exists; "
                              "transfer ownership explicitly first", owner);
            return -1;
        }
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
    VpEntry *e = &b->e[b->n];
    memset(e, 0, sizeof *e);
    snprintf(e->name, sizeof e->name, "%s", clean);
    snprintf(e->role, sizeof e->role, "%s", want_role);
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

const char *voice_book_role(const VoiceBook *b, const char *name) {
    if (!b || !name) return NULL;
    char clean[VP_NAME_MAX];
    trim_name(name, clean);
    for (int i = 0; i < b->n; i++)
        if (!strcmp(b->e[i].name, clean))
            return b->e[i].role[0] ? b->e[i].role : "member";
    return NULL;
}

const char *voice_book_person(const VoiceBook *b, const char *name) {
    if (!b || !name) return NULL;
    char clean[VP_NAME_MAX];
    trim_name(name, clean);
    for (int i = 0; i < b->n; i++)
        if (!strcmp(b->e[i].name, clean)) return b->e[i].person;
    return NULL;
}

int voice_book_set_person(VoiceBook *b, const char *name, const char *person_id) {
    if (!b || !name) return -1;
    char clean[VP_NAME_MAX];
    trim_name(name, clean);
    if (person_id && strlen(person_id) >= VP_PERSON_MAX) return -1;
    if (person_id) {
        for (const unsigned char *q = (const unsigned char *)person_id; *q; q++)
            if (*q < 0x20 || *q == 0x7f || *q == '"' || *q == '\\') return -1;
    }
    int found = 0;
    for (int i = 0; i < b->n; i++) {
        if (strcmp(b->e[i].name, clean) != 0) continue;
        snprintf(b->e[i].person, sizeof b->e[i].person, "%s",
                 person_id ? person_id : "");
        found = 1;
    }
    return found ? 0 : -1;
}

const char *voice_book_owner(const VoiceBook *b) {
    return book_owner_name(b);
}

int voice_book_set_role(VoiceBook *b, const char *name, const char *role,
                        char *err, size_t cap) {
    if (!b || !name || !role_valid(role)) {
        if (err) snprintf(err, cap,
                          "voice profile: role must be owner, member or guest");
        return -1;
    }
    char clean[VP_NAME_MAX];
    trim_name(name, clean);
    if (!book_has_person(b, clean)) {
        if (err) snprintf(err, cap, "voice profile: unknown person \"%s\"", clean);
        return -1;
    }
    for (int i = 0; i < b->n; i++) {
        if (!strcmp(b->e[i].name, clean))
            snprintf(b->e[i].role, sizeof b->e[i].role, "%s", role);
        else if (!strcmp(role, "owner") && !strcmp(b->e[i].role, "owner"))
            snprintf(b->e[i].role, sizeof b->e[i].role, "%s", "member");
    }
    return 0;
}

int voice_book_transfer_owner(VoiceBook *b, const char *from, const char *to,
                              char *err, size_t cap) {
    if (!b || !from || !to) {
        if (err) snprintf(err, cap, "voice profile: missing owner transfer names");
        return -1;
    }
    const char *owner = book_owner_name(b);
    if (!owner) {
        if (err) snprintf(err, cap, "voice profile: no owner enrolled");
        return -1;
    }
    if (strcmp(owner, from) != 0) {
        if (err) snprintf(err, cap,
                          "voice profile: only the current owner \"%s\" can "
                          "transfer ownership", owner);
        return -1;
    }
    char clean_to[VP_NAME_MAX];
    trim_name(to, clean_to);
    if (!book_has_person(b, clean_to)) {
        if (err) snprintf(err, cap, "voice profile: unknown person \"%s\"",
                          clean_to);
        return -1;
    }
    if (!strcmp(owner, clean_to)) return 0;
    return voice_book_set_role(b, clean_to, "owner", err, cap);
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

int voice_book_identify_ex(const VoiceBook *b, const float *vec, int dim,
                           float threshold, float margin, float *score_out) {
    if (score_out) *score_out = -2.0f;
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
    if (score_out) *score_out = best_s;
    if (best < 0 || best_s < threshold) return -1;
    if (nu > 1 && best_s - second_s < margin) return -1;
    return best;
}

int voice_book_identify(const VoiceBook *b, const float *vec, int dim,
                        float threshold, float margin) {
    return voice_book_identify_ex(b, vec, dim, threshold, margin, NULL);
}

int voice_book_adapt(VoiceBook *b, const char *name, const float *vec, int dim,
                     float alpha) {
    if (!b || !name || !vec || dim <= 0 || dim > VP_MAX_DIM) return -1;
    if (!(alpha > 0.0f)) return -1;
    if (alpha > 1.0f) alpha = 1.0f;
    double ss = 0.0;
    for (int d = 0; d < dim; d++) {
        if (!isfinite(vec[d])) return -1;
        ss += (double)vec[d] * vec[d];
    }
    if (ss <= 1e-24) return -1;
    char clean[VP_NAME_MAX];
    trim_name(name, clean);
    int target = -1;
    for (int i = 0; i < b->n; i++) {
        if (!strcmp(b->e[i].name, clean) && b->e[i].dim == dim) {
            target = i;
            break;
        }
    }
    if (target < 0) return -1;
    VpEntry *e = &b->e[target];
    float *blend = malloc((size_t)dim * sizeof *blend);
    if (!blend) return -1;
    double inv = 1.0 / sqrt(ss);
    double bs = 0.0;
    for (int d = 0; d < dim; d++) {
        double x = (1.0 - alpha) * e->vec[d] + alpha * vec[d] * inv;
        blend[d] = (float)x;
        bs += x * x;
    }
    if (bs <= 1e-24) { free(blend); return -1; }
    double binv = 1.0 / sqrt(bs);
    for (int d = 0; d < dim; d++) blend[d] = (float)(blend[d] * binv);
    memcpy(e->vec, blend, (size_t)dim * sizeof *blend);
    free(blend);
    return 0;
}

// ---- recent embedding buffer, dialog enrollment, adaptive updates -------

static KlMutex *g_vp_recent_mu, *g_vp_book_mu;
static int g_vp_mu_once;
static void vp_mu_init(void) {
    g_vp_recent_mu = kl_mutex_new();
    g_vp_book_mu = kl_mutex_new();
}
static KlMutex *vp_recent_mu(void) {
    kl_once(&g_vp_mu_once, vp_mu_init);
    return g_vp_recent_mu;
}
static KlMutex *vp_book_mu(void) {
    kl_once(&g_vp_mu_once, vp_mu_init);
    return g_vp_book_mu;
}

// Whole-file advisory lock shared by enrollment, owner transfer, adaptive
// updates and CLI saves, so two processes (e.g. the chat adaptive worker and
// `kepler voice enroll`) never overwrite each other's book.
static void *vp_take_file_lock(char *err, size_t cap) {
    const char *path = voice_profile_path();
    char dir[1024];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = 0;
        if (dir[0]) kl_mkdir_p(dir);
    }
    char *lp = kl_asprintf("%s.lock", path);
    if (!lp) {
        if (err && cap) snprintf(err, cap, "voice profiles: out of memory");
        return NULL;
    }
    char lerr[256] = {0};
    void *lk = kl_file_lock(lp, 1, 0, lerr, sizeof lerr);
    free(lp);
    if (!lk && err && cap)
        snprintf(err, cap, "voice profile: cannot lock book: %s",
                 lerr[0] ? lerr : "lock failed");
    return lk;
}
static int book_save_unlocked(const VoiceBook *b, char *err, size_t cap);

typedef struct {
    float *vec;
    int dim;
} VpRecent;

static VpRecent g_vp_recent[VP_RECENT_MAX];
static int g_vp_recent_n, g_vp_recent_next;

void voice_profile_reset_recent(void) {
    KlMutex *mu = vp_recent_mu();
    if (!mu) return;
    kl_mutex_lock(mu);
    for (int i = 0; i < VP_RECENT_MAX; i++) {
        free(g_vp_recent[i].vec);
        memset(&g_vp_recent[i], 0, sizeof g_vp_recent[i]);
    }
    g_vp_recent_n = g_vp_recent_next = 0;
    kl_mutex_unlock(mu);
}

void voice_profile_note_embedding(const float *vec, int dim) {
    if (!vec || dim <= 0 || dim > VP_MAX_DIM) return;
    double ss = 0.0;
    for (int i = 0; i < dim; i++) {
        if (!isfinite(vec[i])) return;
        ss += (double)vec[i] * vec[i];
    }
    if (ss <= 1e-24) return;
    float *copy = malloc((size_t)dim * sizeof *copy);
    if (!copy) return;
    double inv = 1.0 / sqrt(ss);
    for (int i = 0; i < dim; i++) copy[i] = (float)(vec[i] * inv);
    KlMutex *mu = vp_recent_mu();
    if (!mu || !vp_book_mu()) { free(copy); return; }
    kl_mutex_lock(mu);
    int slot = g_vp_recent_next;
    free(g_vp_recent[slot].vec);
    g_vp_recent[slot].vec = copy;
    g_vp_recent[slot].dim = dim;
    g_vp_recent_next = (slot + 1) % VP_RECENT_MAX;
    if (g_vp_recent_n < VP_RECENT_MAX) g_vp_recent_n++;
    kl_mutex_unlock(mu);
}

int voice_profile_enroll_recent(const char *name, const char *role,
                                char *role_out, size_t role_cap,
                                char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (role_out && role_cap) role_out[0] = 0;
    if (!name || !voice_profile_valid_name(name)) {
        if (err) snprintf(err, cap,
                          "voice profile: name must be 1..60 printable chars without : \" \\ [ ]");
        return -1;
    }
    char requested[VP_ROLE_MAX] = {0};
    if (role_norm(role, requested) != 0) {
        if (err) snprintf(err, cap,
                          "voice profile: role must be owner, member or guest");
        return -1;
    }
    KlMutex *mu = vp_recent_mu();
    if (!mu) {
        if (err) snprintf(err, cap, "voice profile: out of memory");
        return -1;
    }
    kl_mutex_lock(mu);
    float *cluster = NULL;
    int dim = 0, used = 0;
    if (g_vp_recent_n > 0) {
        int newest = (g_vp_recent_next + VP_RECENT_MAX - 1) % VP_RECENT_MAX;
        const VpRecent *anchor = &g_vp_recent[newest];
        if (anchor->vec && anchor->dim > 0) {
            dim = anchor->dim;
            double *acc = calloc((size_t)dim, sizeof *acc);
            if (acc) {
                for (int k = 0; k < g_vp_recent_n; k++) {
                    int idx = (newest + VP_RECENT_MAX - k) % VP_RECENT_MAX;
                    const VpRecent *r = &g_vp_recent[idx];
                    if (!r->vec || r->dim != dim) continue;
                    float sim = speaker_cosine(anchor->vec, r->vec, dim);
                    if (k > 0 && sim < 0.6f) continue;
                    for (int d = 0; d < dim; d++) acc[d] += r->vec[d];
                    used++;
                }
                if (used > 0) {
                    double ss = 0.0;
                    for (int d = 0; d < dim; d++) ss += acc[d] * acc[d];
                    if (ss > 1e-24) {
                        cluster = malloc((size_t)dim * sizeof *cluster);
                        if (cluster) {
                            double inv = 1.0 / sqrt(ss);
                            for (int d = 0; d < dim; d++)
                                cluster[d] = (float)(acc[d] * inv);
                        }
                    }
                }
                free(acc);
            }
        }
    }
    kl_mutex_unlock(mu);
    if (!cluster) {
        if (err) snprintf(err, cap,
                          "voice profile: no recent voice sample to enroll "
                          "(speak first in voice mode)");
        return -1;
    }
    KlMutex *bmu = vp_book_mu();
    if (!bmu) { free(cluster); if (err) snprintf(err, cap, "voice profile: out of memory"); return -1; }
    kl_mutex_lock(bmu);
    void *flk = vp_take_file_lock(err, cap);
    if (!flk) { kl_mutex_unlock(bmu); free(cluster); return -1; }
    VoiceBook *b = voice_book_load(err, cap);
    if (!b) { kl_file_unlock(flk); kl_mutex_unlock(bmu); free(cluster); return -1; }
    int rc = voice_book_add_role(b, name, requested[0] ? requested : NULL,
                                 cluster, dim, err, cap);
    if (rc == 0) rc = book_save_unlocked(b, err, cap);
    if (rc == 0) {
        const char *eff = voice_book_role(b, name);
        if (eff && role_out && role_cap)
            snprintf(role_out, role_cap, "%s", eff);
    }
    voice_book_free(b);
    kl_file_unlock(flk);
    kl_mutex_unlock(bmu);
    free(cluster);
    if (rc == 0) voice_profile_reset_recent();
    return rc;
}

typedef struct {
    char name[VP_NAME_MAX];
    float *vec;
    int dim;
    float alpha;
} VpAdaptJob;

static void *vp_adapt_thread(void *arg) {
    VpAdaptJob *job = arg;
    if (!job) return NULL;
    KlMutex *bmu = vp_book_mu();
    if (bmu) {
        kl_mutex_lock(bmu);
        char err[128] = {0};
        void *flk = vp_take_file_lock(err, sizeof err);
        VoiceBook *b = flk ? voice_book_load(err, sizeof err) : NULL;
        if (b) {
            if (voice_book_adapt(b, job->name, job->vec, job->dim,
                                 job->alpha) == 0)
                (void)book_save_unlocked(b, err, sizeof err);
            voice_book_free(b);
        }
        if (flk) kl_file_unlock(flk);
        kl_mutex_unlock(bmu);
    }
    free(job->vec);
    free(job);
    return NULL;
}

void voice_profile_adapt_async(const char *name, const float *vec, int dim,
                               float alpha) {
    if (!name || !*name || !vec || dim <= 0 || dim > VP_MAX_DIM) return;
    VpAdaptJob *job = calloc(1, sizeof *job);
    if (!job) return;
    snprintf(job->name, sizeof job->name, "%s", name);
    job->vec = malloc((size_t)dim * sizeof *job->vec);
    if (!job->vec) { free(job); return; }
    memcpy(job->vec, vec, (size_t)dim * sizeof *job->vec);
    job->dim = dim;
    job->alpha = alpha;
    KlThread *th = kl_thread_start((KlThreadFn)vp_adapt_thread, job, NULL, 0);
    if (th) {
        kl_thread_detach(th);
        return;
    }
    vp_adapt_thread(job);
}

int voice_profile_owner_name(char *out, size_t cap) {
    if (out && cap) out[0] = 0;
    char err[128] = {0};
    KlMutex *bmu = vp_book_mu();
    if (!bmu) return 0;
    kl_mutex_lock(bmu);
    VoiceBook *b = voice_book_load(err, sizeof err);
    int ok = 0;
    if (b) {
        const char *owner = voice_book_owner(b);
        if (owner && *owner) {
            if (out && cap) snprintf(out, cap, "%s", owner);
            ok = 1;
        }
        voice_book_free(b);
    }
    kl_mutex_unlock(bmu);
    return ok;
}

int voice_profile_is_guest_name(const char *name) {
    if (!name || strncmp(name, "guest-", 6) != 0) return 0;
    const char *p = name + 6;
    if (!*p) return 0;
    for (; *p; p++)
        if (*p < '0' || *p > '9') return 0;
    return 1;
}

int voice_profile_auto_guest(const float *vec, int dim,
                             char *name_out, size_t name_cap,
                             char *role_out, size_t role_cap,
                             char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (name_out && name_cap) name_out[0] = 0;
    if (role_out && role_cap) role_out[0] = 0;
    if (!vec || dim <= 0 || dim > VP_MAX_DIM) {
        if (err) snprintf(err, cap, "voice profile: bad embedding");
        return -1;
    }
    KlMutex *bmu = vp_book_mu();
    if (!bmu) {
        if (err) snprintf(err, cap, "voice profile: out of memory");
        return -1;
    }
    kl_mutex_lock(bmu);
    void *flk = vp_take_file_lock(err, cap);
    if (!flk) { kl_mutex_unlock(bmu); return -1; }
    VoiceBook *b = voice_book_load(err, cap);
    if (!b) { kl_file_unlock(flk); kl_mutex_unlock(bmu); return -1; }
    float score = -2.0f;
    int who = voice_book_identify_ex(b, vec, dim, 0.6f, 0.05f, &score);
    if (who >= 0) {
        const char *nm = voice_book_unique_name(b, who);
        const char *rl = nm ? voice_book_role(b, nm) : NULL;
        if (nm && *nm) {
            if (name_out && name_cap) snprintf(name_out, name_cap, "%s", nm);
            if (role_out && role_cap)
                snprintf(role_out, role_cap, "%s",
                         rl && *rl ? rl : "guest");
            voice_book_free(b);
            kl_file_unlock(flk);
            kl_mutex_unlock(bmu);
            return 0;
        }
    }
    if (score >= 0.6f) {
        if (err) snprintf(err, cap,
                          "voice profile: voice is ambiguous between profiles");
        voice_book_free(b);
        kl_file_unlock(flk);
        kl_mutex_unlock(bmu);
        return 1;
    }
    char guest[VP_NAME_MAX] = "";
    for (int n = 1; n < 100000; n++) {
        char cand[VP_NAME_MAX];
        snprintf(cand, sizeof cand, "guest-%d", n);
        if (!book_has_person(b, cand)) {
            snprintf(guest, sizeof guest, "%s", cand);
            break;
        }
    }
    if (!guest[0]) {
        if (err) snprintf(err, cap, "voice profile: too many guest profiles");
        voice_book_free(b);
        kl_file_unlock(flk);
        kl_mutex_unlock(bmu);
        return -1;
    }
    int rc = voice_book_add_role(b, guest, "guest", vec, dim, err, cap);
    if (rc == 0) rc = book_save_unlocked(b, err, cap);
    if (rc == 0) {
        if (name_out && name_cap) snprintf(name_out, name_cap, "%s", guest);
        if (role_out && role_cap) snprintf(role_out, role_cap, "guest");
    }
    voice_book_free(b);
    kl_file_unlock(flk);
    kl_mutex_unlock(bmu);
    return rc;
}

int voice_profile_promote_guest(const char *guest_name, const char *new_name,
                                const char *role,
                                char *role_out, size_t role_cap,
                                char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (role_out && role_cap) role_out[0] = 0;
    char from[VP_NAME_MAX], to[VP_NAME_MAX];
    if (!guest_name || !*guest_name || !new_name || !*new_name) {
        if (err) snprintf(err, cap, "voice profile: promote needs guest and name");
        return -1;
    }
    trim_name(guest_name, from);
    trim_name(new_name, to);
    if (!voice_profile_valid_name(to)) {
        if (err) snprintf(err, cap,
                          "voice profile: name must be 1..60 printable chars without : \" \\ [ ]");
        return -1;
    }
    if (!voice_profile_is_guest_name(from)) {
        if (err) snprintf(err, cap,
                          "voice profile: \"%s\" is not a provisional guest", from);
        return -1;
    }
    if (!strcmp(from, to)) {
        if (err) snprintf(err, cap,
                          "voice profile: choose a real name different from \"%s\"", from);
        return -1;
    }
    char requested[VP_ROLE_MAX] = {0};
    if (role_norm(role, requested) != 0) {
        if (err) snprintf(err, cap,
                          "voice profile: role must be owner, member or guest");
        return -1;
    }
    KlMutex *bmu = vp_book_mu();
    if (!bmu) {
        if (err) snprintf(err, cap, "voice profile: out of memory");
        return -1;
    }
    kl_mutex_lock(bmu);
    void *flk = vp_take_file_lock(err, cap);
    if (!flk) { kl_mutex_unlock(bmu); return -1; }
    VoiceBook *b = voice_book_load(err, cap);
    if (!b) { kl_file_unlock(flk); kl_mutex_unlock(bmu); return -1; }
    const char *old_role = voice_book_role(b, from);
    if (!old_role) {
        if (err) snprintf(err, cap, "voice profile: unknown guest \"%s\"", from);
        voice_book_free(b);
        kl_file_unlock(flk);
        kl_mutex_unlock(bmu);
        return -1;
    }
    if (strcmp(old_role, "guest") != 0) {
        if (err) snprintf(err, cap,
                          "voice profile: \"%s\" is already %s", from, old_role);
        voice_book_free(b);
        kl_file_unlock(flk);
        kl_mutex_unlock(bmu);
        return -1;
    }
    const char *owner = book_owner_name(b);
    if (requested[0] && !strcmp(requested, "owner") &&
        owner && strcmp(owner, to) != 0) {
        if (err) snprintf(err, cap,
                          "voice profile: owner \"%s\" already exists; "
                          "transfer ownership explicitly first", owner);
        voice_book_free(b);
        kl_file_unlock(flk);
        kl_mutex_unlock(bmu);
        return -1;
    }
    char eff[VP_ROLE_MAX] = {0};
    int rc = 0;
    const char *existing_role = voice_book_role(b, to);
    if (existing_role) {
        snprintf(eff, sizeof eff, "%s", existing_role);
        if (requested[0] && strcmp(requested, existing_role) != 0) {
            if (!strcmp(requested, "owner") ||
                !strcmp(existing_role, "owner")) {
                if (err) snprintf(err, cap,
                                  "voice profile: \"%s\" is already %s; use "
                                  "explicit role transfer", to, existing_role);
                rc = -1;
            } else {
                rc = voice_book_set_role(b, to, requested, err, cap);
                if (rc == 0) snprintf(eff, sizeof eff, "%s", requested);
            }
        }
        if (rc == 0) {
            int old_n = b->n;
            char old_person[VP_PERSON_MAX] = "";
            for (int i = 0; i < old_n && rc == 0; i++) {
                if (strcmp(b->e[i].name, from) != 0) continue;
                snprintf(old_person, sizeof old_person, "%s", b->e[i].person);
                rc = voice_book_add_role(b, to, eff, b->e[i].vec, b->e[i].dim,
                                         err, cap);
            }
            if (rc == 0) (void)voice_book_forget(b, from);
            if (rc == 0 && old_person[0] && b->n > 0) {
                const char *cur = voice_book_person(b, to);
                if (!cur || !*cur) (void)voice_book_set_person(b, to, old_person);
            }
        }
    } else {
        if (requested[0])
            snprintf(eff, sizeof eff, "%s", requested);
        else
            snprintf(eff, sizeof eff, "%s", owner ? "member" : "owner");
        // Rename the guest's prints in place, then apply the role so the
        // owner/member/guest rules stay in one place.
        for (int i = 0; i < b->n; i++) {
            if (strcmp(b->e[i].name, from) != 0) continue;
            snprintf(b->e[i].name, sizeof b->e[i].name, "%s", to);
        }
        rc = voice_book_set_role(b, to, eff, err, cap);
    }
    if (rc == 0) rc = book_save_unlocked(b, err, cap);
    if (rc == 0 && role_out && role_cap) snprintf(role_out, role_cap, "%s", eff);
    voice_book_free(b);
    kl_file_unlock(flk);
    kl_mutex_unlock(bmu);
    return rc;
}

int voice_profile_transfer_owner(const char *from, const char *to,
                                 char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!from || !*from || !to || !*to) {
        if (err) snprintf(err, cap, "voice profile: transfer needs from and to");
        return -1;
    }
    KlMutex *bmu = vp_book_mu();
    if (!bmu) {
        if (err) snprintf(err, cap, "voice profile: out of memory");
        return -1;
    }
    kl_mutex_lock(bmu);
    void *flk = vp_take_file_lock(err, cap);
    if (!flk) { kl_mutex_unlock(bmu); return -1; }
    VoiceBook *b = voice_book_load(err, cap);
    if (!b) { kl_file_unlock(flk); kl_mutex_unlock(bmu); return -1; }
    int rc = voice_book_transfer_owner(b, from, to, err, cap);
    if (rc == 0) rc = book_save_unlocked(b, err, cap);
    voice_book_free(b);
    kl_file_unlock(flk);
    kl_mutex_unlock(bmu);
    return rc;
}

typedef struct {
    const VoiceBook *b;
} SaveCtx;

static int write_book_json(FILE *f, void *ctx) {
    const VoiceBook *b = ctx;
    if (fputs("{\n  \"version\": 1,\n  \"voices\": [\n", f) == EOF) return -1;
    for (int i = 0; i < b->n; i++) {
        const VpEntry *e = &b->e[i];
        if (fprintf(f, "    {\"name\": \"%s\", \"role\": \"%s\", ",
                    e->name, e->role[0] ? e->role : "member") < 0)
            return -1;
        if (e->person[0] && fprintf(f, "\"person\": \"%s\", ", e->person) < 0)
            return -1;
        if (fputs("\"embedding\": [", f) == EOF) return -1;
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
    char lerr[256] = {0};
    void *flk = vp_take_file_lock(lerr, sizeof lerr);
    if (!flk) {
        if (err) snprintf(err, cap, "%s", lerr);
        return -1;
    }
    int rc = book_save_unlocked(b, err, cap);
    kl_file_unlock(flk);
    return rc;
}

static int book_save_unlocked(const VoiceBook *b, char *err, size_t cap) {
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
