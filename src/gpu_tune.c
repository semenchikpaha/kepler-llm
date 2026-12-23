// gpu_tune.c — autotune cache paths/parser, card profiles and launch-shape
// planning. Everything here is cold-path: the hot GEMV loop only reads the
// per-slot ShapeRule/launch config resolved during model setup.
#include "gpu.h"
#include "qfmt.h"
#include "launch_plan.h"
#include "kernel_manifest.h"
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(_WIN32)
#define KLLM_PLATFORM "windows"
#elif defined(__linux__)
#define KLLM_PLATFORM "linux"
#elif defined(__APPLE__)
#define KLLM_PLATFORM "macos"
#else
#define KLLM_PLATFORM "unknown"
#endif

static void cache_tag(const char *in, char *out, size_t cap) {
    if (!out || cap == 0) return;
    size_t j = 0;
    for (const unsigned char *p = (const unsigned char *)(in ? in : "");
         *p && j + 1 < cap; p++)
        out[j++] = (isalnum(*p) || *p == '-' || *p == '_') ? (char)*p : '_';
    if (!j) {
        snprintf(out, cap, "unknown");
        return;
    }
    out[j] = 0;
}

int gpu_autotune_cache_path(char *out, size_t cap, const char *gpu,
                            int driver, int sm) {
    if (!out || cap == 0) return -1;
    const char *xdg = getenv("XDG_CACHE_HOME");
    const char *home = getenv("HOME");
    char base[768];
    if (xdg && *xdg) snprintf(base, sizeof base, "%s/kepler", xdg);
    else if (home && *home) snprintf(base, sizeof base, "%s/.cache/kepler", home);
    else snprintf(base, sizeof base, "/tmp/kepler-%ld", (long)getuid());
    char tag[96];
    cache_tag(gpu, tag, sizeof tag);
    int n = snprintf(out, cap, "%s/autotune-%s-%d-%d.json",
                     base, tag, driver, sm);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

int gpu_autotune_path(char *out, size_t cap) {
    if (!out || cap == 0) return -1;
    const char *ov = getenv("KLLM_AUTOTUNE_FILE");
    if (ov && *ov) {
        int n = snprintf(out, cap, "%s", ov);
        return n > 0 && (size_t)n < cap ? 0 : -1;
    }
    char name[128] = "unknown";
    int sm = 0;
    if (gpu_device_name(name, sizeof name) == 0) {
        gpu_device_caps(&sm, NULL);
    } else {
        const char *e = getenv("KLLM_SM");
        if (e && *e) sm = atoi(e);
    }
    return gpu_autotune_cache_path(out, cap, name, gpu_driver_version(), sm);
}

// ---- card profiles --------------------------------------------------------
// Normalized identity: lowercase alphanumerics only, without the vendor/model
// prefix words every NVIDIA board shares. "NVIDIA GeForce GT 740M" and
// "GT 740M" both become "gt740m"; the SM is a compatibility check, not the
// identity (GT 740M and GTX 880M are both sm_30 and must not share rows).
static void profile_norm(const char *in, char *out, size_t cap) {
    if (!out || cap == 0) return;
    char tmp[256];
    size_t j = 0;
    for (const unsigned char *p = (const unsigned char *)(in ? in : "");
         *p && j + 1 < sizeof tmp; p++) {
        if (isalnum(*p)) tmp[j++] = (char)tolower(*p);
    }
    tmp[j] = 0;
    const char *p = tmp;
    if (!strncmp(p, "nvidia", 6)) p += 6;
    if (!strncmp(p, "geforce", 7)) p += 7;
    snprintf(out, cap, "%s", p);
}

// Implemented below, after the small JSON reader used by cache/overlay files.
static int profile_overlay_find_alias(const char *norm, char *out, size_t cap);
static int profile_overlay_find_id(const char *force, char *out, size_t cap);

static int profile_resolve(const char *gpu_name, int sm, int n_sm,
                           char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    out[0] = 0;
    const char *force = getenv("KLLM_PROFILE");
    if (force && *force) {
        if (!strcmp(force, "generic") || !strcmp(force, "off") ||
            !strcmp(force, "none") || !strcmp(force, "0"))
            return 0;
        for (int i = 0; i < KLLM_CARD_PROFILE_N; i++) {
            const CardProfile *p = &kllm_card_profiles[i];
            if (strcasecmp(force, p->id)) continue;
            if (p->sm && sm && p->sm != sm) return 0;
            if (p->n_sm && n_sm && p->n_sm != n_sm) return 0;
            snprintf(out, cap, "%s", p->id);
            return 1;
        }
        return profile_overlay_find_id(force, out, cap);
    }
    if (!gpu_name || !*gpu_name) return 0;
    char norm[128], want[128];
    profile_norm(gpu_name, norm, sizeof norm);
    if (!norm[0]) return 0;
    for (int i = 0; i < KLLM_CARD_PROFILE_N; i++) {
        const CardProfile *p = &kllm_card_profiles[i];
        profile_norm(p->name, want, sizeof want);
        if (strcmp(norm, want)) continue;
        if (p->sm && sm && p->sm != sm) continue;
        if (p->n_sm && n_sm && p->n_sm != n_sm) continue;
        snprintf(out, cap, "%s", p->id);
        return 1;
    }
    return profile_overlay_find_alias(norm, out, cap);
}

const char *gpu_profile_for_device(const char *gpu_name, int sm, int n_sm) {
    static _Thread_local char id[48];
    return profile_resolve(gpu_name, sm, n_sm, id, sizeof id) ? id : NULL;
}

int gpu_current_profile(char *out, size_t cap) {
    if (!out || cap == 0) return -1;
    char name[128] = "";
    int sm = 0, n_sm = 0;
    if (gpu_device_name(name, sizeof name) == 0)
        gpu_device_caps(&sm, &n_sm);
    const char *id = name[0] ? gpu_profile_for_device(name, sm, n_sm) : NULL;
    snprintf(out, cap, "%s", id ? id : "generic");
    return 0;
}

// ---- kernel-pack identity -------------------------------------------------
static unsigned long long fnv_bytes(unsigned long long h, const void *p, size_t n) {
    const unsigned char *b = p;
    for (size_t i = 0; i < n; i++) {
        h ^= b[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static int cmp_strp(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

// Fingerprint the selected PTX pack by sorted file name + bytes. Cached per
// directory: a slot switch with a different sm_<N> pack recomputes it, while
// every cache read/write in the common single-pack case pays nothing extra.
static void kernel_pack_hash(char *out, size_t cap) {
    if (!out || cap == 0) return;
    const char *dir = kllm_kernels_dir();
    static char cached_dir[4096];
    static char cached[32];
    if (!strcmp(dir, cached_dir)) {
        snprintf(out, cap, "%s", cached);
        return;
    }
    unsigned long long h = 1469598103934665603ULL;
    DIR *d = opendir(dir);
    char **names = NULL;
    size_t n = 0, alloc = 0;
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            size_t l = strlen(e->d_name);
            if (l < 5 || strcmp(e->d_name + l - 4, ".ptx")) continue;
            if (n == alloc) {
                size_t na = alloc ? alloc * 2 : 256;
                char **nn = realloc(names, na * sizeof *names);
                if (!nn) break;
                names = nn; alloc = na;
            }
            names[n] = strdup(e->d_name);
            if (!names[n]) break;
            n++;
        }
        closedir(d);
    }
    if (n) qsort(names, n, sizeof *names, cmp_strp);
    for (size_t i = 0; i < n; i++) {
        char path[4200];
        snprintf(path, sizeof path, "%s/%s", dir, names[i]);
        FILE *f = fopen(path, "rb");
        h = fnv_bytes(h, names[i], strlen(names[i]));
        h = fnv_bytes(h, "\0", 1);
        if (f) {
            unsigned char buf[8192];
            size_t got;
            while ((got = fread(buf, 1, sizeof buf, f)) > 0)
                h = fnv_bytes(h, buf, got);
            fclose(f);
        } else {
            h = fnv_bytes(h, "missing", 7);
        }
        free(names[i]);
    }
    free(names);
    if (!d) h = fnv_bytes(h, dir, strlen(dir));
    snprintf(cached, sizeof cached, "%016llx", h);
    snprintf(cached_dir, sizeof cached_dir, "%s", dir);
    snprintf(out, cap, "%s", cached);
}

int gpu_cache_identity(GpuCacheIdentity *out) {
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    // Do not call gpu_init() here: it selects slot 0, while this function
    // must describe the thread's current slot.
    if (gpu_device_name(out->gpu, sizeof out->gpu) != 0) return -1;
    out->schema = GPU_CACHE_SCHEMA;
    snprintf(out->platform, sizeof out->platform, "%s", KLLM_PLATFORM);
    if (gpu_device_pci(out->pci, sizeof out->pci) != 0) return -1;
    int sm = 0, n_sm = 0;
    gpu_device_caps(&sm, &n_sm);
    out->sm = sm;
    out->n_sm = n_sm;
    out->driver = gpu_driver_version();
    kernel_pack_hash(out->kernel_hash, sizeof out->kernel_hash);
    const char *id = gpu_profile_for_device(out->gpu, sm, n_sm);
    snprintf(out->profile, sizeof out->profile, "%s", id ? id : "generic");
    return 0;
}

// ---- autotune cache -------------------------------------------------------
// Small JSON reader for the cache format written by tools/sweep_model. It is
// deliberately self-contained: gpu.c is linked into tools that do not carry a
// general JSON parser.
static const char *jp_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    return p;
}

static const char *jp_string(const char *p, char *out, size_t cap) {
    p = jp_ws(p);
    if (*p != '"') return NULL;
    p++;
    size_t n = 0;
    while (*p && *p != '"') {
        unsigned char c = (unsigned char)*p++;
        if (c == '\\') {
            c = (unsigned char)*p++;
            if (!c) return NULL;
            switch (c) {
            case 'n': c = '\n'; break;
            case 't': c = '\t'; break;
            case 'r': c = '\r'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case '"': case '\\': case '/': break;
            default: return NULL;
            }
        }
        if (c < 0x20) return NULL;
        if (out && cap && n + 1 < cap) out[n] = (char)c;
        if (cap && n + 1 < cap) n++;
    }
    if (*p != '"') return NULL;
    if (out && cap) out[n] = 0;
    return p + 1;
}

static const char *jp_int(const char *p, int *out) {
    p = jp_ws(p);
    int neg = 0;
    if (*p == '-') { neg = 1; p++; }
    if (*p < '0' || *p > '9') return NULL;
    long v = 0;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (*p - '0');
        if (v > 1000000000L) return NULL;
        p++;
    }
    if (out) *out = neg ? -(int)v : (int)v;
    return p;
}

static const char *jp_skip(const char *p) {
    p = jp_ws(p);
    if (*p == '"') return jp_string(p, NULL, 0);
    if (*p == '{' || *p == '[') {
        char open = *p, close = open == '{' ? '}' : ']';
        p = jp_ws(p + 1);
        if (*p == close) return p + 1;
        for (;;) {
            if (open == '{') {
                p = jp_string(p, NULL, 0);
                if (!p) return NULL;
                p = jp_ws(p);
                if (*p != ':') return NULL;
                p++;
            }
            p = jp_skip(p);
            if (!p) return NULL;
            p = jp_ws(p);
            if (*p == ',') { p++; continue; }
            if (*p == close) return p + 1;
            return NULL;
        }
    }
    if (!strncmp(p, "true", 4)) return p + 4;
    if (!strncmp(p, "false", 5)) return p + 5;
    if (!strncmp(p, "null", 4)) return p + 4;
    const char *s = p;
    if (*p == '-') p++;
    if (*p < '0' || *p > '9') return NULL;
    while ((*p >= '0' && *p <= '9') || *p == '.' || *p == 'e' ||
           *p == 'E' || *p == '+' || *p == '-') p++;
    return p > s ? p : NULL;
}

// Value of `key` in the JSON object at `obj` (which starts with '{').
static const char *jp_find_key(const char *obj, const char *key) {
    const char *p = jp_ws(obj);
    if (*p != '{') return NULL;
    p++;
    for (;;) {
        p = jp_ws(p);
        if (*p == '}') return NULL;
        char k[64];
        p = jp_string(p, k, sizeof k);
        if (!p) return NULL;
        p = jp_ws(p);
        if (*p != ':') return NULL;
        p = jp_ws(p + 1);
        if (!strcmp(k, key)) return p;
        p = jp_skip(p);
        if (!p) return NULL;
        p = jp_ws(p);
        if (*p == ',') { p++; continue; }
        if (*p == '}') return NULL;
        return NULL;
    }
}

static int jp_get_string(const char *obj, const char *key,
                         char *out, size_t cap) {
    const char *v = jp_find_key(obj, key);
    return v && jp_string(v, out, cap) ? 0 : -1;
}

static int jp_get_int(const char *obj, const char *key, int *out) {
    const char *v = jp_find_key(obj, key);
    return v && jp_int(v, out) ? 0 : -1;
}

// Strict string reader for data files: unlike jp_string() it rejects a value
// that does not fit, so a truncated profile alias can never be accepted.
static const char *jp_string_exact(const char *p, char *out, size_t cap) {
    p = jp_ws(p);
    if (*p != '"' || !out || cap == 0) return NULL;
    p++;
    size_t n = 0;
    while (*p && *p != '"') {
        unsigned char c = (unsigned char)*p++;
        if (c == '\\') {
            c = (unsigned char)*p++;
            if (!c) return NULL;
            switch (c) {
            case 'n': c = '\n'; break;
            case 't': c = '\t'; break;
            case 'r': c = '\r'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case '"': case '\\': case '/': break;
            default: return NULL;
            }
        }
        if (c < 0x20 || n + 1 >= cap) return NULL;
        out[n++] = (char)c;
    }
    if (*p != '"') return NULL;
    out[n] = 0;
    return p + 1;
}

// Walk an object and accept only unique keys from the allow-list. Every value
// is syntax-checked with jp_skip(), so unknown fields such as "sm", "ptx" or
// "kernel" make a data-only profile invalid instead of being silently ignored.
static int jp_object_keys_strict(const char *obj, const char *const *keys,
                                 int nkeys, unsigned *seen) {
    const char *p = jp_ws(obj);
    if (*p != '{') return -1;
    p = jp_ws(p + 1);
    unsigned got = 0;
    if (*p == '}') {
        if (seen) *seen = got;
        return 0;
    }
    for (;;) {
        char k[64];
        p = jp_string(p, k, sizeof k);
        if (!p) return -1;
        int idx = -1;
        for (int i = 0; i < nkeys; i++)
            if (!strcmp(k, keys[i])) { idx = i; break; }
        if (idx < 0 || idx >= 32 || (got & (1u << idx))) return -1;
        got |= 1u << idx;
        p = jp_ws(p);
        if (*p != ':') return -1;
        p = jp_skip(p + 1);
        if (!p) return -1;
        p = jp_ws(p);
        if (*p == ',') { p++; continue; }
        if (*p == '}') {
            if (seen) *seen = got;
            return 0;
        }
        return -1;
    }
}

// ---- trusted external card profiles --------------------------------------
// Overlay files are data only: id, aliases and launch-plan rows. Hardware
// facts (sm/n_sm), capabilities, PTX paths and kernel names are deliberately
// absent from the schema and rejected if present.
#define PROFILE_OVERLAY_MAX_BYTES (256 * 1024)
#define PROFILE_OVERLAY_ROWS      64
#define PROFILE_OVERLAY_ALIASES   16

typedef struct {
    qfmt_t f;
    int M, K, R, W;
    const KernelCandidate *cand;
} ProfileRow;

typedef struct {
    char id[48];
    char aliases[PROFILE_OVERLAY_ALIASES][128];
    int n_alias;
    ProfileRow rows[PROFILE_OVERLAY_ROWS];
    int n_row;
} ProfileOverlay;

static int profile_id_ok(const char *s) {
    if (!s || !*s || !strcmp(s, "generic")) return 0;
    size_t n = strlen(s);
    if (n > 47 || s[0] == '-' || s[n - 1] == '-') return 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
            return 0;
    }
    return 1;
}

