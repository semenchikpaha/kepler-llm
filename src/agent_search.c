// agent_search.c — native recursive path search for the local agent.
//
// Walks the tree with opendir(3)/lstat(2), never following symlinked
// directories, and matches a case-insensitive substring against the path
// relative to the search root (ASCII and Cyrillic are folded). Work is
// bounded so a query from $HOME or / stays fast and deterministic: sorted
// results, depth 16, 50000 visited entries, 2000 recorded matches.
#include "agent_tools_internal.h"
#include "face_profile.h"
#include "kl_platform.h"
#include "kl_util.h"
#include "fast_memory.h"
#include "person_store.h"
#include "presence.h"
#include "sensor_registry.h"
#include "session_log.h"
#include "voice_profile.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

// ---- protected personal stores -------------------------------------------
// Direct file tools must not read the personal stores that the assistant
// accesses through its own person/memory/graph APIs. The stores may also be
// unencrypted in plaintext mode, so this protects the access story even when
// at-rest encryption is off.

#define SENS_MAX_ROOTS 16

typedef struct {
    char path[PATH_MAX];
    int kind;   // 0 = exact file, 1 = directory tree, 2 = file + sidecars
} AgentSensRoot;

static void sens_sep(char *s) {
#if defined(_WIN32)
    for (; *s; s++)
        if (*s == '\\') *s = '/';
#else
    (void)s;
#endif
}

// Canonical absolute path: realpath when the path exists, lexical
// normalization otherwise (for missing files and ancestors).
static int sens_abs_norm(const char *path, char *out, size_t cap) {
    if (!path || !*path || !out || cap < 2) return -1;
    char real[PATH_MAX];
    if (kl_path_real(path, real, sizeof real) == 0) {
        size_t n = strlen(real);
        if (n + 1 > cap) return -1;
        memcpy(out, real, n + 1);
        sens_sep(out);
        return 0;
    }
    char work[PATH_MAX * 2];
    if (kl_path_is_abs(path)) {
        if (snprintf(work, sizeof work, "%s", path) >= (int)sizeof work)
            return -1;
    } else {
        char cwd[PATH_MAX];
        if (kl_platform_cwd(cwd, sizeof cwd) != 0) return -1;
        if (snprintf(work, sizeof work, "%s/%s", cwd, path) >=
            (int)sizeof work)
            return -1;
    }
    sens_sep(work);
    char norm[PATH_MAX * 2];
    size_t o = 0;
    if (work[0] == '/') norm[o++] = '/';
    size_t cut[256];
    int depth = 0;
    const char *p = work;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *q = p;
        while (*q && *q != '/') q++;
        size_t len = (size_t)(q - p);
        int dot = len == 1 && p[0] == '.';
        int dotdot = len == 2 && p[0] == '.' && p[1] == '.';
        if (!dot && !dotdot) {
            if (depth >= (int)(sizeof cut / sizeof cut[0])) return -1;
            cut[depth] = o;
            if (depth > 0) {
                if (o + 1 >= sizeof norm) return -1;
                norm[o++] = '/';
            }
            if (o + len >= sizeof norm) return -1;
            memcpy(norm + o, p, len);
            o += len;
            depth++;
        } else if (dotdot && depth > 0) {
            depth--;
            o = cut[depth];
        }
        p = q;
    }
    if (o == 0) {
        if (work[0] == '/') norm[o++] = '/';
        else return -1;
    }
    norm[o] = 0;
    if (o + 1 > cap) return -1;
    memcpy(out, norm, o + 1);
    return 0;
}

static void sens_add(AgentSensRoot *roots, int *n, const char *path,
                     int kind) {
    if (*n >= SENS_MAX_ROOTS || !path || !*path) return;
    if (sens_abs_norm(path, roots[*n].path, sizeof roots[*n].path) != 0)
        return;
    roots[*n].kind = kind;
    (*n)++;
}

