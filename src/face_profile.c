// face_profile.c — see include/face_profile.h.
#include "face_profile.h"

#include "kl_compat.h"
#include "kl_crypto.h"
#include "kl_json.h"
#include "kl_platform.h"
#include "kl_util.h"
#include "speaker.h"
#include "voice_profile.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FP_MAX_PRINTS 256
#define FP_MAX_DIM 4096
#define FP_MAX_FILE (16u << 20)

typedef struct {
    char name[FACE_NAME_MAX];
    char role[FACE_ROLE_MAX];
    char person[FACE_PERSON_MAX];
    float *vec;
    int dim;
} FpEntry;

struct FaceBook {
    FpEntry *e;
    int n, cap;
};

const char *face_profile_path(void) {
    static char path[1024];
    const char *env = getenv("KEPLER_FACE_PROFILE");
    if (env && *env) return env;
    char dir[768];
    if (kl_platform_app_dir(KLLM_APPDIR_DATA, "kepler", dir, sizeof dir) != 0)
        snprintf(dir, sizeof dir, ".");
    snprintf(path, sizeof path, "%s/faces/reference.json", dir);
    return path;
}

static void trim_name(const char *in, char out[FACE_NAME_MAX]) {
    const char *s = in;
    while (isspace((unsigned char)*s)) s++;
    const char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) e--;
    size_t n = (size_t)(e - s);
    if (n >= FACE_NAME_MAX) n = FACE_NAME_MAX - 1;
    memcpy(out, s, n);
    out[n] = 0;
}

static int role_valid(const char *role) {
    return role && (!strcmp(role, "owner") || !strcmp(role, "member") ||
                    !strcmp(role, "guest"));
}

static int role_norm(const char *in, char out[FACE_ROLE_MAX]) {
    out[0] = 0;
    if (!in || !*in) return 0;
    if (!role_valid(in)) return -1;
    snprintf(out, FACE_ROLE_MAX, "%s", in);
    return 0;
}

static const char *book_owner_name(const FaceBook *b) {
    if (!b) return NULL;
    for (int i = 0; i < b->n; i++)
        if (b->e[i].role[0] && !strcmp(b->e[i].role, "owner"))
            return b->e[i].name;
    return NULL;
}

static int book_has_person(const FaceBook *b, const char *clean) {
    if (!b) return 0;
    for (int i = 0; i < b->n; i++)
        if (!strcmp(b->e[i].name, clean)) return 1;
    return 0;
}

static int parse_embedding(KlJsonCur arr, float **out, int *dim_out) {
    *out = NULL;
    *dim_out = 0;
    if (arr.p >= arr.e || *arr.p != '[') return -1;
    float *vec = NULL;
    int dim = 0, cap = 0;
    KlJsonCur elem;
    int got;
    while ((got = kl_json_arr_next(&arr, &elem)) == 1) {
        KlJsonCur vv = elem;
        kl_json_ws(&vv);
        if (vv.p >= vv.e || !(*vv.p == '-' || (*vv.p >= '0' && *vv.p <= '9'))) {
            free(vec);
            return -1;
        }
        double v = kl_json_double(elem);
        if (!isfinite(v)) { free(vec); return -1; }
        if (dim == cap) {
            int nc = cap ? cap * 2 : 128;
            if (nc > FP_MAX_DIM) nc = FP_MAX_DIM;
            if (nc <= dim) { free(vec); return -1; }
            float *nv = realloc(vec, (size_t)nc * sizeof *nv);
            if (!nv) { free(vec); return -1; }
            vec = nv;
            cap = nc;
        }
        vec[dim++] = (float)v;
    }
    if (got != 0 || dim == 0) { free(vec); return -1; }
    *out = vec;
    *dim_out = dim;
    return 0;
}