static int profile_parse_fail(char *why, size_t cap, const char *msg) {
    if (why && cap) snprintf(why, cap, "%s", msg);
    return -1;
}

static int profile_parse_file(const char *path, ProfileOverlay *out,
                              char *why, size_t whycap) {
    if (why && whycap) why[0] = 0;
    if (!path || !out) return profile_parse_fail(why, whycap, "bad argument");
    FILE *f = fopen(path, "rb");
    if (!f) return profile_parse_fail(why, whycap, "cannot open");
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return profile_parse_fail(why, whycap, "cannot seek");
    }
    long sz = ftell(f);
    if (sz < 0 || sz > PROFILE_OVERLAY_MAX_BYTES) {
        fclose(f);
        return profile_parse_fail(why, whycap, "file too large");
    }
    rewind(f);
    char *buf = malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return profile_parse_fail(why, whycap, "out of memory");
    }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[got] = 0;
    if (got != (size_t)sz) {
        free(buf);
        return profile_parse_fail(why, whycap, "short read");
    }
#define PROFILE_FAIL(msg) do { \
        free(buf); \
        return profile_parse_fail(why, whycap, msg); \
    } while (0)
    const char *root = jp_ws(buf);
    if (*root != '{') PROFILE_FAIL("root must be an object");
    static const char *const root_keys[] = {
        "schema", "id", "aliases", "status", "source", "rows"
    };
    unsigned seen = 0;
    if (jp_object_keys_strict(root, root_keys, 6, &seen) != 0)
        PROFILE_FAIL("unknown/duplicate field or invalid JSON");
    const char *doc_end = jp_skip(root);
    if (!doc_end || *jp_ws(doc_end)) PROFILE_FAIL("trailing data");

    int schema = -1;
    if (jp_get_int(root, "schema", &schema) != 0 ||
        schema != KLLM_PROFILE_OVERLAY_SCHEMA)
        PROFILE_FAIL("unsupported schema");
    memset(out, 0, sizeof *out);
    const char *idp = jp_find_key(root, "id");
    if (!idp || !jp_string_exact(idp, out->id, sizeof out->id) ||
        !profile_id_ok(out->id))
        PROFILE_FAIL("invalid profile id");

    const char *ap = jp_find_key(root, "aliases");
    if (!ap || *ap != '[') PROFILE_FAIL("aliases must be an array");
    ap = jp_ws(ap + 1);
    if (*ap == ']') PROFILE_FAIL("aliases must not be empty");
    for (;;) {
        char raw[256], norm[128];
        ap = jp_string_exact(ap, raw, sizeof raw);
        if (!ap) PROFILE_FAIL("invalid alias");
        profile_norm(raw, norm, sizeof norm);
        if (!norm[0]) PROFILE_FAIL("empty alias");
        int dup = 0;
        for (int i = 0; i < out->n_alias; i++)
            if (!strcmp(out->aliases[i], norm)) { dup = 1; break; }
        if (!dup) {
            if (out->n_alias >= PROFILE_OVERLAY_ALIASES)
                PROFILE_FAIL("too many aliases");
            snprintf(out->aliases[out->n_alias], sizeof out->aliases[0],
                     "%s", norm);
            out->n_alias++;
        }
        ap = jp_ws(ap);
        if (*ap == ',') { ap++; continue; }
        if (*ap == ']') break;
        PROFILE_FAIL("invalid aliases array");
    }

    const char *sp = jp_find_key(root, "status");
    if (sp) {
        char status[16];
        if (!jp_string_exact(sp, status, sizeof status) ||
            (strcmp(status, "reported") && strcmp(status, "verified")))
            PROFILE_FAIL("status must be reported or verified");
    }
    const char *srcp = jp_find_key(root, "source");
    if (srcp) {
        char source[256];
        if (!jp_string_exact(srcp, source, sizeof source))
            PROFILE_FAIL("invalid source");
    }

    const char *rp = jp_find_key(root, "rows");
    if (!rp || *rp != '[') PROFILE_FAIL("rows must be an array");
    rp = jp_ws(rp + 1);
    if (*rp != ']') {
        static const char *const row_keys[] = {
            "fmt", "M", "K", "R", "W", "kernel"
        };
        for (;;) {
            rp = jp_ws(rp);
            if (*rp != '{') PROFILE_FAIL("invalid row");
            const char *rend = jp_skip(rp);
            if (!rend) PROFILE_FAIL("invalid row");
            unsigned rseen = 0;
            if (jp_object_keys_strict(rp, row_keys, 6, &rseen) != 0 ||
                (rseen & 0x1fu) != 0x1fu)
                PROFILE_FAIL("row needs unique fmt,M,K,R,W and optional kernel");
            const char *fp = jp_find_key(rp, "fmt");
            char fname[16];
            int M = 0, K = 0, R = 0, W = 0;
            if (!fp || !jp_string_exact(fp, fname, sizeof fname) ||
                jp_get_int(rp, "M", &M) != 0 ||
                jp_get_int(rp, "K", &K) != 0 ||
                jp_get_int(rp, "R", &R) != 0 ||
                jp_get_int(rp, "W", &W) != 0)
                PROFILE_FAIL("row fields are invalid");
            if (M <= 0 || M > 10000000 || K <= 0 || K > 10000000 ||
                R < 1 || R > 8 || W < 1 || W > 8)
                PROFILE_FAIL("row values out of range");
            qfmt_t fmt = QF_NFMT;
            for (int i = 0; i < QF_NFMT; i++)
                if (!strcmp(fname, qf_name((qfmt_t)i))) {
                    fmt = (qfmt_t)i;
                    break;
                }
            if (fmt == QF_NFMT) PROFILE_FAIL("unknown row fmt");
            const char *kp = jp_find_key(rp, "kernel");
            const KernelCandidate *cand = kllm_kernel_default_candidate();
            if (kp) {
                char kname[48];
                if (!jp_string_exact(kp, kname, sizeof kname))
                    PROFILE_FAIL("invalid kernel candidate id");
                cand = kllm_kernel_candidate(kname);
                if (!cand)
                    PROFILE_FAIL("unknown trusted kernel candidate");
            }
            if (!cand || !kllm_kernel_candidate_supports(cand, fmt, 0, R, W))
                PROFILE_FAIL("kernel candidate does not support this row");
            if (out->n_row >= PROFILE_OVERLAY_ROWS)
                PROFILE_FAIL("too many rows");
            ProfileRow *row = &out->rows[out->n_row++];
            row->f = fmt; row->M = M; row->K = K; row->R = R; row->W = W;
            row->cand = cand;
            rp = jp_ws(rend);
            if (*rp == ',') { rp++; continue; }
            if (*rp == ']') break;
            PROFILE_FAIL("invalid rows array");
        }
    }
