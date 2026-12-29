// agent_graph.c — durable local knowledge graph with provenance.
#include "kl_crypto.h"
#include "kl_platform.h"
#include "kl_json.h"
#include "kl_util.h"
#include "agent_graph.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define GRAPH_MAX_RECORDS 8000
#define GRAPH_MAX_FILE    (8u * 1024u * 1024u)
#define GRAPH_NOTE_MAX    1024
#define GRAPH_NAME_MAX    256
#define GRAPH_CONF_DEFAULT 1.0

typedef struct {
    int edge;
    char *id;        // node id (empty for edges)
    char *type;      // node type
    char *name;      // node display name
    char *from;      // edge endpoints (node ids)
    char *rel;
    char *to;
    char *source;
    char *note;
    double confidence;
    long long ts;
} GRec;

typedef struct {
    GRec *v;
    int n, cap;
} Graph;

static int g_err(char **err, const char *fmt, ...) {
    if (!err) return -1;
    va_list ap;
    va_start(ap, fmt);
    *err = kl_vasprintf(fmt, ap);
    va_end(ap);
    return -1;
}

static void grec_free(GRec *r) {
    free(r->id); free(r->type); free(r->name);
    free(r->from); free(r->rel); free(r->to);
    free(r->source); free(r->note);
    memset(r, 0, sizeof *r);
}

static void graph_free(Graph *g) {
    for (int i = 0; i < g->n; i++) grec_free(&g->v[i]);
    free(g->v);
    memset(g, 0, sizeof *g);
}

static int graph_reserve(Graph *g, int want) {
    if (want <= g->cap) return 0;
    int cap = g->cap ? g->cap * 2 : 32;
    while (cap < want) cap *= 2;
    GRec *nv = realloc(g->v, sizeof *nv * (size_t)cap);
    if (!nv) return -1;
    g->v = nv;
    g->cap = cap;
    return 0;
}

static char *fold_dup(const char *in) {
    if (!in) return strdup("");
    size_t n = strlen(in);
    char *s = malloc(n + 1);
    if (!s) return NULL;
    size_t j = 0;
    for (size_t i = 0; i < n;) {
        unsigned char c = (unsigned char)in[i];
        if (c >= 'A' && c <= 'Z') { s[j++] = (char)(c - 'A' + 'a'); i++; }
        else if (c == 0xD0 && i + 1 < n) {
            unsigned char d = (unsigned char)in[i + 1];
            if (d >= 0x90 && d <= 0x9F) { s[j++] = (char)0xD0; s[j++] = (char)(0xB0 + d - 0x90); i += 2; }
            else if (d == 0x81) { s[j++] = (char)0xD1; s[j++] = (char)0x91; i += 2; }
            else if (d >= 0xA0 && d <= 0xAF) { s[j++] = (char)0xD1; s[j++] = (char)(0x80 + d - 0xA0); i += 2; }
            else { s[j++] = (char)c; s[j++] = (char)d; i += 2; }
        } else { s[j++] = (char)c; i++; }
    }
    s[j] = 0;
    return s;
}

static void trim_copy(const char *in, char *out, size_t cap) {
    if (!cap) return;
    if (!in) { out[0] = 0; return; }
    while (*in && isspace((unsigned char)*in)) in++;
    size_t n = strlen(in);
    while (n > 0 && isspace((unsigned char)in[n - 1])) n--;
    if (n >= cap) n = cap - 1;
    memcpy(out, in, n);
    out[n] = 0;
}

static char *trim_dup(const char *in) {
    char buf[GRAPH_NOTE_MAX + GRAPH_NAME_MAX + 64];
    if (!in) return strdup("");
    size_t n = strlen(in);
    if (n >= sizeof buf) n = sizeof buf - 1;
    while (n > 0 && isspace((unsigned char)in[n - 1])) n--;
    char *copy = malloc(n + 1);
    if (!copy) return NULL;
    memcpy(copy, in, n);
    copy[n] = 0;
    char *p = copy;
    while (*p && isspace((unsigned char)*p)) p++;
    if (p != copy) memmove(copy, p, strlen(p) + 1);
    return copy;
}

static const char *const g_types[] = {
    "person", "device", "room", "place", "event", "task", "thing",
    "fact", "source"
};

static int type_valid(const char *t) {
    for (size_t i = 0; i < sizeof g_types / sizeof g_types[0]; i++)
        if (!strcmp(g_types[i], t)) return 1;
    return 0;
}

static const char *type_norm(const char *in) {
    static char buf[32];
    if (!in || !*in) return "";
    size_t j = 0;
    for (const char *p = in; *p && j + 1 < sizeof buf; p++)
        buf[j++] = (char)tolower((unsigned char)*p);
    buf[j] = 0;
    return type_valid(buf) ? buf : "thing";
}

// Build an id component: fold case, collapse whitespace to '_' and keep
// printable UTF-8 bytes. Delimiters used by the graph (':' '|' '@') are
// replaced so ids stay unambiguous.
static int slug_dup(const char *name, char *out, size_t cap) {
    char *f = fold_dup(name ? name : "");
    if (!f) return -1;
    size_t j = 0;
    int last_us = 0;
    for (size_t i = 0; f[i] && j + 1 < cap; i++) {
        unsigned char c = (unsigned char)f[i];
        if (c < 0x20 || c == 0x7f || c == ':' || c == '|' || c == '@') continue;
        if (isspace(c) || c == '/' || c == '\\') {
            if (!last_us && j) { out[j++] = '_'; last_us = 1; }
            continue;
        }
        out[j++] = (char)c;
        last_us = 0;
    }
    while (j > 0 && out[j - 1] == '_') j--;
    out[j] = 0;
    if (!j) snprintf(out, cap, "unnamed");
    free(f);
    return 0;
}

static int known_id_type(const char *s, char *type, size_t tcap,
                         const char **rest) {
    if (!s) return 0;
    const char *c = strchr(s, ':');
    if (!c || c == s) return 0;
    size_t tl = (size_t)(c - s);
    if (tl >= tcap) return 0;
    char t[32];
    if (tl >= sizeof t) return 0;
    memcpy(t, s, tl);
    t[tl] = 0;
    for (char *p = t; *p; p++) *p = (char)tolower((unsigned char)*p);
    if (!type_valid(t)) return 0;
    snprintf(type, tcap, "%s", t);
    if (rest) *rest = c + 1;
    return 1;
}