static void sens_add_parent(AgentSensRoot *roots, int *n, const char *path) {
    char abs[PATH_MAX];
    if (sens_abs_norm(path, abs, sizeof abs) != 0) return;
    char *slash = strrchr(abs, '/');
    if (slash && slash != abs) {
        *slash = 0;
        sens_add(roots, n, abs, 1);
    } else {
        sens_add(roots, n, abs, 0);
    }
}

static int sens_env_set(const char *name) {
    const char *v = getenv(name);
    return v && *v;
}

static void sens_collect(AgentSensRoot *roots, int *n) {
    *n = 0;
    const char *p = person_store_path();
    if (sens_env_set("KEPLER_PERSONS_FILE")) sens_add(roots, n, p, 0);
    else sens_add_parent(roots, n, p);
    p = face_profile_path();
    if (sens_env_set("KEPLER_FACE_PROFILE")) sens_add(roots, n, p, 0);
    else sens_add_parent(roots, n, p);
    p = voice_profile_path();
    if (sens_env_set("KEPLER_VOICE_PROFILE")) sens_add(roots, n, p, 0);
    else sens_add_parent(roots, n, p);
    if (sens_env_set("KEPLER_PRESENCE_DIR")) {
        sens_add(roots, n, presence_dir(), 1);
    } else {
        sens_add(roots, n, presence_path(), 0);
        sens_add(roots, n, presence_events_path(), 0);
    }
    // Sensor registry and fast/episodic event memory hold source/zones and
    // recent sensor details; access goes through the registry/event APIs.
    sens_add(roots, n, sensors_dir(), 1);
    sens_add(roots, n, fast_memory_dir(), 1);
    char mem[PATH_MAX];
    const char *env = getenv("KEPLER_MEMORY_DIR");
    if (env && *env) {
        snprintf(mem, sizeof mem, "%s", env);
    } else {
        char dir[PATH_MAX];
        if (kl_platform_app_dir(KLLM_APPDIR_DATA, "kepler", dir,
                                sizeof dir) == 0)
            snprintf(mem, sizeof mem, "%s/memory", dir);
        else
            mem[0] = 0;
    }
    if (mem[0]) sens_add(roots, n, mem, 1);
    const char *pf = getenv("KEPLER_ATREST_PASSPHRASE_FILE");
    if (pf && *pf) sens_add(roots, n, pf, 0);
    // Session journals and their sidecars (summary/meta/queue/park/kv) hold
    // full conversations; the model reads them via session_search/session_read.
    char slog_dir[PATH_MAX];
    if (slog_default_dir(slog_dir, sizeof slog_dir) == 0)
        sens_add(roots, n, slog_dir, 1);
    char slog_main[PATH_MAX];
    if (slog_main_path(slog_main, sizeof slog_main) == 0)
        sens_add(roots, n, slog_main, 2);
}

static int sens_inside(const char *root, int kind, const char *path) {
    size_t rl = strlen(root), pl = strlen(path);
    if (rl == pl && !memcmp(root, path, rl)) return 1;
    if (kind == 0 || pl <= rl) return 0;
    if (memcmp(root, path, rl)) return 0;
    if (kind == 1) {
        if (rl == 1 && root[0] == '/') return 1;
        return path[rl] == '/';
    }
    // kind 2: exact journal file plus its dot-suffix sidecars in the same dir.
    if (path[rl] != '.') return 0;
    for (const char *q = path + rl + 1; *q; q++)
        if (*q == '/' || *q == '\\') return 0;
    return 1;
}

static int sens_match_in(const AgentSensRoot *roots, int n,
                         const char *abspath) {
    for (int i = 0; i < n; i++)
        if (sens_inside(roots[i].path, roots[i].kind, abspath)) return 1;
    return 0;
}

static int sens_ancestor(const char *abs, const AgentSensRoot *r) {
    size_t al = strlen(abs), rl = strlen(r->path);
    if (al >= rl || memcmp(abs, r->path, al)) return 0;
    if (al == 1 && abs[0] == '/') return 1;
    return r->path[al] == '/';
}