#undef PROFILE_FAIL
    free(buf);
    return 0;
}

static int profile_path_abs(const char *p) {
#if defined(_WIN32)
    return (isalpha((unsigned char)p[0]) && p[1] == ':') ||
           p[0] == '\\' || p[0] == '/';
#else
    return p[0] == '/';
#endif
}

#if defined(_WIN32)
#define PROFILE_PATH_SEP ';'
#else
#define PROFILE_PATH_SEP ':'
#endif

static void profile_add_dir(char dirs[][1024], int *ndir, int max,
                            const char *s) {
    if (!s || !*s || !profile_path_abs(s) || *ndir >= max) return;
    for (int i = 0; i < *ndir; i++)
        if (!strcmp(dirs[i], s)) return;
    int n = snprintf(dirs[*ndir], 1024, "%s", s);
    if (n > 0 && n < 1024) (*ndir)++;
}

// Trusted search order: explicit KLLM_PROFILES_DIR (kept for tests and
// packagers), otherwise system dir followed by the user config dir. Later
// files in sorted order win on duplicate rows, so a user overlay can override
// a system row for the same shape. cwd and model directories are never read.
static void profile_collect_dirs(char dirs[][1024], int *ndir, int max) {
    const char *off = getenv("KLLM_PROFILES");
    if (off && (!strcmp(off, "off") || !strcmp(off, "0") ||
                !strcmp(off, "none")))
        return;
    const char *env = getenv("KLLM_PROFILES_DIR");
    if (env && *env) {
        const char *p = env;
        while (*p && *ndir < max) {
            const char *e = strchr(p, PROFILE_PATH_SEP);
            size_t n = e ? (size_t)(e - p) : strlen(p);
            if (n > 0 && n < 1024) {
                char tmp[1024];
                memcpy(tmp, p, n);
                tmp[n] = 0;
                profile_add_dir(dirs, ndir, max, tmp);
            }
            if (!e) break;
            p = e + 1;
        }
        return;
    }
    profile_add_dir(dirs, ndir, max, "/etc/kepler/profiles.d");
    char user[1024];
    const char *xdg = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");
    if (xdg && *xdg && profile_path_abs(xdg))
        snprintf(user, sizeof user, "%s/kepler/profiles.d", xdg);
    else if (home && *home && profile_path_abs(home))
        snprintf(user, sizeof user, "%s/.config/kepler/profiles.d", home);
    else
        user[0] = 0;
    if (user[0]) profile_add_dir(dirs, ndir, max, user);
}