FaceBook *face_book_load(char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    FaceBook *b = calloc(1, sizeof *b);
    if (!b) {
        if (err) snprintf(err, cap, "face profiles: out of memory");
        return NULL;
    }
    const char *path = face_profile_path();
    if (!kl_file_exists(path)) return b;
    char *text = NULL;
    size_t len = 0;
    char rerr[256] = "";
    if (kl_atrest_read_file(path, FP_MAX_FILE, 0, &text, &len, rerr,
                            sizeof rerr) != 0) {
        if (err) snprintf(err, cap, "cannot read %s: %s", path,
                          rerr[0] ? rerr : "read failed");
        face_book_free(b);
        return NULL;
    }
    const char *doc_end = NULL;
    if (kl_json_skip(text, text + len, &doc_end, 0) != 0) {
        if (err) snprintf(err, cap, "face profiles: malformed JSON in %s",
                          path);
        free(text);
        face_book_free(b);
        return NULL;
    }
    while (doc_end < text + len &&
           (*doc_end == ' ' || *doc_end == '\t' || *doc_end == '\n' ||
            *doc_end == '\r'))
        doc_end++;
    if (doc_end != text + len) {
        if (err) snprintf(err, cap,
                          "face profiles: malformed JSON (trailing data) in %s",
                          path);
        free(text);
        face_book_free(b);
        return NULL;
    }
    KlJsonCur root = { text, text + len };
    KlJsonCur faces;
    if (!kl_json_member(root, "faces", &faces) ||
        faces.p >= faces.e || *faces.p != '[') {
        if (err) snprintf(err, cap, "face profiles: missing faces array in %s",
                          path);
        free(text);
        face_book_free(b);
        return NULL;
    }
    KlJsonCur entry;
    int got;
    while ((got = kl_json_arr_next(&faces, &entry)) == 1) {
        KlJsonCur v;
        char *name = NULL;
        if (kl_json_member(entry, "name", &v)) name = kl_json_str(&v);
        if (!name || !voice_profile_valid_name(name)) {
            if (err) snprintf(err, cap, "face profiles: invalid entry name");
            free(name);
            free(text);
            face_book_free(b);
            return NULL;
        }
        char role[FACE_ROLE_MAX] = "";
        if (kl_json_member(entry, "role", &v)) {
            char *rs = kl_json_str(&v);
            if (rs && role_valid(rs)) snprintf(role, sizeof role, "%s", rs);
            free(rs);
        }
        char person[FACE_PERSON_MAX] = "";
        if (kl_json_member(entry, "person", &v)) {
            char *ps = kl_json_str(&v);
            if (ps && strlen(ps) < sizeof person) {
                int ok = 1;
                for (const unsigned char *q = (const unsigned char *)ps; *q; q++)
                    if (*q < 0x20 || *q == 0x7f || *q == '"' || *q == '\\') ok = 0;
                if (ok) snprintf(person, sizeof person, "%s", ps);
            }
            free(ps);
        }
        float *vec = NULL;
        int dim = 0;
        if (!kl_json_member(entry, "embedding", &v) ||
            parse_embedding(v, &vec, &dim) != 0) {
            if (err) snprintf(err, cap,
                              "face profiles: invalid embedding for '%s'",
                              name);
            free(name);
            free(text);
            face_book_free(b);
            return NULL;
        }
        char e2[256] = "";
        int rc = face_book_add_role(b, name, role[0] ? role : NULL, vec, dim,
                                    e2, sizeof e2);
        if (rc == 0 && person[0]) (void)face_book_set_person(b, name, person);
        free(vec);
        free(name);
        if (rc != 0) {
            if (err) snprintf(err, cap, "face profiles: invalid entry: %s",
                              e2[0] ? e2 : "cannot add entry");
            free(text);
            face_book_free(b);
            return NULL;
        }
    }
    free(text);
    if (got != 0) {
        if (err) snprintf(err, cap, "face profiles: malformed faces array");
        face_book_free(b);
        return NULL;
    }
    return b;
}

void face_book_free(FaceBook *b) {
    if (!b) return;
    for (int i = 0; i < b->n; i++) free(b->e[i].vec);
    free(b->e);
    free(b);
}