static char *graph_dir_dup(void) {
    const char *env = getenv("KEPLER_MEMORY_DIR");
    if (env && *env) return strdup(env);
    const char *xdg = getenv("XDG_DATA_HOME");
    if (xdg && *xdg) {
        size_t n = strlen(xdg) + 32;
        char *p = malloc(n);
        if (p) snprintf(p, n, "%s/kepler/memory", xdg);
        return p;
    }
    const char *home = getenv("HOME");
    if (home && *home) {
        size_t n = strlen(home) + 40;
        char *p = malloc(n);
        if (p) snprintf(p, n, "%s/.local/share/kepler/memory", home);
        return p;
    }
    return NULL;
}

static char *graph_path_dup(char **err) {
    char *dir = graph_dir_dup();
    if (!dir) {
        g_err(err, "ERROR: cannot locate memory directory (set HOME, "
                   "XDG_DATA_HOME or KEPLER_MEMORY_DIR).");
        return NULL;
    }
    size_t n = strlen(dir) + 32;
    char *p = malloc(n);
    if (!p) { free(dir); g_err(err, "ERROR: out of memory."); return NULL; }
    snprintf(p, n, "%s/knowledge-graph.jsonl", dir);
    free(dir);
    return p;
}

static char *jmem(KlJsonCur obj, const char *key) {
    KlJsonCur v;
    if (!kl_json_member(obj, key, &v)) return NULL;
    return kl_json_str(&v);
}

static int graph_load(Graph *g, char **err) {
    memset(g, 0, sizeof *g);
    char *path = graph_path_dup(err);
    if (!path) return -1;
    unsigned long long sz = 0;
    if (kl_file_size(path, &sz) == 0 &&
        sz > KL_ATREST_FILE_MAX(GRAPH_MAX_FILE)) {
        free(path);
        return g_err(err, "ERROR: knowledge graph file is too large.");
    }
    char *buf = NULL;
    size_t blen = 0;
    char rerr[200] = "";
    int rrc = kl_atrest_read_file(path, GRAPH_MAX_FILE, 1, &buf, &blen,
                                  rerr, sizeof rerr);
    free(path);
    if (rrc == -2) return 0;
    if (rrc != 0) {
        if (strstr(rerr, "too large"))
            return g_err(err, "ERROR: knowledge graph file is too large.");
        return g_err(err, "ERROR: cannot read knowledge graph: %s",
                     rerr[0] ? rerr : "read failed");
    }
    size_t bpos = 0;
    while (bpos < blen) {
        size_t lstart = bpos;
        while (bpos < blen && buf[bpos] != '\n') bpos++;
        size_t got = bpos - lstart;
        if (bpos < blen) bpos++;
        char *line = buf + lstart;
        while (got > 0 && (line[got - 1] == '\n' || line[got - 1] == '\r'))
            line[--got] = 0;
        if (!got) continue;
        KlJsonCur obj = { line, line + got };
        char *rec = jmem(obj, "rec");
        if (!rec) continue;
        if (g->n >= GRAPH_MAX_RECORDS) { free(rec); break; }
        GRec r;
        memset(&r, 0, sizeof r);
        r.confidence = GRAPH_CONF_DEFAULT;
        int ok = 0;
        if (!strcmp(rec, "node")) {
            r.id = jmem(obj, "id");
            r.type = jmem(obj, "type");
            r.name = jmem(obj, "name");
            r.source = jmem(obj, "source");
            r.note = jmem(obj, "note");
            ok = r.id && *r.id && r.type && r.name;
        } else if (!strcmp(rec, "edge")) {
            r.edge = 1;
            r.from = jmem(obj, "from");
            r.rel = jmem(obj, "rel");
            r.to = jmem(obj, "to");
            r.source = jmem(obj, "source");
            r.note = jmem(obj, "note");
            ok = r.from && *r.from && r.rel && *r.rel && r.to && *r.to;
        }
        free(rec);
        if (!ok) { grec_free(&r); continue; }
        if (!r.id) r.id = strdup("");
        if (!r.type) r.type = strdup("");
        if (!r.name) r.name = strdup("");
        if (!r.from) r.from = strdup("");
        if (!r.rel) r.rel = strdup("");
        if (!r.to) r.to = strdup("");
        if (!r.source) r.source = strdup("");
        if (!r.note) r.note = strdup("");
        KlJsonCur v;
        if (kl_json_member(obj, "confidence", &v)) {
            double d = kl_json_double(v);
            if (d >= 0.0 && d <= 1.0) r.confidence = d;
        }
        if (kl_json_member(obj, "ts", &v)) {
            long long ts = kl_json_ll(v);
            if (ts > 0) r.ts = ts;
        }
        if (graph_reserve(g, g->n + 1) != 0) {
            grec_free(&r);
            break;
        }
        g->v[g->n++] = r;
    }
    free(buf);
    return 0;
}