typedef void (*ProfileVisitFn)(const ProfileOverlay *ov, const char *path,
                               void *ctx);

static void profile_scan(ProfileVisitFn visit, void *ctx) {
    char dirs[16][1024];
    int ndir = 0;
    profile_collect_dirs(dirs, &ndir, 16);
    for (int di = 0; di < ndir; di++) {
        DIR *d = opendir(dirs[di]);
        if (!d) continue;
        char **names = NULL;
        size_t n = 0, alloc = 0;
        struct dirent *e;
        while ((e = readdir(d)) && n < 256) {
            size_t l = strlen(e->d_name);
            if (l < 6 || strcmp(e->d_name + l - 5, ".json")) continue;
            if (n == alloc) {
                size_t na = alloc ? alloc * 2 : 32;
                char **nn = realloc(names, na * sizeof *names);
                if (!nn) break;
                names = nn;
                alloc = na;
            }
            names[n] = strdup(e->d_name);
            if (!names[n]) break;
            n++;
        }
        closedir(d);
        if (n) qsort(names, n, sizeof *names, cmp_strp);
        for (size_t i = 0; i < n; i++) {
            char path[4096];
            int pn = snprintf(path, sizeof path, "%s/%s", dirs[di], names[i]);
            struct stat st;
            if (pn > 0 && (size_t)pn < sizeof path &&
                lstat(path, &st) == 0 && S_ISREG(st.st_mode)) {
                ProfileOverlay ov;
                char why[128];
                if (profile_parse_file(path, &ov, why, sizeof why) != 0) {
                    fprintf(stderr, "[profile] ignoring %s: %s\n", path, why);
                } else if (visit) {
                    visit(&ov, path, ctx);
                }
            }
            free(names[i]);
        }
        free(names);
    }
}