int agent_path_is_sensitive(const char *path) {
    char abs[PATH_MAX];
    if (sens_abs_norm(path, abs, sizeof abs) != 0) return 0;
    AgentSensRoot roots[SENS_MAX_ROOTS];
    int n = 0;
    sens_collect(roots, &n);
    return sens_match_in(roots, n, abs);
}

int agent_path_reaches_sensitive(const char *path) {
    char abs[PATH_MAX];
    if (sens_abs_norm(path, abs, sizeof abs) != 0) return 0;
    AgentSensRoot roots[SENS_MAX_ROOTS];
    int n = 0;
    sens_collect(roots, &n);
    if (sens_match_in(roots, n, abs)) return 1;
    for (int i = 0; i < n; i++)
        if (sens_ancestor(abs, &roots[i])) return 1;
    return 0;
}

#define FIND_MAX_DEPTH    16
#define FIND_MAX_VISITED  50000
#define FIND_MAX_MATCHES  2000
#define FIND_MAX_OUT      (64 * 1024)

typedef struct {
    const char *root;
    char *query_folded;
    char **matches;
    int nmatches, capmatches;
    long visited, skipped;
    int hit_match_cap, hit_visit_cap;
    AgentSensRoot roots[SENS_MAX_ROOTS];
    int nroots;
} FindCtx;

// Copy s lowercasing ASCII and Cyrillic (А-Я, Ё and Ѐ-Џ) so queries match
// regardless of case in both languages. Other bytes pass through unchanged.
static char *fold_utf8_dup(const char *s) {
    size_t n = strlen(s);
    char *out = malloc(n + 1);
    if (!out) return NULL;
    const unsigned char *p = (const unsigned char *)s;
    size_t o = 0;
    while (*p) {
        unsigned char c = *p;
        if (c < 0x80) {
            out[o++] = (char)tolower(c);
            p++;
            continue;
        }
        if (c == 0xd0 && p[1] >= 0x80 && p[1] <= 0xbf) {
            unsigned cp = 0x400u + (unsigned)(p[1] - 0x80);
            if (cp == 0x401u) cp = 0x451u;
            else if (cp >= 0x410u && cp <= 0x42fu) cp += 0x20;
            else if (cp >= 0x400u && cp <= 0x40fu) cp += 0x50;
            if (cp >= 0x80u) {
                out[o++] = (char)(0xc0u | (cp >> 6));
                out[o++] = (char)(0x80u | (cp & 0x3fu));
            } else {
                out[o++] = (char)cp;
            }
            p += 2;
            continue;
        }
        out[o++] = (char)c;
        p++;
    }
    out[o] = 0;
    return out;
}

static int find_add(FindCtx *cx, const char *rel, int isdir) {
    if (cx->nmatches >= FIND_MAX_MATCHES) {
        cx->hit_match_cap = 1;
        return 0;
    }
    size_t len = strlen(rel);
    char *s = malloc(len + 2);
    if (!s) return -1;
    memcpy(s, rel, len);
    if (isdir) s[len++] = '/';
    s[len] = 0;
    if (cx->nmatches == cx->capmatches) {
        int nc = cx->capmatches ? cx->capmatches * 2 : 32;
        char **na = realloc(cx->matches, sizeof(char *) * (size_t)nc);
        if (!na) { free(s); return -1; }
        cx->matches = na;
        cx->capmatches = nc;
    }
    cx->matches[cx->nmatches++] = s;
    return 0;
}

static int skip_pseudo_top(const char *root, int depth, const char *name) {
    if (depth != 0 || strcmp(root, "/") != 0) return 0;
    return !strcmp(name, "proc") || !strcmp(name, "sys") ||
           !strcmp(name, "dev") || !strcmp(name, "run");
}