static int graph_save(const Graph *g, char **err) {
    char *path = graph_path_dup(err);
    if (!path) return -1;
    char *slash = strrchr(path, '/');
    if (slash && slash != path) {
        char dir[PATH_MAX];
        size_t n = (size_t)(slash - path);
        if (n >= sizeof dir) { free(path); return g_err(err, "ERROR: path too long."); }
        memcpy(dir, path, n);
        dir[n] = 0;
        char derr[128] = "";
        if (kl_dir_create_p(dir, 0700, derr, sizeof derr) != 0) {
            free(path);
            return g_err(err, "ERROR: cannot create memory directory: %s", derr);
        }
    }
    KlBuf b = {0};
    int bad = 0;
    for (int i = 0; i < g->n && !bad; i++) {
        const GRec *r = &g->v[i];
        if (!r->edge) {
            bad |= kl_buf_s(&b, "{\"rec\":\"node\",\"id\":");
            bad |= kl_json_quote(&b, r->id);
            bad |= kl_buf_s(&b, ",\"type\":");
            bad |= kl_json_quote(&b, r->type);
            bad |= kl_buf_s(&b, ",\"name\":");
            bad |= kl_json_quote(&b, r->name);
            bad |= kl_buf_s(&b, ",\"source\":");
            bad |= kl_json_quote(&b, r->source);
            bad |= kl_buf_s(&b, ",\"note\":");
            bad |= kl_json_quote(&b, r->note);
            bad |= kl_buf_addf(&b, ",\"confidence\":%.3f,\"ts\":%lld}\n",
                               r->confidence, r->ts);
        } else {
            bad |= kl_buf_s(&b, "{\"rec\":\"edge\",\"from\":");
            bad |= kl_json_quote(&b, r->from);
            bad |= kl_buf_s(&b, ",\"rel\":");
            bad |= kl_json_quote(&b, r->rel);
            bad |= kl_buf_s(&b, ",\"to\":");
            bad |= kl_json_quote(&b, r->to);
            bad |= kl_buf_s(&b, ",\"source\":");
            bad |= kl_json_quote(&b, r->source);
            bad |= kl_buf_s(&b, ",\"note\":");
            bad |= kl_json_quote(&b, r->note);
            bad |= kl_buf_addf(&b, ",\"confidence\":%.3f,\"ts\":%lld}\n",
                               r->confidence, r->ts);
        }
    }
    if (bad) {
        kl_buf_free(&b);
        free(path);
        return g_err(err, "ERROR: out of memory.");
    }
    char werr[160] = "";
    int rc = kl_atrest_write_file(path, b.p ? b.p : "", b.n, 0600, 0,
                                  werr, sizeof werr);
    kl_buf_free(&b);
    free(path);
    if (rc != 0)
        return g_err(err, "ERROR: cannot write knowledge graph: %s",
                     werr[0] ? werr : "write failed");
    return 0;
}

int agent_graph_convert_atrest(int encrypt, int *changed, char **err) {
    if (changed) *changed = 0;
    char *path = graph_path_dup(err);
    if (!path) return -1;
    char cerr[256] = "";
    int c = 0;
    int rc = kl_atrest_convert_file(path, encrypt, GRAPH_MAX_FILE, &c, cerr,
                                    sizeof cerr);
    free(path);
    if (rc != 0) {
        return g_err(err, "ERROR: %s", cerr[0] ? cerr
                                               : "cannot convert knowledge graph.");
    }
    if (changed) *changed = c;
    return 0;
}

static int find_node(const Graph *g, const char *id) {
    if (!id) return -1;
    for (int i = 0; i < g->n; i++)
        if (!g->v[i].edge && !strcmp(g->v[i].id, id)) return i;
    return -1;
}

static int find_node_by_name(const Graph *g, const char *name, const char *type) {
    char *f = fold_dup(name ? name : "");
    if (!f) return -1;
    int found = -1;
    for (int i = 0; i < g->n; i++) {
        const GRec *r = &g->v[i];
        if (r->edge) continue;
        if (type && *type && strcmp(r->type, type) != 0) continue;
        char *fn = fold_dup(r->name);
        int eq = fn && !strcmp(fn, f);
        free(fn);
        if (eq) { found = i; break; }
    }
    free(f);
    return found;
}

static int node_add_or_update(Graph *g, const char *type, const char *name,
                              const char *source, const char *note,
                              double confidence, long long ts, int *changed) {
    char idname[GRAPH_NAME_MAX];
    if (slug_dup(name, idname, sizeof idname) != 0) return -1;
    char id[GRAPH_NAME_MAX + 40];
    snprintf(id, sizeof id, "%s:%s", type, idname);
    int idx = find_node(g, id);
    if (idx >= 0) {
        GRec *r = &g->v[idx];
        int diff = 0;
        if (strcmp(r->name, name)) {
            free(r->name);
            r->name = strdup(name);
            diff = 1;
        }
        if (source && strcmp(r->source, source)) {
            free(r->source);
            r->source = strdup(source);
            diff = 1;
        }
        if (note && strcmp(r->note, note)) {
            free(r->note);
            r->note = strdup(note);
            diff = 1;
        }
        if (confidence != r->confidence) { r->confidence = confidence; diff = 1; }
        if (diff) {
            r->ts = ts;
            if (changed) *changed = 1;
        }
        return idx;
    }
    if (graph_reserve(g, g->n + 1) != 0) return -1;
    GRec *r = &g->v[g->n];
    memset(r, 0, sizeof *r);
    r->id = strdup(id);
    r->type = strdup(type);
    r->name = strdup(name);
    r->source = strdup(source ? source : "");
    r->note = strdup(note ? note : "");
    r->confidence = confidence;
    r->ts = ts;
    if (!r->id || !r->type || !r->name || !r->source || !r->note) {
        grec_free(r);
        return -1;
    }
    if (changed) *changed = 1;
    return g->n++;
}

static int find_edge(const Graph *g, const char *from, const char *rel,
                     const char *to) {
    for (int i = 0; i < g->n; i++) {
        const GRec *r = &g->v[i];
        if (r->edge && !strcmp(r->from, from) && !strcmp(r->rel, rel) &&
            !strcmp(r->to, to))
            return i;
    }
    return -1;
}

static int edge_add_or_update(Graph *g, const char *from, const char *rel,
                              const char *to, const char *source,
                              double confidence, const char *note,
                              long long ts, int *changed) {
    int idx = find_edge(g, from, rel, to);
    if (idx >= 0) {
        GRec *r = &g->v[idx];
        int diff = 0;
        if (source && strcmp(r->source, source)) {
            free(r->source);
            r->source = strdup(source);
            diff = 1;
        }
        if (note && strcmp(r->note, note)) {
            free(r->note);
            r->note = strdup(note);
            diff = 1;
        }
        if (confidence != r->confidence) { r->confidence = confidence; diff = 1; }
        if (diff) {
            r->ts = ts;
            if (changed) *changed = 1;
        }
        return 0;
    }
    if (graph_reserve(g, g->n + 1) != 0) return -1;
    GRec *r = &g->v[g->n];
    memset(r, 0, sizeof *r);
    r->edge = 1;
    r->from = strdup(from);
    r->rel = strdup(rel);
    r->to = strdup(to);
    r->source = strdup(source ? source : "");
    r->note = strdup(note ? note : "");
    r->confidence = confidence;
    r->ts = ts;
    if (!r->from || !r->rel || !r->to || !r->source || !r->note) {
        grec_free(r);
        return -1;
    }
    if (changed) *changed = 1;
    g->n++;
    return 0;
}