int face_book_add(FaceBook *b, const char *name, const float *vec, int dim,
                  char *err, size_t cap) {
    return face_book_add_role(b, name, NULL, vec, dim, err, cap);
}

int face_book_add_role(FaceBook *b, const char *name, const char *role,
                       const float *vec, int dim, char *err, size_t cap) {
    if (!b || !name || !vec) {
        if (err) snprintf(err, cap, "face profile: missing input");
        return -1;
    }
    if (!voice_profile_valid_name(name)) {
        if (err) snprintf(err, cap,
                          "face profile: name must be 1..60 printable chars "
                          "without : \" \\ [ ]");
        return -1;
    }
    if (dim <= 0 || dim > FP_MAX_DIM) {
        if (err) snprintf(err, cap, "face profile: bad embedding size %d",
                          dim);
        return -1;
    }
    if (b->n >= FP_MAX_PRINTS) {
        if (err) snprintf(err, cap, "face profile: too many prints (max %d)",
                          FP_MAX_PRINTS);
        return -1;
    }
    if (b->n > 0 && b->e[0].dim != dim) {
        if (err) snprintf(err, cap,
                          "face profile: embedding size %d does not match "
                          "the book's %d-d model",
                          dim, b->e[0].dim);
        return -1;
    }
    double ss = 0.0;
    for (int i = 0; i < dim; i++) {
        if (!isfinite(vec[i])) {
            if (err) snprintf(err, cap,
                              "face profile: embedding has a non-finite value");
            return -1;
        }
        ss += (double)vec[i] * vec[i];
    }
    if (ss <= 1e-24) {
        if (err) snprintf(err, cap, "face profile: embedding is all zeros");
        return -1;
    }
    char clean[FACE_NAME_MAX];
    trim_name(name, clean);
    if (!voice_profile_valid_name(clean)) {
        if (err) snprintf(err, cap, "face profile: invalid name");
        return -1;
    }
    char want_role[FACE_ROLE_MAX] = {0};
    if (role_norm(role, want_role) != 0) {
        if (err) snprintf(err, cap,
                          "face profile: role must be owner, member or guest");
        return -1;
    }
    const char *existing_role = face_book_role(b, clean);
    if (existing_role) {
        if (want_role[0] && strcmp(want_role, existing_role) != 0) {
            if (err) snprintf(err, cap,
                              "face profile: \"%s\" is already %s; use "
                              "explicit role transfer", clean, existing_role);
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
                              "face profile: owner \"%s\" already exists; "
                              "transfer ownership explicitly first", owner);
            return -1;
        }
    }
    if (b->n == b->cap) {
        int nc = b->cap ? b->cap * 2 : 8;
        FpEntry *ne = realloc(b->e, (size_t)nc * sizeof *ne);
        if (!ne) {
            if (err) snprintf(err, cap, "face profile: out of memory");
            return -1;
        }
        b->e = ne;
        b->cap = nc;
    }
    FpEntry *e = &b->e[b->n];
    memset(e, 0, sizeof *e);
    snprintf(e->name, sizeof e->name, "%s", clean);
    snprintf(e->role, sizeof e->role, "%s", want_role);
    e->vec = malloc((size_t)dim * sizeof *e->vec);
    if (!e->vec) {
        if (err) snprintf(err, cap, "face profile: out of memory");
        return -1;
    }
    double inv = 1.0 / sqrt(ss);
    for (int i = 0; i < dim; i++) e->vec[i] = (float)(vec[i] * inv);
    e->dim = dim;
    b->n++;
    return 0;
}

const char *face_book_role(const FaceBook *b, const char *name) {
    if (!b || !name) return NULL;
    char clean[FACE_NAME_MAX];
    trim_name(name, clean);
    for (int i = 0; i < b->n; i++)
        if (!strcmp(b->e[i].name, clean))
            return b->e[i].role[0] ? b->e[i].role : "member";
    return NULL;
}