static void find_walk(FindCtx *cx, const char *abs, const char *rel, int depth) {
    if (cx->hit_match_cap || cx->hit_visit_cap) return;
    KlDirList list;
    if (kl_dir_list(abs, NULL, 0, &list, NULL, 0) != 0) {
        cx->skipped++;
        return;
    }
    for (size_t li = 0; li < list.count; li++) {
        const char *name = list.names[li];
        if (cx->hit_match_cap || cx->hit_visit_cap) break;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        if (skip_pseudo_top(cx->root, depth, name)) continue;
        if (cx->visited >= FIND_MAX_VISITED) {
            cx->hit_visit_cap = 1;
            break;
        }
        cx->visited++;
        char child_abs[PATH_MAX];
        int alen;
        if (abs[0] == '/' && abs[1] == 0)
            alen = snprintf(child_abs, sizeof child_abs, "/%s", name);
        else
            alen = snprintf(child_abs, sizeof child_abs, "%s/%s", abs, name);
        if (alen < 0 || alen >= (int)sizeof child_abs) continue;
        if (sens_match_in(cx->roots, cx->nroots, child_abs)) continue;
        char *child_rel = NULL;
        if (!rel || !*rel) {
            child_rel = strdup(name);
        } else {
            size_t rl = strlen(rel), nl = strlen(name);
            child_rel = malloc(rl + 1 + nl + 1);
            if (child_rel) {
                memcpy(child_rel, rel, rl);
                child_rel[rl] = '/';
                memcpy(child_rel + rl + 1, name, nl + 1);
            }
        }
        if (!child_rel) continue;
        KlFileInfo fi;
        if (kl_file_info(child_abs, &fi) != 0) { free(child_rel); continue; }
        int isdir = fi.directory_nofollow;
        char *folded = fold_utf8_dup(child_rel);
        if (folded && strstr(folded, cx->query_folded)) {
            int rc = find_add(cx, child_rel, isdir);
            if (rc != 0) { free(folded); free(child_rel); break; }
            if (cx->hit_match_cap) { free(folded); free(child_rel); break; }
        }
        free(folded);
        if (isdir && depth + 1 < FIND_MAX_DEPTH)
            find_walk(cx, child_abs, child_rel, depth + 1);
        free(child_rel);
    }
    kl_dir_list_free(&list);
}

static int out_add(char **buf, size_t *len, size_t *cap, const char *s) {
    size_t n = strlen(s);
    if (*len + n + 1 > *cap) {
        size_t nc = *cap ? *cap : 1024;
        while (nc < *len + n + 1) nc *= 2;
        char *np = realloc(*buf, nc);
        if (!np) return -1;
        *buf = np;
        *cap = nc;
    }
    memcpy(*buf + *len, s, n);
    *len += n;
    (*buf)[*len] = 0;
    return 0;
}