// Resolve a user-supplied entity reference to an existing node or create it.
static int resolve_entity(Graph *g, const char *in, const char *type_hint,
                          const char *source, double confidence, long long ts,
                          int create, int *changed, char **id_out, char **err) {
    char *trimmed = trim_dup(in ? in : "");
    if (!trimmed) return g_err(err, "ERROR: out of memory.");
    if (!*trimmed) { free(trimmed); return g_err(err, "ERROR: entity name is empty."); }
    char tbuf[32] = "";
    const char *rest = NULL;
    int is_id = known_id_type(trimmed, tbuf, sizeof tbuf, &rest);
    char id[GRAPH_NAME_MAX + 40];
    if (is_id) {
        char slug[GRAPH_NAME_MAX];
        if (slug_dup(rest, slug, sizeof slug) != 0) {
            free(trimmed);
            return g_err(err, "ERROR: out of memory.");
        }
        snprintf(id, sizeof id, "%s:%s", tbuf, slug);
        int idx = find_node(g, id);
        if (idx < 0 && create) {
            int ni = node_add_or_update(g, tbuf, rest, source, "", confidence,
                                        ts, changed);
            if (ni < 0) { free(trimmed); return g_err(err, "ERROR: out of memory."); }
        }
    } else {
        const char *t = type_hint && *type_hint ? type_norm(type_hint) : NULL;
        int idx = find_node_by_name(g, trimmed, t);
        if (idx >= 0) {
            snprintf(id, sizeof id, "%s", g->v[idx].id);
        } else if (!create) {
            id[0] = 0;
        } else {
            const char *use = t ? t : "thing";
            if (node_add_or_update(g, use, trimmed, source, "", confidence, ts,
                                   changed) < 0) {
                free(trimmed);
                return g_err(err, "ERROR: out of memory.");
            }
            char slug[GRAPH_NAME_MAX];
            slug_dup(trimmed, slug, sizeof slug);
            snprintf(id, sizeof id, "%s:%s", use, slug);
        }
    }
    free(trimmed);
    if (!*id) { if (id_out) *id_out = strdup(""); return 0; }
    if (id_out) {
        *id_out = strdup(id);
        if (!*id_out) return g_err(err, "ERROR: out of memory.");
    }
    return 0;
}

// Parse KEPLER_DEVICES / KEPLER_CAMERAS / KEPLER_VIDEO_SRC directly (same
// alias/kind/room/caps rules as the device registry) so the graph does not
// pull the full device/audio stack into every frontend.
typedef struct { char alias[64], kind[16], room[64], caps[96]; } GDev;

static void gdev_parse_entry(const char *s, size_t len, GDev *d, int legacy) {
    memset(d, 0, sizeof *d);
    if (len >= 1024) return;
    char line[1024];
    memcpy(line, s, len);
    line[len] = 0;
    if (legacy) {
        char *eq = strchr(line, '=');
        if (!eq) return;
        *eq++ = 0;
        trim_copy(line, d->alias, sizeof d->alias);
        snprintf(d->kind, sizeof d->kind, "camera");
        snprintf(d->caps, sizeof d->caps, "view,burst");
        return;
    }
    char *attr = strchr(line, '|');
    if (!attr) {
        // ';' only starts attributes for known keys.
        for (char *q = line; *q; q++) {
            if (*q != ';') continue;
            const char *p = q + 1;
            if (!strncmp(p, "kind=", 5) || !strncmp(p, "room=", 5) ||
                !strncmp(p, "zone=", 5) || !strncmp(p, "caps=", 5) ||
                !strncmp(p, "label=", 6) || !strncmp(p, "name=", 5)) {
                attr = q;
                break;
            }
        }
    }
    if (attr) *attr++ = 0;
    char room[64] = "", caps[96] = "", kindattr[16] = "";
    while (attr && *attr) {
        char *next = strchr(attr, '|');
        if (!next) {
            for (char *q = attr; *q; q++) {
                if (*q != ';') continue;
                const char *p = q + 1;
                if (!strncmp(p, "kind=", 5) || !strncmp(p, "room=", 5) ||
                    !strncmp(p, "zone=", 5) || !strncmp(p, "caps=", 5) ||
                    !strncmp(p, "label=", 6) || !strncmp(p, "name=", 5)) {
                    next = q;
                    break;
                }
            }
        }
        if (next) *next++ = 0;
        char *eq2 = strchr(attr, '=');
        if (eq2) {
            *eq2++ = 0;
            char key[24];
            trim_copy(attr, key, sizeof key);
            for (char *q = key; *q; q++) *q = (char)tolower((unsigned char)*q);
            if (!strcmp(key, "kind")) trim_copy(eq2, kindattr, sizeof kindattr);
            else if (!strcmp(key, "room") || !strcmp(key, "zone"))
                trim_copy(eq2, room, sizeof room);
            else if (!strcmp(key, "caps")) trim_copy(eq2, caps, sizeof caps);
        }
        attr = next;
    }
    char *eq = strchr(line, '=');
    if (!eq) return;
    *eq++ = 0;
    trim_copy(line, d->alias, sizeof d->alias);
    char src[512];
    trim_copy(eq, src, sizeof src);
    char kind[16] = "";
    char *colon = strchr(src, ':');
    if (colon && colon != src) {
        char tok[24];
        size_t tl = (size_t)(colon - src);
        if (tl < sizeof tok) {
            memcpy(tok, src, tl);
            tok[tl] = 0;
            for (char *q = tok; *q; q++) *q = (char)tolower((unsigned char)*q);
            if (!strcmp(tok, "camera") || !strcmp(tok, "cam")) snprintf(kind, sizeof kind, "camera");
            else if (!strcmp(tok, "mic") || !strcmp(tok, "microphone")) snprintf(kind, sizeof kind, "mic");
            else if (!strcmp(tok, "speaker")) snprintf(kind, sizeof kind, "speaker");
            else if (!strcmp(tok, "sensor")) snprintf(kind, sizeof kind, "sensor");
            else if (!strcmp(tok, "switch") || !strcmp(tok, "light")) snprintf(kind, sizeof kind, "switch");
        }
    }
    if (kindattr[0]) snprintf(kind, sizeof kind, "%s", kindattr);
    if (!kind[0]) snprintf(kind, sizeof kind, "camera");
    snprintf(d->kind, sizeof d->kind, "%s", kind);
    snprintf(d->room, sizeof d->room, "%s", room);
    if (caps[0]) snprintf(d->caps, sizeof d->caps, "%s", caps);
    else if (!strcmp(d->kind, "camera")) snprintf(d->caps, sizeof d->caps, "view,burst");
}