const char *face_book_person(const FaceBook *b, const char *name) {
    if (!b || !name) return NULL;
    char clean[FACE_NAME_MAX];
    trim_name(name, clean);
    for (int i = 0; i < b->n; i++)
        if (!strcmp(b->e[i].name, clean)) return b->e[i].person;
    return NULL;
}

int face_book_set_person(FaceBook *b, const char *name, const char *person_id) {
    if (!b || !name) return -1;
    char clean[FACE_NAME_MAX];
    trim_name(name, clean);
    if (person_id && strlen(person_id) >= FACE_PERSON_MAX) return -1;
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

const char *face_book_owner(const FaceBook *b) {
    return book_owner_name(b);
}

int face_book_set_role(FaceBook *b, const char *name, const char *role,
                       char *err, size_t cap) {
    if (!b || !name || !role_valid(role)) {
        if (err) snprintf(err, cap,
                          "face profile: role must be owner, member or guest");
        return -1;
    }
    char clean[FACE_NAME_MAX];
    trim_name(name, clean);
    if (!book_has_person(b, clean)) {
        if (err) snprintf(err, cap, "face profile: unknown person \"%s\"",
                          clean);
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

int face_book_transfer_owner(FaceBook *b, const char *from, const char *to,
                             char *err, size_t cap) {
    if (!b || !from || !to) {
        if (err) snprintf(err, cap, "face profile: missing owner transfer names");
        return -1;
    }
    const char *owner = book_owner_name(b);
    if (!owner) {
        if (err) snprintf(err, cap, "face profile: no owner enrolled");
        return -1;
    }
    if (strcmp(owner, from) != 0) {
        if (err) snprintf(err, cap,
                          "face profile: only the current owner \"%s\" can "
                          "transfer ownership", owner);
        return -1;
    }
    char clean_to[FACE_NAME_MAX];
    trim_name(to, clean_to);
    if (!book_has_person(b, clean_to)) {
        if (err) snprintf(err, cap, "face profile: unknown person \"%s\"",
                          clean_to);
        return -1;
    }
    if (!strcmp(owner, clean_to)) return 0;
    return face_book_set_role(b, clean_to, "owner", err, cap);
}

int face_book_forget(FaceBook *b, const char *name) {
    if (!b || !name) return 0;
    char clean[FACE_NAME_MAX];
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

int face_book_count(const FaceBook *b) { return b ? b->n : 0; }

const char *face_book_name(const FaceBook *b, int i) {
    return b && i >= 0 && i < b->n ? b->e[i].name : NULL;
}

const float *face_book_vec(const FaceBook *b, int i, int *dim) {
    if (!b || i < 0 || i >= b->n) {
        if (dim) *dim = 0;
        return NULL;
    }
    if (dim) *dim = b->e[i].dim;
    return b->e[i].vec;
}

int face_book_unique_count(const FaceBook *b) {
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

static int unique_first(const FaceBook *b, int u) {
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

const char *face_book_unique_name(const FaceBook *b, int u) {
    int i = unique_first(b, u);
    return i < 0 ? NULL : b->e[i].name;
}

int face_book_unique_prints(const FaceBook *b, int u) {
    int i = unique_first(b, u);
    if (i < 0) return 0;
    int c = 0;
    for (int j = 0; j < b->n; j++)
        if (!strcmp(b->e[j].name, b->e[i].name)) c++;
    return c;
}

// Average normalised prints of unique person `u` and normalise the result.
static int person_mean(const FaceBook *b, int u, float *out, int *dim_out) {
    const char *name = face_book_unique_name(b, u);
    if (!name) return -1;
    int dim = b->e[0].dim;
    double *acc = calloc((size_t)dim, sizeof *acc);
    if (!acc) return -1;
    int used = 0;
    for (int i = 0; i < b->n; i++) {
        if (strcmp(b->e[i].name, name) || b->e[i].dim != dim) continue;
        for (int d = 0; d < dim; d++) acc[d] += b->e[i].vec[d];
        used++;
    }
    if (!used) { free(acc); return -1; }
    double ss = 0.0;
    for (int d = 0; d < dim; d++) ss += acc[d] * acc[d];
    if (ss <= 1e-24) { free(acc); return -1; }
    double inv = 1.0 / sqrt(ss);
    for (int d = 0; d < dim; d++) out[d] = (float)(acc[d] * inv);
    *dim_out = dim;
    free(acc);
    return 0;
}

int face_book_identify_ex(const FaceBook *b, const float *vec, int dim,
                          float threshold, float margin, float *score_out) {
    if (score_out) *score_out = -2.0f;
    if (!b || !vec || dim <= 0 || b->n == 0) return -1;
    if (b->e[0].dim != dim) return -1;
    double ss = 0.0;
    for (int d = 0; d < dim; d++) ss += (double)vec[d] * vec[d];
    if (ss <= 1e-24) return -1;
    float *query = malloc((size_t)dim * sizeof *query);
    float *mean = malloc((size_t)dim * sizeof *mean);
    if (!query || !mean) { free(query); free(mean); return -1; }
    double inv = 1.0 / sqrt(ss);
    for (int d = 0; d < dim; d++) query[d] = (float)(vec[d] * inv);

    int nu = face_book_unique_count(b);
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

int face_book_identify(const FaceBook *b, const float *vec, int dim,
                       float threshold, float margin) {
    return face_book_identify_ex(b, vec, dim, threshold, margin, NULL);
}

static int write_book_json(KlBuf *o, const FaceBook *b) {
    if (kl_buf_s(o, "{\n  \"version\": 1,\n  \"model\": \"sface\",\n"))
        return -1;
    if (b->n > 0 && kl_buf_addf(o, "  \"dim\": %d,\n", b->e[0].dim))
        return -1;
    if (kl_buf_s(o, "  \"faces\": [\n")) return -1;
    for (int i = 0; i < b->n; i++) {
        const FpEntry *e = &b->e[i];
        if (kl_buf_addf(o, "    {\"name\": \"%s\", \"role\": \"%s\", ",
                        e->name, e->role[0] ? e->role : "member"))
            return -1;
        if (e->person[0] &&
            kl_buf_addf(o, "\"person\": \"%s\", ", e->person))
            return -1;
        if (kl_buf_s(o, "\"embedding\": [")) return -1;
        for (int d = 0; d < e->dim; d++) {
            if (kl_buf_addf(o, "%s%.7g", d ? ", " : "", e->vec[d]))
                return -1;
        }
        if (kl_buf_addf(o, "]}%s\n", i + 1 < b->n ? "," : "")) return -1;
    }
    return kl_buf_s(o, "  ]\n}\n");
}

int face_book_save(const FaceBook *b, char *err, size_t cap) {
    if (!b) {
        if (err) snprintf(err, cap, "face profiles: no book");
        return -1;
    }
    const char *path = face_profile_path();
    char dir[1024];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = 0;
        if (dir[0]) (void)kl_dir_create_p(dir, 0700, NULL, 0);
    }
    // Advisory lock next to the book so concurrent writers serialize their
    // atomic replacement.
    char lockpath[1100];
    snprintf(lockpath, sizeof lockpath, "%s.lock", path);
    char lerr[256] = "";
    void *lk = kl_file_lock(lockpath, 1, 0, lerr, sizeof lerr);
    if (!lk) {
        if (err) snprintf(err, cap, "cannot lock %s: %s", path,
                          lerr[0] ? lerr : "lock failed");
        return -1;
    }
    KlBuf o = {0};
    int rc = -1;
    if (write_book_json(&o, b) == 0) {
        char werr[256] = "";
        rc = kl_atrest_write_file(path, o.p ? o.p : "", o.n, 0600, 0,
                                  werr, sizeof werr);
        if (rc != 0 && err)
            snprintf(err, cap, "cannot save %s: %s", path,
                     werr[0] ? werr : "write failed");
    } else if (err) {
        snprintf(err, cap, "face profiles: out of memory");
    }
    kl_buf_free(&o);
    kl_file_unlock(lk);
    return rc;
}