typedef struct {
    char want[128];
    char found[48];
    int ok;
} ProfileFind;

static void visit_find_alias(const ProfileOverlay *ov, const char *path,
                             void *ctx) {
    (void)path;
    ProfileFind *f = ctx;
    for (int i = 0; i < ov->n_alias; i++)
        if (!strcmp(ov->aliases[i], f->want)) {
            snprintf(f->found, sizeof f->found, "%s", ov->id);
            f->ok = 1;
        }
}

static void visit_find_id(const ProfileOverlay *ov, const char *path,
                          void *ctx) {
    (void)path;
    ProfileFind *f = ctx;
    if (!strcasecmp(ov->id, f->want)) {
        snprintf(f->found, sizeof f->found, "%s", ov->id);
        f->ok = 1;
    }
}

static int profile_overlay_find_alias(const char *norm, char *out, size_t cap) {
    ProfileFind f;
    memset(&f, 0, sizeof f);
    snprintf(f.want, sizeof f.want, "%s", norm);
    profile_scan(visit_find_alias, &f);
    if (!f.ok) return 0;
    snprintf(out, cap, "%s", f.found);
    return 1;
}

static int profile_overlay_find_id(const char *force, char *out, size_t cap) {
    ProfileFind f;
    memset(&f, 0, sizeof f);
    snprintf(f.want, sizeof f.want, "%s", force);
    profile_scan(visit_find_id, &f);
    if (!f.ok) return 0;
    snprintf(out, cap, "%s", f.found);
    return 1;
}