static int gdev_load(GDev *out, int max) {
    int n = 0;
    const char *spec = getenv("KEPLER_DEVICES");
    if (spec && *spec) {
        const char *p = spec;
        while (*p && n < max) {
            const char *e = p;
            while (*e && *e != '\n' && *e != '\r') e++;
            GDev d;
            gdev_parse_entry(p, (size_t)(e - p), &d, 0);
            if (d.alias[0]) out[n++] = d;
            p = *e ? e + 1 : e;
            while (*p == '\n' || *p == '\r') p++;
        }
        return n;
    }
    const char *cams = getenv("KEPLER_CAMERAS");
    if (cams && *cams) {
        const char *p = cams;
        while (*p && n < max) {
            const char *e = p;
            while (*e && *e != ',' && *e != ';' && *e != '\n' && *e != '\r') e++;
            GDev d;
            gdev_parse_entry(p, (size_t)(e - p), &d, 1);
            if (d.alias[0]) out[n++] = d;
            p = *e ? e + 1 : e;
        }
        return n;
    }
    memset(&out[0], 0, sizeof out[0]);
    snprintf(out[0].alias, sizeof out[0].alias, "default");
    snprintf(out[0].kind, sizeof out[0].kind, "camera");
    snprintf(out[0].caps, sizeof out[0].caps, "view,burst");
    return 1;
}

static int sync_devices_graph(Graph *g, int *changed) {
    GDev devs[64];
    int nd = gdev_load(devs, 64);
    long long now = (long long)time(NULL);
    for (int i = 0; i < nd; i++) {
        char note[128];
        if (devs[i].caps[0])
            snprintf(note, sizeof note, "kind=%s caps=%s", devs[i].kind, devs[i].caps);
        else
            snprintf(note, sizeof note, "kind=%s", devs[i].kind);
        if (node_add_or_update(g, "device", devs[i].alias, "registry", note,
                               1.0, now, changed) < 0)
            return -1;
        if (devs[i].room[0]) {
            if (node_add_or_update(g, "room", devs[i].room, "registry", "",
                                   1.0, now, changed) < 0)
                return -1;
            char did[GRAPH_NAME_MAX + 40], rid[GRAPH_NAME_MAX + 40];
            char slug[GRAPH_NAME_MAX];
            slug_dup(devs[i].alias, slug, sizeof slug);
            snprintf(did, sizeof did, "device:%s", slug);
            slug_dup(devs[i].room, slug, sizeof slug);
            snprintf(rid, sizeof rid, "room:%s", slug);
            if (edge_add_or_update(g, did, "in_room", rid, "registry", 1.0,
                                   "", now, changed) < 0)
                return -1;
        }
    }
    return 0;
}

int agent_graph_sync_devices(void) {
    char *err = NULL;
    Graph g;
    if (graph_load(&g, &err) != 0) { free(err); graph_free(&g); return -1; }
    int changed = 0;
    if (sync_devices_graph(&g, &changed) != 0) {
        graph_free(&g);
        return -1;
    }
    int rc = 0;
    if (changed && graph_save(&g, &err) != 0) rc = -1;
    free(err);
    graph_free(&g);
    return rc;
}

int agent_graph_link(const char *from, const char *to, const char *rel,
                     const char *from_type, const char *to_type,
                     const char *source, double confidence, const char *note,
                     char **out, char **err) {
    if (out) *out = NULL;
    if (err) *err = NULL;
    if (!from || !*from || !to || !*to)
        return g_err(err, "ERROR: graph_link needs non-empty \"from\" and \"to\".");
    char *rel_t = trim_dup(rel ? rel : "");
    if (!rel_t) return g_err(err, "ERROR: out of memory.");
    if (!*rel_t) {
        free(rel_t);
        return g_err(err, "ERROR: graph_link needs a relation name \"rel\".");
    }
    char rel_slug[GRAPH_NAME_MAX];
    if (slug_dup(rel_t, rel_slug, sizeof rel_slug) != 0) {
        free(rel_t);
        return g_err(err, "ERROR: out of memory.");
    }
    free(rel_t);
    char *src = trim_dup(source && *source ? source : "user");
    char *note_t = trim_dup(note ? note : "");
    if (!src || !note_t) {
        free(src); free(note_t);
        return g_err(err, "ERROR: out of memory.");
    }
    if (strlen(note_t) > GRAPH_NOTE_MAX) note_t[GRAPH_NOTE_MAX] = 0;
    if (confidence < 0.0) confidence = GRAPH_CONF_DEFAULT;
    if (confidence > 1.0) confidence = 1.0;

    Graph g;
    if (graph_load(&g, err) != 0) {
        free(src); free(note_t);
        return -1;
    }
    int changed = 0;
    if (sync_devices_graph(&g, &changed) != 0) {
        free(src); free(note_t);
        graph_free(&g);
        return g_err(err, "ERROR: out of memory.");
    }
    long long now = (long long)time(NULL);
    char *fid = NULL, *tid = NULL;
    if (resolve_entity(&g, from, from_type, src, confidence, now, 1, &changed,
                       &fid, err) != 0 ||
        resolve_entity(&g, to, to_type, src, confidence, now, 1, &changed,
                       &tid, err) != 0) {
        free(fid); free(tid); free(src); free(note_t); graph_free(&g);
        return -1;
    }
    if (edge_add_or_update(&g, fid, rel_slug, tid, src, confidence, note_t,
                           now, &changed) != 0) {
        free(fid); free(tid); free(src); free(note_t); graph_free(&g);
        return g_err(err, "ERROR: out of memory.");
    }
    int rc = 0;
    if (changed && graph_save(&g, err) != 0) rc = -1;
    if (rc == 0 && out) {
        *out = changed
            ? kl_asprintf("linked %s -%s-> %s (source=%s, conf=%.2f)",
                          fid, rel_slug, tid, src, confidence)
            : kl_asprintf("link %s -%s-> %s already exists (source=%s, conf=%.2f)",
                          fid, rel_slug, tid, src, confidence);
        if (!*out) rc = g_err(err, "ERROR: out of memory.");
    }
    free(fid); free(tid); free(src); free(note_t); graph_free(&g);
    return rc;
}