static int cmp_path(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

int agent_find_files(const char *path, const char *query, int limit,
                     char **out) {
    if (out) *out = NULL;
    if (!out) return -1;
    if (!path || !*path) path = ".";
    if (!query || !*query) {
        *out = strdup("ERROR: find_files needs a non-empty \"query\".");
        return -1;
    }
    if (limit <= 0) limit = 20;
    if (limit > 200) limit = 200;
    KlFileInfo fi;
    if (kl_file_info(path, &fi) != 0) {
        int e = errno;
        *out = kl_asprintf("ERROR: cannot open directory %s: %s", path,
                           strerror(e));
        return -1;
    }
    if (!fi.directory) {
        *out = kl_asprintf("ERROR: %s is not a directory", path);
        return -1;
    }
    char absroot[PATH_MAX];
    if (sens_abs_norm(path, absroot, sizeof absroot) != 0) {
        if (snprintf(absroot, sizeof absroot, "%s", path) >=
            (int)sizeof absroot) {
            *out = strdup("ERROR: path too long");
            return -1;
        }
    }
    FindCtx cx;
    memset(&cx, 0, sizeof cx);
    sens_collect(cx.roots, &cx.nroots);
    if (sens_match_in(cx.roots, cx.nroots, absroot)) {
        *out = kl_asprintf("ERROR: %s is part of a protected personal data "
                           "store; use the memory/person tools.", path);
        return -1;
    }
    cx.root = absroot;
    cx.query_folded = fold_utf8_dup(query);
    if (!cx.query_folded) {
        *out = strdup("ERROR: out of memory");
        return -1;
    }
    find_walk(&cx, absroot, "", 0);
    if (cx.nmatches > 1)
        qsort(cx.matches, (size_t)cx.nmatches, sizeof(char *), cmp_path);

    char *buf = NULL;
    size_t blen = 0, bcap = 0;
    char line[PATH_MAX + 512];
    if (cx.nmatches == 0)
        snprintf(line, sizeof line, "No paths matching \"%s\" under %s.",
                 query, path);
    else
        snprintf(line, sizeof line, "find: %d matches for \"%s\" under %s",
                 cx.nmatches, query, path);
    out_add(&buf, &blen, &bcap, line);
    out_add(&buf, &blen, &bcap, "\n");

    int shown = cx.nmatches < limit ? cx.nmatches : limit;
    int cut = 0;
    for (int i = 0; i < shown; i++) {
        size_t ml = strlen(cx.matches[i]);
        if (blen + ml + 2 > FIND_MAX_OUT) {
            cut = 1;
            break;
        }
        out_add(&buf, &blen, &bcap, cx.matches[i]);
        out_add(&buf, &blen, &bcap, "\n");
    }
    if (cut || shown < cx.nmatches || cx.hit_match_cap)
        out_add(&buf, &blen, &bcap, "[truncated]\n");
    if (cx.hit_visit_cap) {
        snprintf(line, sizeof line, "[search stopped after %ld entries]\n",
                 cx.visited);
        out_add(&buf, &blen, &bcap, line);
    }
    if (cx.skipped > 0) {
        snprintf(line, sizeof line, "[skipped %ld unreadable directories]\n",
                 cx.skipped);
        out_add(&buf, &blen, &bcap, line);
    }
    for (int i = 0; i < cx.nmatches; i++) free(cx.matches[i]);
    free(cx.matches);
    free(cx.query_folded);
    if (!buf) {
        *out = strdup("ERROR: out of memory");
        return -1;
    }
    while (blen && buf[blen - 1] == '\n') buf[--blen] = 0;
    *out = buf;
    return 0;
}

// ---- recursive text search ------------------------------------------------

#define GREP_MAX_FILE     (1024 * 1024)
#define GREP_MAX_MATCHES  2000
#define GREP_MAX_LINE_OUT 240

typedef struct {
    char *path;
    int line;
    char *text;
} GrepMatch;

typedef struct {
    const char *root;
    const char *query;
    char *query_folded;
    GrepMatch *matches;
    int nmatches, capmatches;
    long visited, skipped;
    int hit_match_cap, hit_visit_cap;
    AgentSensRoot roots[SENS_MAX_ROOTS];
    int nroots;
} GrepCtx;

static int grep_append(GrepCtx *g, const char *rel, int lineno,
                       const char *text) {
    if (g->nmatches >= GREP_MAX_MATCHES) {
        g->hit_match_cap = 1;
        return 0;
    }
    char *path = strdup(rel), *copy = strdup(text);
    if (!path || !copy) {
        free(path);
        free(copy);
        return -1;
    }
    if (g->nmatches == g->capmatches) {
        int nc = g->capmatches ? g->capmatches * 2 : 32;
        GrepMatch *na = realloc(g->matches, (size_t)nc * sizeof *na);
        if (!na) {
            free(path);
            free(copy);
            return -1;
        }
        g->matches = na;
        g->capmatches = nc;
    }
    g->matches[g->nmatches].path = path;
    g->matches[g->nmatches].line = lineno;
    g->matches[g->nmatches].text = copy;
    g->nmatches++;
    return 0;
}

// Return a heap copy of line trimmed, sanitized and capped for display.
static char *clean_line(const char *p, size_t len) {
    while (len && (p[0] == ' ' || p[0] == '\t')) { p++; len--; }
    while (len && (p[len - 1] == ' ' || p[len - 1] == '\t' ||
                   p[len - 1] == '\r'))
        len--;
    int cut = 0;
    if (len > GREP_MAX_LINE_OUT) {
        len = GREP_MAX_LINE_OUT;
        while (len > 0 && ((unsigned char)p[len] & 0xc0) == 0x80) len--;
        cut = 1;
    }
    char *s = malloc(len + (cut ? 4 : 1));
    if (!s) return NULL;
    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c == '\t') c = ' ';
        else if (c < 0x20 || c == 0x7f) c = ' ';
        s[o++] = (char)c;
    }
    if (cut) {
        s[o++] = '.';
        s[o++] = '.';
        s[o++] = '.';
    }
    s[o] = 0;
    return s;
}