typedef struct {
    const char *profile;   // NULL means every overlay profile
    int applied;
} ProfileApply;

static void visit_apply(const ProfileOverlay *ov, const char *path,
                        void *ctx) {
    (void)path;
    ProfileApply *a = ctx;
    if (a->profile && strcmp(a->profile, ov->id)) return;
    for (int i = 0; i < ov->n_row; i++) {
        const ProfileRow *r = &ov->rows[i];
        if (gpu_set_launch_shape_kernel(r->f, r->M, r->K, r->R, r->W,
                                        r->cand->id) == 0)
            a->applied++;
    }
}

static int profile_apply_overlays(const char *profile_id, int all) {
    ProfileApply a;
    a.profile = all ? NULL : profile_id;
    a.applied = 0;
    profile_scan(visit_apply, &a);
    return a.applied;
}

int gpu_apply_overlay_plan(const char *profile_id) {
    if (!profile_id || !*profile_id || !strcmp(profile_id, "generic")) return 0;
    return profile_apply_overlays(profile_id, 0);
}

typedef struct {
    const char *profile;
    int rows, files;
} ProfileStats;

static void visit_stats(const ProfileOverlay *ov, const char *path,
                        void *ctx) {
    (void)path;
    ProfileStats *s = ctx;
    if (strcmp(s->profile, ov->id)) return;
    s->files++;
    s->rows += ov->n_row;
}

int gpu_profile_overlay_stats(const char *profile_id, int *rows, int *files) {
    if (rows) *rows = 0;
    if (files) *files = 0;
    if (!profile_id || !*profile_id || !strcmp(profile_id, "generic")) return 0;
    ProfileStats s = { profile_id, 0, 0 };
    profile_scan(visit_stats, &s);
    if (rows) *rows = s.rows;
    if (files) *files = s.files;
    return 0;
}