static int endpoint_matches(const Graph *g, const char *id, const char *arg) {
    if (!arg || !*arg) return 1;
    char *farg = fold_dup(arg);
    if (!farg) return 0;
    char *fid = fold_dup(id);
    if (!fid) { free(farg); return 0; }
    int ok = 0;
    if (!strcmp(farg, fid)) ok = 1;
    if (!ok) {
        int idx = find_node(g, id);
        if (idx >= 0) {
            char *fn = fold_dup(g->v[idx].name);
            if (fn && !strcmp(fn, farg)) ok = 1;
            free(fn);
        }
    }
    if (!ok) {
        const char *after = strchr(id, ':');
        if (after) {
            char *fs = fold_dup(after + 1);
            char *fsu = fold_dup(arg);
            if (fs && fsu) {
                for (char *p = fsu; *p; p++)
                    if (isspace((unsigned char)*p)) *p = '_';
                if (!strcmp(fs, fsu)) ok = 1;
            }
            free(fs); free(fsu);
        }
    }
    free(farg); free(fid);
    return ok;
}

int agent_graph_forget(const char *entity, const char *from, const char *to,
                       const char *rel, char **out, char **err) {
    if (out) *out = NULL;
    if (err) *err = NULL;
    int has_entity = entity && *entity;
    int has_filter = (from && *from) || (to && *to) || (rel && *rel);
    if (!has_entity && !has_filter)
        return g_err(err, "ERROR: graph forget needs an entity or an edge filter.");
    Graph g;
    if (graph_load(&g, err) != 0) return -1;
    char *rf = rel && *rel ? fold_dup(rel) : NULL;
    int removed_nodes = 0, removed_edges = 0;
    for (int i = 0; i < g.n; ) {
        GRec *r = &g.v[i];
        int drop = 0;
        if (has_entity) {
            if (r->edge)
                drop = endpoint_matches(&g, r->from, entity) ||
                       endpoint_matches(&g, r->to, entity);
            else
                drop = endpoint_matches(&g, r->id, entity);
        } else if (r->edge) {
            if (from && *from && !endpoint_matches(&g, r->from, from)) drop = 1;
            if (to && *to && !endpoint_matches(&g, r->to, to)) drop = 1;
            if (rf && strcmp(r->rel, rf)) drop = 1;
            if (!drop) drop = 1;
        }
        if (drop) {
            if (r->edge) removed_edges++; else removed_nodes++;
            grec_free(r);
            if (i + 1 < g.n)
                memmove(&g.v[i], &g.v[i + 1], sizeof g.v[0] * (size_t)(g.n - i - 1));
            g.n--;
        } else {
            i++;
        }
    }
    int rc = 0;
    if (removed_nodes || removed_edges) {
        if (graph_save(&g, err) != 0) rc = -1;
    }
    if (rc == 0 && out) {
        if (removed_nodes || removed_edges)
            *out = kl_asprintf("forgot %d graph %s and %d %s", removed_nodes,
                               removed_nodes == 1 ? "node" : "nodes",
                               removed_edges,
                               removed_edges == 1 ? "edge" : "edges");
        else
            *out = strdup("no matching graph records");
        if (!*out) rc = g_err(err, "ERROR: out of memory.");
    }
    free(rf); graph_free(&g);
    return rc;
}

static char *node_haystack(const Graph *g, const GRec *r) {
    KlBuf b = {0};
    if (kl_buf_addf(&b, "%s %s %s %s", r->id, r->type, r->name, r->note) ||
        kl_buf_addf(&b, " %s", r->source)) {
        kl_buf_free(&b);
        return NULL;
    }
    if (r->edge) {
        int fi = find_node(g, r->from), ti = find_node(g, r->to);
        if (fi >= 0) kl_buf_addf(&b, " %s %s", g->v[fi].id, g->v[fi].name);
        if (ti >= 0) kl_buf_addf(&b, " %s %s", g->v[ti].id, g->v[ti].name);
        kl_buf_addf(&b, " %s %s %s", r->from, r->rel, r->to);
    }
    char *f = fold_dup(b.p ? b.p : "");
    kl_buf_free(&b);
    return f;
}

static int text_has_all(const char *hay, const char *query) {
    if (!query || !*query) return 1;
    char *q = fold_dup(query);
    if (!q) return 0;
    int ok = 1;
    char *save = NULL;
    int any = 0;
    for (char *t = kl_strtok_r(q, " \t\r\n", &save); t;
         t = kl_strtok_r(NULL, " \t\r\n", &save)) {
        any = 1;
        if (!strstr(hay, t)) { ok = 0; break; }
    }
    free(q);
    return any ? ok : 1;
}

static int entity_connect(const Graph *g, const GRec *r, const char *entity) {
    if (!entity || !*entity) return 1;
    if (!r->edge) return endpoint_matches(g, r->id, entity) != 0 ? 0 : 0;
    return endpoint_matches(g, r->from, entity) ||
           endpoint_matches(g, r->to, entity);
}