static void grep_file(GrepCtx *g, const char *abs, const char *rel) {
    char *buf = NULL;
    size_t size = 0;
    char rerr[128] = "";
    if (kl_file_read_all(abs, GREP_MAX_FILE, 0, &buf, &size,
                         rerr, sizeof rerr) != 0)
        return;
    if (size == 0 || memchr(buf, 0, size)) { free(buf); return; }
    int lineno = 0;
    char *p = buf;
    char *end = buf + size;
    while (p < end) {
        char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
        lineno++;
        char *line = malloc(ll + 1);
        if (!line) break;
        memcpy(line, p, ll);
        line[ll] = 0;
        char *fold = fold_utf8_dup(line);
        if (fold && strstr(fold, g->query_folded)) {
            char *clean = clean_line(p, ll);
            int rc = clean ? grep_append(g, rel, lineno, clean) : -1;
            free(clean);
            if (rc != 0 || g->hit_match_cap) {
                free(fold);
                free(line);
                break;
            }
        }
        free(fold);
        free(line);
        if (!nl) break;
        p = nl + 1;
    }
    free(buf);
}

static void grep_walk(GrepCtx *g, const char *abs, const char *rel, int depth) {
    if (g->hit_match_cap || g->hit_visit_cap) return;
    KlDirList list;
    if (kl_dir_list(abs, NULL, 0, &list, NULL, 0) != 0) {
        g->skipped++;
        return;
    }
    for (size_t li = 0; li < list.count; li++) {
        const char *name = list.names[li];
        if (g->hit_match_cap || g->hit_visit_cap) break;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        if (skip_pseudo_top(g->root, depth, name)) continue;
        if (!strcmp(name, ".git")) continue;
        if (g->visited >= FIND_MAX_VISITED) {
            g->hit_visit_cap = 1;
            break;
        }
        g->visited++;
        char child_abs[PATH_MAX];
        int alen;
        if (abs[0] == '/' && abs[1] == 0)
            alen = snprintf(child_abs, sizeof child_abs, "/%s", name);
        else
            alen = snprintf(child_abs, sizeof child_abs, "%s/%s", abs, name);
        if (alen < 0 || alen >= (int)sizeof child_abs) continue;
        if (sens_match_in(g->roots, g->nroots, child_abs)) continue;
        char *child_rel = NULL;
        if (!rel || !*rel) {
            child_rel = strdup(name);
        } else {
            size_t rl = strlen(rel), nl = strlen(name);
            child_rel = malloc(rl + 1 + nl + 1);
            if (child_rel) {
                memcpy(child_rel, rel, rl);
                child_rel[rl] = '/';
                memcpy(child_rel + rl + 1, name, nl + 1);
            }
        }
        if (!child_rel) continue;
        KlFileInfo fi;
        if (kl_file_info(child_abs, &fi) != 0) { free(child_rel); continue; }
        if (fi.directory_nofollow) {
            if (depth + 1 < FIND_MAX_DEPTH)
                grep_walk(g, child_abs, child_rel, depth + 1);
        } else if (fi.regular_nofollow && fi.size > 0 &&
                   fi.size <= GREP_MAX_FILE) {
            grep_file(g, child_abs, child_rel);
        }
        free(child_rel);
    }
    kl_dir_list_free(&list);
}

static int cmp_grep(const void *a, const void *b) {
    const GrepMatch *x = a, *y = b;
    int c = strcmp(x->path, y->path);
    if (c) return c;
    if (x->line != y->line) return x->line < y->line ? -1 : 1;
    return 0;
}