// Core cache reader. strict=0 is the legacy sm/driver check used by old
// callers/tests; strict=1 requires the complete local-machine envelope and
// compares every identity field before applying a single rule.
static int cache_load_ex(const char *path, const GpuCacheIdentity *want,
                         int strict, int req_sm, int req_driver, int apply) {
    if (!path || !*path) return -1;
    if (strict && !want) return -1;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    long sz = ftell(f);
    if (sz < 0 || sz > (4 << 20)) { fclose(f); return -1; }
    rewind(f);
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return -1; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[got] = 0;
    const char *root = jp_ws(buf);
    if (*root != '{') { free(buf); return -1; }

    if (strict) {
        int schema = -1;
        if (jp_get_int(root, "schema", &schema) != 0 ||
            schema != want->schema ||
            schema != GPU_CACHE_SCHEMA) {
            free(buf); return -1;
        }
        char s_platform[16], s_gpu[128], s_pci[32], s_hash[32];
        int s_sm = -1, s_nsm = -1, s_drv = -1;
        if (jp_get_string(root, "platform", s_platform, sizeof s_platform) != 0 ||
            jp_get_string(root, "gpu", s_gpu, sizeof s_gpu) != 0 ||
            jp_get_string(root, "pci", s_pci, sizeof s_pci) != 0 ||
            jp_get_string(root, "kernel_hash", s_hash, sizeof s_hash) != 0 ||
            jp_get_int(root, "sm", &s_sm) != 0 ||
            jp_get_int(root, "n_sm", &s_nsm) != 0 ||
            jp_get_int(root, "driver", &s_drv) != 0) {
            free(buf); return -1;
        }
        if (strcmp(s_platform, want->platform) ||
            strcmp(s_gpu, want->gpu) ||
            strcmp(s_pci, want->pci) ||
            strcmp(s_hash, want->kernel_hash) ||
            s_sm != want->sm || s_nsm != want->n_sm ||
            s_drv != want->driver) {
            free(buf); return -1;
        }
    } else {
        int fsm = -1;
        if (jp_get_int(root, "sm", &fsm) != 0) { free(buf); return -1; }
        if (req_sm > 0 && fsm != req_sm) { free(buf); return -1; }
        int fdrv = -1;
        if (jp_get_int(root, "driver", &fdrv) == 0 && req_driver > 0 &&
            fdrv != req_driver) {
            free(buf);
            return -1;
        }
    }

    const char *rules = jp_find_key(root, "rules");
    if (!rules || *rules != '[') { free(buf); return -1; }
    const char *p = jp_ws(rules + 1);
    struct {
        qfmt_t f; int M, K, R, W;
        const KernelCandidate *cand;
    } pend[64];
    int npend = 0, bad = 0;
    for (;;) {
        p = jp_ws(p);
        if (*p == ']') break;
        if (*p != '{') { bad = 1; break; }
        const char *obj = p;
        const char *end = jp_skip(obj);
        if (!end) { bad = 1; break; }
        char name[16];
        int M = 0, K = 0, R = 0, W = 0;
        if (jp_get_string(obj, "fmt", name, sizeof name) == 0 &&
            jp_get_int(obj, "M", &M) == 0 && jp_get_int(obj, "K", &K) == 0 &&
            jp_get_int(obj, "R", &R) == 0 && jp_get_int(obj, "W", &W) == 0 &&
            M > 0 && M <= 10000000 && K > 0 && K <= 10000000 &&
            R >= 1 && R <= 8 && W >= 1 && W <= 8 && npend < 64) {
            qfmt_t fmt = QF_NFMT;
            for (int i = 0; i < QF_NFMT; i++)
                if (!strcmp(name, qf_name((qfmt_t)i))) { fmt = (qfmt_t)i; break; }
            const KernelCandidate *cand = kllm_kernel_default_candidate();
            int kernel_ok = 1;
            const char *kp = jp_find_key(obj, "kernel");
            if (kp) {
                char kname[48];
                if (!jp_string_exact(kp, kname, sizeof kname)) {
                    kernel_ok = 0;
                } else {
                    cand = kllm_kernel_candidate(kname);
                    if (!cand) kernel_ok = 0;
                }
            }
            if (fmt != QF_NFMT && kernel_ok && cand &&
                kllm_kernel_candidate_supports(cand, fmt, 0, R, W)) {
                pend[npend].f = fmt; pend[npend].M = M; pend[npend].K = K;
                pend[npend].R = R; pend[npend].W = W;
                pend[npend].cand = cand; npend++;
            }
        }
        p = jp_ws(end);
        if (*p == ',') { p++; continue; }
        if (*p == ']') break;
        bad = 1;
        break;
    }
    // Validate the whole document before applying anything: a truncated cache
    // must not wipe or partially overwrite the built-in launch plan.
    const char *all_end = bad ? NULL : jp_skip(root);
    if (!all_end || *jp_ws(all_end)) bad = 1;
    if (bad) { free(buf); return -1; }
    int applied = 0;
    if (apply) {
        for (int i = 0; i < npend; i++)
            if (gpu_set_launch_shape_kernel(pend[i].f, pend[i].M, pend[i].K,
                                            pend[i].R, pend[i].W,
                                            pend[i].cand->id) == 0) applied++;
    } else {
        applied = npend;
    }
    free(buf);
    return applied;
}

int gpu_load_launch_cache_for(const char *path, const GpuCacheIdentity *want) {
    return cache_load_ex(path, want, 1, 0, 0, 1);
}

int gpu_load_launch_cache(const char *path, int sm, int driver) {
    return cache_load_ex(path, NULL, 0, sm, driver, 1);
}