int agent_graph_query(const char *query, const char *type, const char *entity,
                      const char *rel, int limit, char **out, char **err) {
    if (out) *out = NULL;
    if (err) *err = NULL;
    if (limit <= 0) limit = 20;
    if (limit > 100) limit = 100;
    Graph g;
    if (graph_load(&g, err) != 0) return -1;
    int changed = 0;
    if (sync_devices_graph(&g, &changed) != 0) {
        graph_free(&g);
        return g_err(err, "ERROR: out of memory.");
    }
    if (changed) (void)graph_save(&g, err);
    char *type_f = type && *type ? fold_dup(type) : NULL;
    char *rel_f = rel && *rel ? fold_dup(rel) : NULL;
    if ((type && *type && !type_f) || (rel && *rel && !rel_f)) {
        free(type_f); free(rel_f); graph_free(&g);
        return g_err(err, "ERROR: out of memory.");
    }
    int total = 0, shown = 0;
    KlBuf b = {0};
    int bad = 0;
    for (int pass = 0; pass < 2 && !bad; pass++) {
        for (int i = 0; i < g.n; i++) {
            const GRec *r = &g.v[i];
            if (pass == 0 && r->edge) continue;
            if (pass == 1 && !r->edge) continue;
            if (pass == 0 && type_f && strcmp(r->type, type_f) != 0) continue;
            if (pass == 1 && rel_f && strcmp(r->rel, rel_f) != 0) continue;
            if ((pass == 0 && entity && *entity && !endpoint_matches(&g, r->id, entity)) ||
                (pass == 1 && !entity_connect(&g, r, entity)))
                continue;
            char *hay = node_haystack(&g, r);
            if (!hay) { bad = 1; break; }
            int match = text_has_all(hay, query);
            free(hay);
            if (!match) continue;
            total++;
            if (shown >= limit) continue;
            if (shown > 0) bad |= kl_buf_c(&b, '\n');
            if (!r->edge) {
                bad |= kl_buf_addf(&b, "[node] %s type=%s name=\"%s\" "
                                       "source=%s conf=%.2f ts=%lld",
                                   r->id, r->type, r->name, r->source,
                                   r->confidence, r->ts);
                if (r->note[0]) bad |= kl_buf_addf(&b, "\n  note: %s", r->note);
            } else {
                int fi = find_node(&g, r->from), ti = find_node(&g, r->to);
                bad |= kl_buf_addf(&b, "[edge] %s (%s) -%s-> %s (%s) "
                                       "source=%s conf=%.2f ts=%lld",
                                   fi >= 0 ? g.v[fi].name : r->from, r->from,
                                   r->rel,
                                   ti >= 0 ? g.v[ti].name : r->to, r->to,
                                   r->source, r->confidence, r->ts);
                if (r->note[0]) bad |= kl_buf_addf(&b, "\n  note: %s", r->note);
            }
            bad |= kl_buf_c(&b, '\n');
            shown++;
        }
    }
    free(type_f); free(rel_f);
    if (bad) {
        kl_buf_free(&b);
        graph_free(&g);
        return g_err(err, "ERROR: out of memory.");
    }
    if (total == 0) {
        int records = 0;
        for (int i = 0; i < g.n; i++) if (!g.v[i].edge) records++;
        graph_free(&g);
        *out = strdup(records == 0 ? "(knowledge graph is empty)"
                                   : "(no matching graph records)");
        return *out ? 0 : g_err(err, "ERROR: out of memory.");
    }
    if (total > shown)
        bad |= kl_buf_addf(&b, "(%d of %d graph matches shown; raise limit "
                               "or narrow filters)\n", shown, total);
    graph_free(&g);
    if (bad) {
        kl_buf_free(&b);
        return g_err(err, "ERROR: out of memory.");
    }
    *out = b.p ? b.p : strdup("");
    return *out ? 0 : g_err(err, "ERROR: out of memory.");
}

static int fact_entity_id(const char *scope, const char *key, const char *speaker,
                          char *out, size_t cap) {
    char s1[GRAPH_NAME_MAX], s2[GRAPH_NAME_MAX], s3[GRAPH_NAME_MAX] = "";
    if (slug_dup(scope ? scope : "global", s1, sizeof s1) != 0 ||
        slug_dup(key ? key : "", s2, sizeof s2) != 0)
        return -1;
    if (speaker && *speaker &&
        slug_dup(speaker, s3, sizeof s3) != 0)
        return -1;
    if (*s3) snprintf(out, cap, "fact:%s/%s@%s", s1, s2, s3);
    else snprintf(out, cap, "fact:%s/%s", s1, s2);
    return 0;
}