int agent_search_text(const char *path, const char *query, int limit,
                      char **out) {
    if (out) *out = NULL;
    if (!out) return -1;
    if (!path || !*path) path = ".";
    if (!query || !*query) {
        *out = strdup("ERROR: search_text needs a non-empty \"query\".");
        return -1;
    }
    if (limit <= 0) limit = 20;
    if (limit > 200) limit = 200;
    KlFileInfo fi;
    if (kl_file_info(path, &fi) != 0) {
        int e = errno;
        *out = kl_asprintf("ERROR: cannot open directory %s: %s", path,
                           strerror(e));
        return -1;
    }
    if (!fi.directory) {
        *out = kl_asprintf("ERROR: %s is not a directory", path);
        return -1;
    }
    char absroot[PATH_MAX];
    if (sens_abs_norm(path, absroot, sizeof absroot) != 0) {
        if (snprintf(absroot, sizeof absroot, "%s", path) >=
            (int)sizeof absroot) {
            *out = strdup("ERROR: path too long");
            return -1;
        }
    }
    GrepCtx g;
    memset(&g, 0, sizeof g);
    sens_collect(g.roots, &g.nroots);
    if (sens_match_in(g.roots, g.nroots, absroot)) {
        *out = kl_asprintf("ERROR: %s is part of a protected personal data "
                           "store; use the memory/person tools.", path);
        return -1;
    }
    g.root = absroot;
    g.query = query;
    g.query_folded = fold_utf8_dup(query);
    if (!g.query_folded) {
        *out = strdup("ERROR: out of memory");
        return -1;
    }
    grep_walk(&g, absroot, "", 0);
    if (g.nmatches > 1)
        qsort(g.matches, (size_t)g.nmatches, sizeof *g.matches, cmp_grep);

    char *buf = NULL;
    size_t blen = 0, bcap = 0;
    char line[PATH_MAX + 512];
    if (g.nmatches == 0)
        snprintf(line, sizeof line, "No text matching \"%s\" under %s.",
                 query, path);
    else
        snprintf(line, sizeof line, "search: %d matches for \"%s\" under %s",
                 g.nmatches, query, path);
    out_add(&buf, &blen, &bcap, line);
    out_add(&buf, &blen, &bcap, "\n");

    int shown = g.nmatches < limit ? g.nmatches : limit;
    int cut = 0;
    for (int i = 0; i < shown; i++) {
        int need = snprintf(NULL, 0, "%s:%d: %s\n", g.matches[i].path,
                            g.matches[i].line, g.matches[i].text);
        if (need < 0 || blen + (size_t)need + 1 > FIND_MAX_OUT) {
            cut = 1;
            break;
        }
        char *ml = malloc((size_t)need + 1);
        if (!ml) { cut = 1; break; }
        snprintf(ml, (size_t)need + 1, "%s:%d: %s\n", g.matches[i].path,
                 g.matches[i].line, g.matches[i].text);
        out_add(&buf, &blen, &bcap, ml);
        free(ml);
    }
    if (cut || shown < g.nmatches || g.hit_match_cap)
        out_add(&buf, &blen, &bcap, "[truncated]\n");
    if (g.hit_visit_cap) {
        snprintf(line, sizeof line, "[search stopped after %ld entries]\n",
                 g.visited);
        out_add(&buf, &blen, &bcap, line);
    }
    if (g.skipped > 0) {
        snprintf(line, sizeof line, "[skipped %ld unreadable directories]\n",
                 g.skipped);
        out_add(&buf, &blen, &bcap, line);
    }
    for (int i = 0; i < g.nmatches; i++) {
        free(g.matches[i].path);
        free(g.matches[i].text);
    }
    free(g.matches);
    free(g.query_folded);
    if (!buf) {
        *out = strdup("ERROR: out of memory");
        return -1;
    }
    while (blen && buf[blen - 1] == '\n') buf[--blen] = 0;
    *out = buf;
    return 0;
}