int gpu_tuning_report(GpuTuningReport *out) {
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    if (gpu_cache_identity(&out->id) != 0) return -1;
    snprintf(out->kernel_dir, sizeof out->kernel_dir, "%s", kllm_kernels_dir());
    if (gpu_autotune_path(out->cache_path, sizeof out->cache_path) != 0)
        out->cache_path[0] = 0;
    for (int i = 0; i < KLLM_LAUNCH_PLAN_N; i++) {
        const LaunchPlan *p = &kllm_launch_plan[i];
        if (p->profile && !strcmp(p->profile, out->id.profile))
            out->builtin_rows++;
    }
    gpu_profile_overlay_stats(out->id.profile, &out->overlay_rows,
                              &out->overlay_files);
    out->kernel_candidates = KLLM_KERNEL_CANDIDATE_N;
    const KernelCandidate *defc = kllm_kernel_default_candidate();
    if (defc) snprintf(out->default_kernel, sizeof out->default_kernel,
                       "%s", defc->id);
    const char *force = getenv("KLLM_PROFILE");
    out->profile_forced = force && *force &&
                          strcmp(force, "generic") && strcmp(force, "off") &&
                          strcmp(force, "none") && strcmp(force, "0") &&
                          !strcmp(force, out->id.profile);
    if (out->cache_path[0] && access(out->cache_path, F_OK) == 0) {
        int n = cache_load_ex(out->cache_path, &out->id, 1, 0, 0, 0);
        if (n >= 0) {
            out->cache_state = GPU_TUNING_CACHE_VALID;
            out->cache_rules = n;
        } else {
            out->cache_state = GPU_TUNING_CACHE_REJECTED;
        }
    } else {
        out->cache_state = GPU_TUNING_CACHE_ABSENT;
    }
    return 0;
}

// Built-in rows belong to card profiles, never to an SM-wide default.
int gpu_apply_builtin_plan(const char *profile_id) {
    if (!profile_id || !*profile_id || !strcmp(profile_id, "generic")) return 0;
    int n = 0;
    for (int i = 0; i < KLLM_LAUNCH_PLAN_N; i++) {
        const LaunchPlan *p = &kllm_launch_plan[i];
        if (!p->profile || strcmp(p->profile, profile_id)) continue;
        if (gpu_set_launch_shape(p->fmt, p->M, p->K, p->R, p->W) == 0) n++;
    }
    return n;
}

// Table lookup for the shapes the model has: see include/launch_plan.h.
int gpu_apply_launch_plan(void) {
    int sm = 0, n_sm = 0;
    char name[128] = "", profile[48] = "generic";
    if (gpu_device_name(name, sizeof name) == 0) {
        gpu_device_caps(&sm, &n_sm);
        const char *id = gpu_profile_for_device(name, sm, n_sm);
        if (id) snprintf(profile, sizeof profile, "%s", id);
    }
    const char *force = getenv("KLLM_LAUNCH_PLAN");
    int want_force = force && (!strcmp(force, "on") || !strcmp(force, "force"));
    int plan_off = force && (!strcmp(force, "off") || !strcmp(force, "0"));
    int n = 0;
    if (!plan_off) {
        if (want_force) {
            for (int i = 0; i < KLLM_LAUNCH_PLAN_N; i++) {
                const LaunchPlan *p = &kllm_launch_plan[i];
                if (gpu_set_launch_shape(p->fmt, p->M, p->K, p->R, p->W) == 0) n++;
            }
            n += profile_apply_overlays(NULL, 1);
        } else {
            int skipped = 0;
            for (int i = 0; i < KLLM_LAUNCH_PLAN_N; i++) {
                const LaunchPlan *p = &kllm_launch_plan[i];
                if (!p->profile || strcmp(p->profile, profile)) { skipped++; continue; }
                if (gpu_set_launch_shape(p->fmt, p->M, p->K, p->R, p->W) == 0) n++;
            }
            if (skipped && getenv("KLLM_DBG_CFG"))
                fprintf(stderr, "[cfg] launch plan: %d profile row(s) skipped on %s (sm_%d, %d SM)\n",
                        skipped, profile, sm, n_sm);
            if (strcmp(profile, "generic")) {
                int orows = gpu_apply_overlay_plan(profile);
                if (orows && getenv("KLLM_DBG_CFG"))
                    fprintf(stderr, "[cfg] profile overlay: %d row(s) for %s\n",
                            orows, profile);
                n += orows;
            }
        }
    }
    const char *ae = getenv("KLLM_AUTOTUNE");
    int cache_off = ae && (!strcmp(ae, "off") || !strcmp(ae, "0"));
    if (!cache_off) {
        char path[1024];
        GpuCacheIdentity id;
        if (gpu_autotune_path(path, sizeof path) == 0 &&
            gpu_cache_identity(&id) == 0) {
            int c = gpu_load_launch_cache_for(path, &id);
            if (c >= 0) {
                n += c;
                if (getenv("KLLM_DBG_CFG"))
                    fprintf(stderr, "[cfg] autotune cache: %d shape(s) from %s\n", c, path);
            } else if (access(path, F_OK) == 0 && getenv("KLLM_DBG_CFG")) {
                fprintf(stderr, "[cfg] autotune cache ignored (stale/foreign/bad): %s\n", path);
            }
        }
    }
    return n;
}