int agent_graph_memory_save(const char *scope, const char *key,
                            const char *content, const char *tags,
                            const char *speaker, char **err) {
    if (err) *err = NULL;
    (void)tags;
    Graph g;
    if (graph_load(&g, err) != 0) return -1;
    int changed = 0;
    long long now = (long long)time(NULL);
    char fid[GRAPH_NAME_MAX * 3 + 32];
    if (fact_entity_id(scope, key, speaker, fid, sizeof fid) != 0) {
        graph_free(&g);
        return g_err(err, "ERROR: out of memory.");
    }
    char cname[GRAPH_NAME_MAX];
    snprintf(cname, sizeof cname, "%s", key ? key : "");
    char cnote[GRAPH_NOTE_MAX + 1];
    trim_copy(content, cnote, sizeof cnote);
    if (graph_reserve(&g, g.n + 1) != 0) {
        graph_free(&g);
        return g_err(err, "ERROR: out of memory.");
    }
    {
        int idx = find_node(&g, fid);
        if (idx < 0) {
            GRec *r = &g.v[g.n];
            memset(r, 0, sizeof *r);
            r->id = strdup(fid);
            r->type = strdup("fact");
            r->name = strdup(cname);
            r->source = strdup("memory");
            r->note = strdup(cnote);
            r->confidence = 1.0;
            r->ts = now;
            if (!r->id || !r->type || !r->name || !r->source || !r->note) {
                grec_free(r);
                graph_free(&g);
                return g_err(err, "ERROR: out of memory.");
            }
            g.n++;
            changed = 1;
        } else {
            GRec *r = &g.v[idx];
            if (strcmp(r->note, cnote) || strcmp(r->name, cname)) {
                free(r->name); r->name = strdup(cname);
                free(r->note); r->note = strdup(cnote);
                r->ts = now;
                changed = 1;
            }
        }
    }
    if (speaker && *speaker) {
        int pi = node_add_or_update(&g, "person", speaker, "memory", "", 1.0,
                                    now, &changed);
        if (pi < 0) {
            graph_free(&g);
            return g_err(err, "ERROR: out of memory.");
        }
        char pid[GRAPH_NAME_MAX + 40];
        snprintf(pid, sizeof pid, "%s", g.v[pi].id);
        if (edge_add_or_update(&g, fid, "about", pid, "memory", 1.0, "",
                               now, &changed) != 0) {
            graph_free(&g);
            return g_err(err, "ERROR: out of memory.");
        }
    }
    int si = node_add_or_update(&g, "source", "memory", "memory",
                                "local memory store", 1.0, now, &changed);
    if (si < 0) {
        graph_free(&g);
        return g_err(err, "ERROR: out of memory.");
    }
    char sid[GRAPH_NAME_MAX + 40];
    snprintf(sid, sizeof sid, "%s", g.v[si].id);
    if (edge_add_or_update(&g, fid, "source", sid, "memory", 1.0, "",
                           now, &changed) != 0) {
        graph_free(&g);
        return g_err(err, "ERROR: out of memory.");
    }
    int rc = 0;
    if (changed && graph_save(&g, err) != 0) rc = -1;
    graph_free(&g);
    return rc;
}

int agent_graph_memory_forget(const char *scope, const char *key,
                              const char *speaker) {
    char fid[GRAPH_NAME_MAX * 3 + 32];
    if (fact_entity_id(scope, key, speaker, fid, sizeof fid) != 0) return -1;
    char *err = NULL;
    Graph g;
    if (graph_load(&g, &err) != 0) { free(err); return -1; }
    int removed = 0;
    for (int i = 0; i < g.n; ) {
        GRec *r = &g.v[i];
        int drop = 0;
        if (!r->edge && !strcmp(r->id, fid)) drop = 1;
        if (r->edge && (!strcmp(r->from, fid) || !strcmp(r->to, fid))) drop = 1;
        if (drop) {
            grec_free(r);
            if (i + 1 < g.n)
                memmove(&g.v[i], &g.v[i + 1], sizeof g.v[0] * (size_t)(g.n - i - 1));
            g.n--;
            removed = 1;
        } else {
            i++;
        }
    }
    int rc = 0;
    if (removed && graph_save(&g, &err) != 0) rc = -1;
    free(err);
    graph_free(&g);
    return rc;
}

char *agent_graph_prompt_card(const char *query, const char *speaker,
                              int max_chars) {
    if (max_chars <= 0) max_chars = 900;
    Graph g;
    char *err = NULL;
    if (graph_load(&g, &err) != 0) { free(err); return strdup(""); }
    free(err);
    int changed = 0;
    if (sync_devices_graph(&g, &changed) != 0) {
        graph_free(&g);
        return strdup("");
    }
    if (changed) { char *e = NULL; (void)graph_save(&g, &e); free(e); }
    char spid[GRAPH_NAME_MAX + 40] = "";
    if (speaker && *speaker) {
        char slug[GRAPH_NAME_MAX];
        if (slug_dup(speaker, slug, sizeof slug) == 0)
            snprintf(spid, sizeof spid, "person:%s", slug);
    }
    // Query terms: whole query fallback to words; include speaker connection.
    char *qfold = fold_dup(query ? query : "");
    KlBuf b = {0};
    int nshown = 0;
    // First matching nodes, then edges relevant to query/speaker.
    for (int pass = 0; pass < 2 && b.n < (size_t)max_chars; pass++) {
        for (int i = 0; i < g.n && b.n < (size_t)max_chars; i++) {
            const GRec *r = &g.v[i];
            if ((pass == 0 && r->edge) || (pass == 1 && !r->edge)) continue;
            char *hay = node_haystack(&g, r);
            if (!hay) continue;
            int match = qfold && *qfold && text_has_all(hay, query);
            int speaker_related = 0;
            if (spid[0]) {
                if (!r->edge && !strcmp(r->id, spid)) speaker_related = 1;
                else if (r->edge &&
                         (!strcmp(r->from, spid) || !strcmp(r->to, spid)))
                    speaker_related = 1;
                else if (!r->edge && strstr(hay, spid)) speaker_related = 1;
            }
            // Avoid dumping every fact just because the query is empty.
            if (!match && !speaker_related) { free(hay); continue; }
            if (match && speaker_related) { /* still one line */ }
            free(hay);
            KlBuf line = {0};
            if (!r->edge) {
                if (kl_buf_addf(&line, "node %s (%s) %s", r->id, r->type,
                                r->name) == 0) {
                    if (r->note[0]) kl_buf_addf(&line, ": %.120s", r->note);
                    if (r->source[0]) kl_buf_addf(&line, " [%s]", r->source);
                }
            } else {
                int fi = find_node(&g, r->from), ti = find_node(&g, r->to);
                kl_buf_addf(&line, "edge %s -%s-> %s",
                            fi >= 0 ? g.v[fi].name : r->from, r->rel,
                            ti >= 0 ? g.v[ti].name : r->to);
                if (fi >= 0 && g.v[fi].note[0])
                    kl_buf_addf(&line, ": %.120s", g.v[fi].note);
                if (r->source[0]) kl_buf_addf(&line, " [%s]", r->source);
            }
            if (!line.p) continue;
            size_t need = line.n + 2;
            if (b.n && b.n + 1 < (size_t)max_chars) kl_buf_c(&b, '\n');
            if (b.n + need > (size_t)max_chars) { kl_buf_free(&line); break; }
            kl_buf_s(&b, line.p);
            kl_buf_free(&line);
            nshown++;
        }
    }
    free(qfold);
    graph_free(&g);
    if (!nshown) { kl_buf_free(&b); return strdup(""); }
    return b.p ? b.p : strdup("");
}
