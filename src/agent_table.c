// agent_table.c — native read-only CSV/TSV table query for the local agent.
//
// Streams the file through a bounded CSV parser, auto-detects headers and
// delimiter, cleans whitespace, keeps going after malformed rows (reported in
// parse_errors instead of dropping the row), and answers filter/sort/group
// aggregate queries with a compact JSON result plus simple ingest metrics.
// No external converter or script is spawned. Sorting and grouping buffer up
// to TABLE_MAX_ROWS rows; plain filtered scans stay streaming.
#include "agent_tools_internal.h"
#include "kl_platform.h"
#include "kl_util.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TABLE_MAX_FILE_BYTES (64ULL * 1024ULL * 1024ULL)
#define TABLE_MAX_COLS       256
#define TABLE_MAX_CELL       4096
#define TABLE_MAX_ROWS       100000
#define TABLE_MAX_MEM        (32u * 1024u * 1024u)
#define TABLE_OUT_MAX        (32u * 1024u)
#define TABLE_MAX_ERRS       5

typedef struct {
    char **v;
    int n, cap;
    int bad;            // bit 0: unterminated quote, bit 1: truncated cell
} Rec;

typedef struct {
    char **f;
    int ncols;
} TableRow;

typedef struct {
    TableRow *v;
    int n, cap;
    size_t bytes;
    int partial;
} RowBuf;

typedef struct {
    char *key;
    char *fold;
    double num;
    int num_ok;
} GroupRow;

typedef struct {
    char *key;
    char *sort_key;
    char *value;
    double num;
    int numeric;
} GroupOut;

typedef enum {
    OP_EQ, OP_NE, OP_LT, OP_LE, OP_GT, OP_GE,
    OP_CONTAINS, OP_STARTS, OP_ENDS
} CondOp;

typedef struct {
    int col;
    CondOp op;
    char *val;
    char *vfold;
    double vnum;
    int vnum_ok;
} Cond;

typedef struct {
    Cond *v;
    int n;
} Where;

typedef enum {
    AGG_NONE, AGG_COUNT, AGG_SUM, AGG_AVG, AGG_MIN, AGG_MAX
} AggFunc;

typedef struct {
    const char *path;
    int delim;
    int ncols;
    char **cols;
    long line;
    long long total_rows;
    long long matched;
    long long parse_errors;
    long long invalid_cells;
    char *errs[TABLE_MAX_ERRS];
    int nerrs;
    long long t0_ns;
} TableCtx;

static void table_err(TableCtx *t, const char *fmt, ...) {
    if (!t || t->nerrs >= TABLE_MAX_ERRS) return;
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    t->errs[t->nerrs++] = strdup(buf);
}

// Fold ASCII and Cyrillic to lower case for case-insensitive column/string
// matching. Other bytes pass through unchanged.
static char *table_fold_dup(const char *s) {
    size_t n = strlen(s ? s : "");
    char *out = malloc(n + 1);
    if (!out) return NULL;
    const unsigned char *p = (const unsigned char *)(s ? s : "");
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

static int table_fold_eq(const char *a, const char *b) {
    char *fa = table_fold_dup(a);
    char *fb = table_fold_dup(b);
    int eq = fa && fb && !strcmp(fa, fb);
    free(fa);
    free(fb);
    return eq;
}

static void rec_free(Rec *r) {
    for (int i = 0; i < r->n; i++) free(r->v[i]);
    free(r->v);
    r->v = NULL;
    r->n = r->cap = 0;
    r->bad = 0;
}

static int rec_push(Rec *r, const char *s, size_t n) {
    if (r->n == r->cap) {
        int nc = r->cap ? r->cap * 2 : 8;
        char **nv = realloc(r->v, sizeof(char *) * (size_t)nc);
        if (!nv) return -1;
        r->v = nv;
        r->cap = nc;
    }
    char *x = malloc(n + 1);
    if (!x) return -1;
    if (n) memcpy(x, s, n);
    x[n] = 0;
    r->v[r->n++] = x;
    return 0;
}

static char *trim_dup(const char *s) {
    const char *p = s ? s : "";
    while (*p && isspace((unsigned char)*p)) p++;
    const char *e = p + strlen(p);
    while (e > p && isspace((unsigned char)e[-1])) e--;
    char *out = malloc((size_t)(e - p) + 1);
    if (!out) return NULL;
    memcpy(out, p, (size_t)(e - p));
    out[e - p] = 0;
    return out;
}

static void trim_in_place(char *s) {
    if (!s) return;
    char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    char *e = p + strlen(p);
    while (e > p && isspace((unsigned char)e[-1])) e--;
    if (p != s) memmove(s, p, (size_t)(e - p));
    s[e - p] = 0;
}

// Parse one CSV record. Handles quoted fields, "" escapes, embedded newlines,
// CRLF, delimiter auto-detection results and bounded cells. Returns 1 when a
// non-blank record was read, 0 at EOF, -1 on I/O/OOM errors.
static int next_record(FILE *f, int delim, long *line, Rec *r) {
    for (;;) {
        r->n = 0;
        r->bad = 0;
        KlBuf fld = {0};
        int have = 0, in_quote = 0, at_start = 1, rec_quoted = 0;
        int fld_over = 0, eof = 0;
        long start_line = *line;
        (void)start_line;
        for (;;) {
            int c = getc(f);
            if (c == EOF) {
                if (ferror(f)) {
                    free(fld.p);
                    return -1;
                }
                eof = 1;
                if (in_quote) r->bad |= 1;
                if (!have && fld.n == 0 && r->n == 0) {
                    free(fld.p);
                    return 0;
                }
                if (rec_push(r, fld.p ? fld.p : "", fld.n) != 0) {
                    free(fld.p);
                    return -1;
                }
                free(fld.p);
                break;
            }
            if (in_quote) {
                if (c == '"') {
                    int n = getc(f);
                    if (n == '"') {
                        if (!fld_over) {
                            if (fld.n < TABLE_MAX_CELL) {
                                if (kl_buf_c(&fld, '"') != 0) {
                                    free(fld.p);
                                    return -1;
                                }
                            } else {
                                fld_over = 1;
                            }
                        }
                    } else {
                        in_quote = 0;
                        if (n != EOF) ungetc(n, f);
                    }
                } else if (c == '\r' || c == '\n') {
                    if (c == '\r') {
                        int n = getc(f);
                        if (n != '\n' && n != EOF) ungetc(n, f);
                    }
                    (*line)++;
                    if (!fld_over) {
                        if (fld.n < TABLE_MAX_CELL) {
                            if (kl_buf_c(&fld, '\n') != 0) {
                                free(fld.p);
                                return -1;
                            }
                        } else {
                            fld_over = 1;
                        }
                    }
                } else if (!fld_over) {
                    if (fld.n < TABLE_MAX_CELL) {
                        if (kl_buf_c(&fld, (char)c) != 0) {
                            free(fld.p);
                            return -1;
                        }
                    } else {
                        fld_over = 1;
                    }
                }
                if (fld_over) r->bad |= 2;
                have = 1;
                continue;
            }
            if (c == '"' && at_start) {
                in_quote = 1;
                at_start = 0;
                rec_quoted = 1;
                have = 1;
                continue;
            }
            if (c == delim) {
                if (rec_push(r, fld.p ? fld.p : "", fld.n) != 0) {
                    free(fld.p);
                    return -1;
                }
                fld.n = 0;
                if (fld.p) fld.p[0] = 0;
                at_start = 1;
                have = 1;
                continue;
            }
            if (c == '\n' || c == '\r') {
                if (c == '\r') {
                    int n = getc(f);
                    if (n != '\n' && n != EOF) ungetc(n, f);
                }
                (*line)++;
                if (rec_push(r, fld.p ? fld.p : "", fld.n) != 0) {
                    free(fld.p);
                    return -1;
                }
                free(fld.p);
                break;
            }
            if (!fld_over) {
                if (fld.n < TABLE_MAX_CELL) {
                    if (kl_buf_c(&fld, (char)c) != 0) {
                        free(fld.p);
                        return -1;
                    }
                } else {
                    fld_over = 1;
                }
            }
            if (fld_over) r->bad |= 2;
            at_start = 0;
            have = 1;
        }
        for (int i = 0; i < r->n; i++) trim_in_place(r->v[i]);
        int blank = !rec_quoted && !(r->bad & 1) && r->n == 1 &&
                    r->v[0][0] == 0;
        if (blank) {
            rec_free(r);
            if (eof) return 0;
            continue;
        }
        return 1;
    }
}

static int parse_num(const char *s, double *out) {
    if (!s) return 0;
    char *trim = trim_dup(s);
    if (!trim) return 0;
    if (!*trim) {
        free(trim);
        return 0;
    }
    errno = 0;
    char *end = NULL;
    double v = strtod(trim, &end);
    int ok = end != trim && *end == 0 && errno != ERANGE;
    free(trim);
    if (ok && out) *out = v;
    return ok;
}

static int resolve_col(char **cols, int ncols, const char *name) {
    if (!name || !*name) return -1;
    for (int i = 0; i < ncols; i++)
        if (!strcmp(cols[i], name)) return i;
    char *fold = table_fold_dup(name);
    int found = -1;
    if (fold) {
        for (int i = 0; i < ncols; i++) {
            if (table_fold_eq(cols[i], name)) {
                found = i;
                break;
            }
        }
    }
    free(fold);
    return found;
}

static void where_free(Where *w) {
    for (int i = 0; i < w->n; i++) {
        free(w->v[i].val);
        free(w->v[i].vfold);
    }
    free(w->v);
    w->v = NULL;
    w->n = 0;
}

static int parse_quoted_value(const char **pp, char **out) {
    const char *p = *pp;
    char q = *p++;
    KlBuf b = {0};
    while (*p) {
        if (*p == q) {
            p++;
            *out = b.p ? b.p : strdup("");
            if (!*out) {
                kl_buf_free(&b);
                return -1;
            }
            *pp = p;
            return 0;
        }
        if (*p == '\\' && p[1]) {
            p++;
            char c = *p++;
            if (c == 'n') c = '\n';
            else if (c == 't') c = '\t';
            else if (c == 'r') c = '\r';
            if (kl_buf_c(&b, c) != 0) {
                kl_buf_free(&b);
                return -1;
            }
            continue;
        }
        if (kl_buf_c(&b, *p++) != 0) {
            kl_buf_free(&b);
            return -1;
        }
    }
    kl_buf_free(&b);
    return -1;
}

static int parse_cond_piece(TableCtx *t, Where *w, const char *piece) {
    const char *p = piece;
    while (*p && isspace((unsigned char)*p)) p++;
    if (!*p) return 0;
    char *colname = NULL;
    if (*p == '"' || *p == '\'' || *p == '`') {
        if (parse_quoted_value(&p, &colname) != 0) {
            table_err(t, "where: unterminated column quote");
            return -1;
        }
    } else {
        const char *s = p;
        while (*p && !isspace((unsigned char)*p) && *p != '=' && *p != '!' &&
               *p != '<' && *p != '>')
            p++;
        if (p == s) {
            table_err(t, "where: missing column name");
            return -1;
        }
        size_t n = (size_t)(p - s);
        colname = malloc(n + 1);
        if (!colname) return -1;
        memcpy(colname, s, n);
        colname[n] = 0;
    }
    while (*p && isspace((unsigned char)*p)) p++;
    CondOp op;
    if (!strncmp(p, "==", 2)) { op = OP_EQ; p += 2; }
    else if (!strncmp(p, "!=", 2)) { op = OP_NE; p += 2; }
    else if (!strncmp(p, "<=", 2)) { op = OP_LE; p += 2; }
    else if (!strncmp(p, ">=", 2)) { op = OP_GE; p += 2; }
    else if (*p == '=') { op = OP_EQ; p++; }
    else if (*p == '<') { op = OP_LT; p++; }
    else if (*p == '>') { op = OP_GT; p++; }
    else {
        const char *s = p;
        while (*p && isalpha((unsigned char)*p)) p++;
        size_t n = (size_t)(p - s);
        char word[32];
        if (n == 0 || n >= sizeof word) {
            table_err(t, "where: unsupported operator after \"%s\"", colname);
            free(colname);
            return -1;
        }
        for (size_t i = 0; i < n; i++) word[i] = (char)tolower((unsigned char)s[i]);
        word[n] = 0;
        if (!strcmp(word, "contains")) op = OP_CONTAINS;
        else if (!strcmp(word, "startswith")) op = OP_STARTS;
        else if (!strcmp(word, "endswith")) op = OP_ENDS;
        else {
            table_err(t, "where: unsupported operator \"%s\"", word);
            free(colname);
            return -1;
        }
    }
    while (*p && isspace((unsigned char)*p)) p++;
    if (!*p) {
        table_err(t, "where: missing value for \"%s\"", colname);
        free(colname);
        return -1;
    }
    char *val = NULL;
    if (*p == '"' || *p == '\'') {
        if (parse_quoted_value(&p, &val) != 0) {
            table_err(t, "where: unterminated value quote for \"%s\"", colname);
            free(colname);
            return -1;
        }
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p) {
            table_err(t, "where: unexpected trailing text after \"%s\"", colname);
            free(val);
            free(colname);
            return -1;
        }
    } else {
        const char *s = p;
        size_t n = strlen(s);
        char *raw = malloc(n + 1);
        if (!raw) {
            free(colname);
            return -1;
        }
        memcpy(raw, s, n + 1);
        trim_in_place(raw);
        val = raw;
    }
    int col = resolve_col(t->cols, t->ncols, colname);
    if (col < 0) {
        table_err(t, "where: unknown column \"%s\"", colname);
        free(colname);
        free(val);
        return -1;
    }
    free(colname);
    Cond c;
    memset(&c, 0, sizeof c);
    c.col = col;
    c.op = op;
    c.val = val;
    c.vfold = table_fold_dup(val);
    c.vnum_ok = parse_num(val, &c.vnum);
    if (!c.vfold) {
        free(c.val);
        return -1;
    }
    Cond *nv = realloc(w->v, sizeof(Cond) * (size_t)(w->n + 1));
    if (!nv) {
        free(c.val);
        free(c.vfold);
        return -1;
    }
    w->v = nv;
    w->v[w->n++] = c;
    return 0;
}

static int parse_where(TableCtx *t, Where *w, const char *expr) {
    memset(w, 0, sizeof *w);
    if (!expr) return 0;
    const char *p = expr;
    while (*p && isspace((unsigned char)*p)) p++;
    if (!*p) return 0;
    KlBuf piece = {0};
    char quote = 0;
    int esc = 0;
    int rc = 0;
    while (rc == 0) {
        if (*p == 0 || (!quote && ((p[0] == '&' && p[1] == '&') ||
                                   (isspace((unsigned char)p[0]) &&
                                    !strncasecmp(p, " and ", 5))))) {
            if (kl_buf_c(&piece, 0) != 0) { rc = -1; break; }
            if (parse_cond_piece(t, w, piece.p ? piece.p : "") != 0) {
                rc = -1;
                break;
            }
            int adv = *p ? ((p[0] == '&') ? 2 : 5) : 0;
            if (!*p) break;
            p += adv;
            piece.n = 0;
            if (piece.p) piece.p[0] = 0;
            continue;
        }
        char c = *p++;
        if (quote) {
            if (esc) esc = 0;
            else if (c == '\\') esc = 1;
            else if (c == quote) quote = 0;
        } else if (c == '"' || c == '\'') {
            quote = c;
        }
        if (kl_buf_c(&piece, c) != 0) { rc = -1; break; }
    }
    kl_buf_free(&piece);
    if (rc != 0) where_free(w);
    return rc;
}

static int cond_match(const Cond *c, char **fields) {
    const char *raw = fields[c->col] ? fields[c->col] : "";
    if (c->op == OP_CONTAINS || c->op == OP_STARTS || c->op == OP_ENDS) {
        char *f = table_fold_dup(raw);
        if (!f) return 0;
        int ok = 0;
        size_t fl = strlen(f), vl = c->vfold ? strlen(c->vfold) : 0;
        if (c->op == OP_CONTAINS)
            ok = strstr(f, c->vfold ? c->vfold : "") != NULL;
        else if (c->op == OP_STARTS)
            ok = fl >= vl && !memcmp(f, c->vfold ? c->vfold : "", vl);
        else
            ok = fl >= vl &&
                 !memcmp(f + fl - vl, c->vfold ? c->vfold : "", vl);
        free(f);
        return ok;
    }
    double fnum = 0;
    int fnum_ok = parse_num(raw, &fnum);
    if (fnum_ok && c->vnum_ok) {
        switch (c->op) {
        case OP_EQ: return fnum == c->vnum;
        case OP_NE: return fnum != c->vnum;
        case OP_LT: return fnum < c->vnum;
        case OP_LE: return fnum <= c->vnum;
        case OP_GT: return fnum > c->vnum;
        case OP_GE: return fnum >= c->vnum;
        default: break;
        }
    }
    char *f = table_fold_dup(raw);
    if (!f) return 0;
    int cmp = strcmp(f, c->vfold ? c->vfold : "");
    free(f);
    switch (c->op) {
    case OP_EQ: return cmp == 0;
    case OP_NE: return cmp != 0;
    case OP_LT: return cmp < 0;
    case OP_LE: return cmp <= 0;
    case OP_GT: return cmp > 0;
    case OP_GE: return cmp >= 0;
    default: return 0;
    }
}

static int where_match(Where *w, char **fields) {
    for (int i = 0; i < w->n; i++)
        if (!cond_match(&w->v[i], fields)) return 0;
    return 1;
}

static void row_free_fields(char **f, int ncols) {
    if (!f) return;
    for (int i = 0; i < ncols; i++) free(f[i]);
    free(f);
}

static void rowbuf_free(RowBuf *rb) {
    for (int i = 0; i < rb->n; i++)
        row_free_fields(rb->v[i].f, rb->v[i].ncols);
    free(rb->v);
    rb->v = NULL;
    rb->n = rb->cap = 0;
    rb->bytes = 0;
}

// 0 pushed, 1 at row/memory cap (partial), -1 OOM.
static int rowbuf_push(RowBuf *rb, char **fields, int ncols) {
    if (rb->n >= TABLE_MAX_ROWS) {
        rb->partial = 1;
        return 1;
    }
    size_t bytes = (size_t)ncols * sizeof(char *);
    for (int i = 0; i < ncols; i++)
        bytes += strlen(fields[i] ? fields[i] : "") + 1;
    if (rb->bytes + bytes > TABLE_MAX_MEM) {
        rb->partial = 1;
        return 1;
    }
    if (rb->n == rb->cap) {
        int nc = rb->cap ? rb->cap * 2 : 32;
        if (nc > TABLE_MAX_ROWS) nc = TABLE_MAX_ROWS;
        TableRow *nv = realloc(rb->v, sizeof(TableRow) * (size_t)nc);
        if (!nv) return -1;
        rb->v = nv;
        rb->cap = nc;
    }
    char **copy = calloc((size_t)ncols, sizeof(char *));
    if (!copy) return -1;
    for (int i = 0; i < ncols; i++) {
        copy[i] = strdup(fields[i] ? fields[i] : "");
        if (!copy[i]) {
            row_free_fields(copy, ncols);
            return -1;
        }
    }
    rb->v[rb->n].f = copy;
    rb->v[rb->n].ncols = ncols;
    rb->n++;
    rb->bytes += bytes;
    return 0;
}

static char *fmt_num(double v) {
    char buf[64];
    snprintf(buf, sizeof buf, "%.10g", v);
    return strdup(buf);
}

// Merge sort for rows with an explicit context (no global comparator state,
// safe when parallel subagents query tables concurrently).
static int row_less(char **a, char **b, int col, int desc) {
    double na = 0, nb = 0;
    int oka = parse_num(a[col] ? a[col] : "", &na);
    int okb = parse_num(b[col] ? b[col] : "", &nb);
    int cmp;
    if (oka && okb) cmp = (na < nb) ? -1 : (na > nb) ? 1 : 0;
    else {
        char *fa = table_fold_dup(a[col] ? a[col] : "");
        char *fb = table_fold_dup(b[col] ? b[col] : "");
        cmp = strcmp(fa ? fa : "", fb ? fb : "");
        free(fa);
        free(fb);
    }
    return desc ? cmp > 0 : cmp < 0;
}

static void sort_rows_merge(TableRow *v, TableRow *tmp, int n, int col,
                            int desc) {
    for (int width = 1; width < n; width *= 2) {
        for (int lo = 0; lo < n; lo += 2 * width) {
            int mid = lo + width < n ? lo + width : n;
            int hi = lo + 2 * width < n ? lo + 2 * width : n;
            int i = lo, j = mid, k = lo;
            while (i < mid && j < hi) {
                if (row_less(v[j].f, v[i].f, col, desc)) tmp[k++] = v[j++];
                else tmp[k++] = v[i++];
            }
            while (i < mid) tmp[k++] = v[i++];
            while (j < hi) tmp[k++] = v[j++];
        }
        for (int i = 0; i < n; i++) v[i] = tmp[i];
    }
}

static int grow_less(const GroupRow *a, const GroupRow *b) {
    int cmp = strcmp(a->fold ? a->fold : "", b->fold ? b->fold : "");
    if (cmp) return cmp < 0;
    return strcmp(a->key ? a->key : "", b->key ? b->key : "") < 0;
}

static void sort_grows_merge(GroupRow *v, GroupRow *tmp, int n) {
    for (int width = 1; width < n; width *= 2) {
        for (int lo = 0; lo < n; lo += 2 * width) {
            int mid = lo + width < n ? lo + width : n;
            int hi = lo + 2 * width < n ? lo + 2 * width : n;
            int i = lo, j = mid, k = lo;
            while (i < mid && j < hi) {
                if (grow_less(&v[j], &v[i])) tmp[k++] = v[j++];
                else tmp[k++] = v[i++];
            }
            while (i < mid) tmp[k++] = v[i++];
            while (j < hi) tmp[k++] = v[j++];
        }
        for (int i = 0; i < n; i++) v[i] = tmp[i];
    }
}

static int gout_less(const GroupOut *a, const GroupOut *b, int sort_agg,
                     int desc) {
    int cmp;
    if (sort_agg) {
        if (a->numeric && b->numeric)
            cmp = (a->num < b->num) ? -1 : (a->num > b->num) ? 1 : 0;
        else
            cmp = strcmp(a->value ? a->value : "", b->value ? b->value : "");
    } else {
        double na = 0, nb = 0;
        int oka = parse_num(a->key ? a->key : "", &na);
        int okb = parse_num(b->key ? b->key : "", &nb);
        if (oka && okb) cmp = (na < nb) ? -1 : (na > nb) ? 1 : 0;
        else
            cmp = strcmp(a->sort_key ? a->sort_key : "",
                         b->sort_key ? b->sort_key : "");
    }
    return desc ? cmp > 0 : cmp < 0;
}

static void sort_gouts_merge(GroupOut *v, GroupOut *tmp, int n, int sort_agg,
                             int desc) {
    for (int width = 1; width < n; width *= 2) {
        for (int lo = 0; lo < n; lo += 2 * width) {
            int mid = lo + width < n ? lo + width : n;
            int hi = lo + 2 * width < n ? lo + 2 * width : n;
            int i = lo, j = mid, k = lo;
            while (i < mid && j < hi) {
                if (gout_less(&v[j], &v[i], sort_agg, desc)) tmp[k++] = v[j++];
                else tmp[k++] = v[i++];
            }
            while (i < mid) tmp[k++] = v[i++];
            while (j < hi) tmp[k++] = v[j++];
        }
        for (int i = 0; i < n; i++) v[i] = tmp[i];
    }
}

static int render_row_json(KlBuf *b, char **fields, int ncols) {
    if (kl_buf_c(b, '[') != 0) return -1;
    for (int i = 0; i < ncols; i++) {
        if (i && kl_buf_c(b, ',') != 0) return -1;
        if (kl_json_quote(b, fields[i] ? fields[i] : "") != 0) return -1;
    }
    return kl_buf_c(b, ']');
}

// Render rows[offset..offset+limit) into rowsbuf, bounded by TABLE_OUT_MAX.
static int render_selected(RowBuf *rows, long long offset, long long limit,
                           KlBuf *rowsbuf, long long *returned,
                           int *has_more) {
    *returned = 0;
    int more = 0;
    for (long long i = offset; i < (long long)rows->n; i++) {
        if (*returned >= limit) {
            more = 1;
            break;
        }
        KlBuf one = {0};
        if (render_row_json(&one, rows->v[i].f, rows->v[i].ncols) != 0) {
            kl_buf_free(&one);
            return -1;
        }
        if (rowsbuf->n + (size_t)one.n > TABLE_OUT_MAX) {
            kl_buf_free(&one);
            more = 1;
            break;
        }
        if (*returned && kl_buf_c(rowsbuf, ',') != 0) {
            kl_buf_free(&one);
            return -1;
        }
        if (kl_buf_add(rowsbuf, one.p ? one.p : "", one.n) != 0) {
            kl_buf_free(&one);
            return -1;
        }
        kl_buf_free(&one);
        (*returned)++;
    }
    if (has_more) *has_more = more;
    return 0;
}

static int output_columns_json(KlBuf *b, char **cols, int ncols) {
    if (kl_buf_c(b, '[') != 0) return -1;
    for (int i = 0; i < ncols; i++) {
        if (i && kl_buf_c(b, ',') != 0) return -1;
        if (kl_json_quote(b, cols[i] ? cols[i] : "") != 0) return -1;
    }
    return kl_buf_c(b, ']');
}

static char *table_build_error(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    return kl_asprintf("ERROR: %s", buf);
}

static void free_cols(char **cols, int ncols) {
    if (!cols) return;
    for (int i = 0; i < ncols; i++) free(cols[i]);
    free(cols);
}

static int parse_header_cells(TableCtx *t, Rec *r) {
    int n = r->n;
    if (n > TABLE_MAX_COLS) {
        table_err(t, "too many columns (%d, limit %d)", n, TABLE_MAX_COLS);
        return -1;
    }
    char **cols = calloc((size_t)n, sizeof(char *));
    if (!cols) return -1;
    for (int i = 0; i < n; i++) {
        char *name = trim_dup(r->v[i] ? r->v[i] : "");
        if (!name) {
            free_cols(cols, n);
            return -1;
        }
        if (i == 0 && (unsigned char)name[0] == 0xEF &&
            (unsigned char)name[1] == 0xBB && (unsigned char)name[2] == 0xBF)
            memmove(name, name + 3, strlen(name + 3) + 1);
        if (!*name) {
            free(name);
            name = kl_asprintf("c%d", i + 1);
            if (!name) {
                free_cols(cols, n);
                return -1;
            }
        }
        // Deduplicate column names case-insensitively.
        int dup = 0;
        for (int j = 0; j < i; j++)
            if (table_fold_eq(cols[j], name)) { dup = 1; break; }
        if (dup) {
            int k = 2;
            char *cand = NULL;
            for (;;) {
                free(cand);
                cand = kl_asprintf("%s_%d", name, k++);
                if (!cand) {
                    free(name);
                    free_cols(cols, n);
                    return -1;
                }
                int clash = 0;
                for (int j = 0; j < i; j++)
                    if (table_fold_eq(cols[j], cand)) { clash = 1; break; }
                if (!clash) break;
            }
            free(name);
            name = cand;
        }
        cols[i] = name;
    }
    t->cols = cols;
    t->ncols = n;
    return 0;
}

// Pick the most frequent delimiter on the first logical line. Returns ','
// when the probe is empty or inconclusive.
static int detect_delimiter(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return ',';
    unsigned char buf[8192];
    size_t n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    long counts[4] = { 0, 0, 0, 0 };
    static const char cand[4] = { ',', ';', '\t', '|' };
    int in_quote = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = buf[i];
        if (c == '"') {
            in_quote = !in_quote;
            continue;
        }
        if (!in_quote && (c == '\n' || c == '\r')) break;
        if (in_quote) continue;
        for (int k = 0; k < 4; k++)
            if (c == (unsigned char)cand[k]) counts[k]++;
    }
    int best = 0;
    for (int k = 1; k < 4; k++)
        if (counts[k] > counts[best]) best = k;
    return counts[best] > 0 ? cand[best] : ',';
}

// Auto header heuristic: first row is all non-empty unique non-numeric text
// and the second row contains at least one numeric cell. Ambiguous all-text
// tables should pass header explicitly.
static int header_like(const Rec *a, const Rec *b) {
    if (!a || a->bad || a->n < 1 || !b || b->n < 1) return 0;
    int any_num_b = 0;
    for (int i = 0; i < b->n; i++) {
        double v;
        if (parse_num(b->v[i], &v)) { any_num_b = 1; break; }
    }
    if (!any_num_b) return 0;
    for (int i = 0; i < a->n; i++) {
        if (!a->v[i] || !a->v[i][0]) return 0;
        double v;
        if (parse_num(a->v[i], &v)) return 0;
        for (int j = 0; j < i; j++)
            if (table_fold_eq(a->v[i], a->v[j])) return 0;
    }
    return 1;
}

int agent_table_query(const char *path, const char *sheet,
                      const char *delimiter, int header,
                      const char *where_expr, const char *sort_col, int desc,
                      const char *group_by, const char *agg, int limit,
                      int offset, char **out) {
    if (out) *out = NULL;
    if (!path || !*path)
        return (*out = strdup("ERROR: table_query needs a non-empty \"path\".")) ? 0 : -1;
    if (limit < 1 || limit > 500) {
        *out = strdup("ERROR: table_query \"limit\" must be between 1 and 500.");
        return -1;
    }
    if (offset < 0) {
        *out = strdup("ERROR: table_query \"offset\" must be non-negative.");
        return -1;
    }
    size_t plen = strlen(path);
    int is_xlsx = plen >= 5 && (!strcasecmp(path + plen - 5, ".xlsx") ||
                                !strcasecmp(path + plen - 5, ".xlsm"));
    const char *fmt = is_xlsx ? "xlsx" : "csv";
    int delim = ',';
    if (!is_xlsx) {
        if (plen >= 4 && (!strcasecmp(path + plen - 4, ".tsv") ||
                          !strcasecmp(path + plen - 4, ".tab")))
            delim = '\t';
        else
            delim = detect_delimiter(path);
        fmt = delim == '\t' ? "tsv" : "csv";
    }
    if (delimiter && *delimiter) {
        if (!strcmp(delimiter, "tab") || !strcmp(delimiter, "\\t"))
            delim = '\t';
        else if (strlen(delimiter) == 1 &&
                 strchr(",;|\t", delimiter[0]))
            delim = delimiter[0];
        else {
            *out = strdup("ERROR: table_query \"delimiter\" must be one of : , ; | tab.");
            return -1;
        }
    }

    FILE *f = NULL;
    if (is_xlsx) {
        char *csv = NULL, *xerr = NULL;
        size_t csvlen = 0;
        if (agent_xlsx_sheet_csv(path, sheet, &csv, &csvlen, NULL, &xerr) != 0) {
            *out = xerr ? xerr : strdup("ERROR: cannot read xlsx workbook.");
            free(csv);
            return -1;
        }
        if (csvlen > TABLE_MAX_FILE_BYTES) {
            free(csv);
            *out = table_build_error("xlsx sheet is too large (%zu bytes, limit %llu MiB).",
                                     csvlen,
                                     (unsigned long long)(TABLE_MAX_FILE_BYTES /
                                                           (1024ULL * 1024ULL)));
            return -1;
        }
        f = tmpfile();
        if (!f) {
            free(csv);
            *out = strdup("ERROR: cannot create temporary file for xlsx.");
            return -1;
        }
        if (csvlen && fwrite(csv, 1, csvlen, f) != csvlen) {
            free(csv);
            fclose(f);
            *out = strdup("ERROR: cannot buffer xlsx sheet.");
            return -1;
        }
        rewind(f);
        free(csv);
    } else {
        f = fopen(path, "rb");
        if (!f) {
            *out = table_build_error("cannot open %s: %s", path, strerror(errno));
            return -1;
        }
        if (fseek(f, 0, SEEK_END) == 0) {
            long sz = ftell(f);
            rewind(f);
            if (sz > (long)TABLE_MAX_FILE_BYTES) {
                fclose(f);
                *out = table_build_error("table is too large (%ld bytes, limit %llu MiB).",
                                         sz, (unsigned long long)(TABLE_MAX_FILE_BYTES /
                                                                   (1024ULL * 1024ULL)));
                return -1;
            }
        } else {
            clearerr(f);
        }
    }

    TableCtx t;
    memset(&t, 0, sizeof t);
    t.path = path;
    t.delim = delim;
    t.line = 1;
    t.t0_ns = kl_platform_mono_ns();

    Rec rec;
    memset(&rec, 0, sizeof rec);
    int rr = next_record(f, delim, &t.line, &rec);
    if (rr < 0) {
        rec_free(&rec);
        fclose(f);
        *out = strdup("ERROR: cannot read table file.");
        return -1;
    }
    if (rr == 0) {
        rec_free(&rec);
        fclose(f);
        KlBuf b = {0};
        kl_buf_s(&b, "{\"file\":");
        kl_json_quote(&b, path);
        kl_buf_addf(&b, ",\"format\":\"%s\",\"delimiter\":", fmt);
        char ds[2] = { (char)delim, 0 };
        kl_json_quote(&b, ds);
        kl_buf_s(&b, ",\"columns\":[],\"rows\":[],\"total_rows\":0,"
                     "\"matched\":0,\"returned\":0,\"offset\":0,"
                     "\"parse_errors\":0,\"invalid_cells\":0,"
                     "\"elapsed_ms\":0.0,\"cells_per_sec\":0}");
        *out = b.p ? b.p : strdup("{}");
        kl_buf_free(&b);
        return 0;
    }
    if (header < 0) {
        long pos = ftell(f);
        long line = t.line;
        Rec probe;
        memset(&probe, 0, sizeof probe);
        int pr = next_record(f, delim, &t.line, &probe);
        int hdr = pr == 1 && header_like(&rec, &probe);
        rec_free(&probe);
        if (pos >= 0) fseek(f, pos, SEEK_SET);
        clearerr(f);
        t.line = line;
        header = hdr;
    }
    if (header) {
        if (parse_header_cells(&t, &rec) != 0) {
            rec_free(&rec);
            fclose(f);
            *out = t.nerrs ? table_build_error("%s", t.errs[0])
                           : strdup("ERROR: out of memory reading header.");
            for (int i = 0; i < t.nerrs; i++) free(t.errs[i]);
            free_cols(t.cols, t.ncols);
            return -1;
        }
        rec_free(&rec);
        rr = next_record(f, delim, &t.line, &rec);
        if (rr < 0) {
            fclose(f);
            for (int i = 0; i < t.nerrs; i++) free(t.errs[i]);
            free_cols(t.cols, t.ncols);
            *out = strdup("ERROR: cannot read table file.");
            return -1;
        }
    } else {
        if (rec.n > TABLE_MAX_COLS) {
            rec_free(&rec);
            fclose(f);
            *out = table_build_error("too many columns (%d, limit %d).",
                                     rec.n, TABLE_MAX_COLS);
            return -1;
        }
        char **cols = calloc((size_t)rec.n, sizeof(char *));
        if (!cols) {
            rec_free(&rec);
            fclose(f);
            *out = strdup("ERROR: out of memory.");
            return -1;
        }
        for (int i = 0; i < rec.n; i++) {
            cols[i] = kl_asprintf("c%d", i + 1);
            if (!cols[i]) {
                free_cols(cols, rec.n);
                rec_free(&rec);
                fclose(f);
                *out = strdup("ERROR: out of memory.");
                return -1;
            }
        }
        t.cols = cols;
        t.ncols = rec.n;
    }

    Where where;
    if (parse_where(&t, &where, where_expr) != 0) {
        rec_free(&rec);
        fclose(f);
        *out = t.nerrs ? table_build_error("%s", t.errs[0])
                       : strdup("ERROR: invalid where expression.");
        for (int i = 0; i < t.nerrs; i++) free(t.errs[i]);
        free_cols(t.cols, t.ncols);
        return -1;
    }

    int group_col = -1;
    AggFunc agg_func = AGG_NONE;
    int agg_col = -1;
    char *agg_label = NULL;
    if (group_by && *group_by) {
        group_col = resolve_col(t.cols, t.ncols, group_by);
        if (group_col < 0) {
            where_free(&where);
            rec_free(&rec);
            fclose(f);
            *out = table_build_error("unknown group_by column \"%s\".", group_by);
            for (int i = 0; i < t.nerrs; i++) free(t.errs[i]);
            free_cols(t.cols, t.ncols);
            return -1;
        }
        if (!agg || !*agg || !strcasecmp(agg, "count")) {
            agg_func = AGG_COUNT;
            agg_label = strdup("count");
        } else {
            char fn[16] = "";
            const char *colpart = NULL;
            const char *cp = strchr(agg, ':');
            if (!cp) {
                where_free(&where);
                rec_free(&rec);
                fclose(f);
                *out = strdup("ERROR: agg must be count, sum:col, avg:col, min:col or max:col.");
                for (int i = 0; i < t.nerrs; i++) free(t.errs[i]);
                free_cols(t.cols, t.ncols);
                return -1;
            }
            size_t fl = (size_t)(cp - agg);
            if (fl >= sizeof fn) fl = sizeof fn - 1;
            for (size_t i = 0; i < fl; i++) fn[i] = (char)tolower((unsigned char)agg[i]);
            fn[fl] = 0;
            colpart = cp + 1;
            if (!strcmp(fn, "sum")) agg_func = AGG_SUM;
            else if (!strcmp(fn, "avg")) agg_func = AGG_AVG;
            else if (!strcmp(fn, "min")) agg_func = AGG_MIN;
            else if (!strcmp(fn, "max")) agg_func = AGG_MAX;
            else {
                where_free(&where);
                rec_free(&rec);
                fclose(f);
                *out = table_build_error("unsupported agg function \"%s\".", fn);
                for (int i = 0; i < t.nerrs; i++) free(t.errs[i]);
                free_cols(t.cols, t.ncols);
                return -1;
            }
            agg_col = resolve_col(t.cols, t.ncols, colpart);
            if (agg_col < 0) {
                where_free(&where);
                rec_free(&rec);
                fclose(f);
                *out = table_build_error("unknown agg column \"%s\".", colpart);
                for (int i = 0; i < t.nerrs; i++) free(t.errs[i]);
                free_cols(t.cols, t.ncols);
                return -1;
            }
            agg_label = kl_asprintf("%s(%s)", fn, t.cols[agg_col]);
        }
        if (!agg_label) {
            where_free(&where);
            rec_free(&rec);
            fclose(f);
            *out = strdup("ERROR: out of memory.");
            for (int i = 0; i < t.nerrs; i++) free(t.errs[i]);
            free_cols(t.cols, t.ncols);
            return -1;
        }
    } else if (agg && *agg) {
        where_free(&where);
        rec_free(&rec);
        fclose(f);
        *out = strdup("ERROR: agg requires group_by.");
        for (int i = 0; i < t.nerrs; i++) free(t.errs[i]);
        free_cols(t.cols, t.ncols);
        return -1;
    }

    int sort_col_idx = -1;
    int group_sort_agg = 0;
    if (group_col < 0 && sort_col && *sort_col) {
        sort_col_idx = resolve_col(t.cols, t.ncols, sort_col);
        if (sort_col_idx < 0) {
            where_free(&where);
            rec_free(&rec);
            fclose(f);
            *out = table_build_error("unknown sort column \"%s\".", sort_col);
            for (int i = 0; i < t.nerrs; i++) free(t.errs[i]);
            free_cols(t.cols, t.ncols);
            return -1;
        }
    } else if (group_col >= 0 && sort_col && *sort_col) {
        if (table_fold_eq(sort_col, t.cols[group_col]))
            group_sort_agg = 0;
        else if (table_fold_eq(sort_col, agg_label) ||
                 table_fold_eq(sort_col, "value") ||
                 (agg_col >= 0 && table_fold_eq(sort_col, t.cols[agg_col])))
            group_sort_agg = 1;
        else {
            where_free(&where);
            rec_free(&rec);
            fclose(f);
            *out = table_build_error("unknown sort column \"%s\" for grouped result.", sort_col);
            for (int i = 0; i < t.nerrs; i++) free(t.errs[i]);
            free_cols(t.cols, t.ncols);
            free(agg_label);
            return -1;
        }
    }

    RowBuf buf;
    memset(&buf, 0, sizeof buf);
    GroupRow *grows = NULL;
    int ngrows = 0, capgrows = 0;
    size_t grows_bytes = 0;
    int partial = 0;
    int oom = 0;

    // For streaming (unsorted, ungrouped) rows we still push into buf only
    // inside the offset..offset+limit window.
    int streaming = group_col < 0 && sort_col_idx < 0;
    long long stream_seen = 0;

    for (;;) {
        if (rr == 0) break;
        if (rr < 0) {
            oom = 1;
            break;
        }
        t.total_rows++;
        if (rec.n != t.ncols) {
            t.parse_errors++;
            table_err(&t, "row %lld: expected %d fields, got %d",
                      t.total_rows, t.ncols, rec.n);
            if (rec.n > t.ncols) {
                for (int i = t.ncols; i < rec.n; i++) free(rec.v[i]);
                rec.n = t.ncols;
            } else {
                while (rec.n < t.ncols) {
                    if (rec_push(&rec, "", 0) != 0) {
                        oom = 1;
                        break;
                    }
                }
            }
            if (oom) break;
        }
        if (rec.bad & 1) {
            t.parse_errors++;
            table_err(&t, "row %lld: unterminated quoted field", t.total_rows);
        }
        if (rec.bad & 2) {
            t.parse_errors++;
            table_err(&t, "row %lld: cell truncated at %d bytes",
                      t.total_rows, TABLE_MAX_CELL);
        }
        if (!where_match(&where, rec.v)) {
            rec_free(&rec);
            rr = next_record(f, delim, &t.line, &rec);
            continue;
        }
        t.matched++;

        if (group_col >= 0) {
            if (ngrows >= TABLE_MAX_ROWS) {
                partial = 1;
                buf.partial = 1;
                break;
            }
            const char *key = rec.v[group_col] ? rec.v[group_col] : "";
            size_t klen = strlen(key);
            if (grows_bytes + klen * 2 + 32 > TABLE_MAX_MEM) {
                partial = 1;
                break;
            }
            if (ngrows == capgrows) {
                int nc = capgrows ? capgrows * 2 : 64;
                if (nc > TABLE_MAX_ROWS) nc = TABLE_MAX_ROWS;
                GroupRow *nv = realloc(grows, sizeof(GroupRow) * (size_t)nc);
                if (!nv) { oom = 1; break; }
                grows = nv;
                capgrows = nc;
            }
            GroupRow *gr = &grows[ngrows];
            memset(gr, 0, sizeof *gr);
            gr->key = strdup(key);
            gr->fold = table_fold_dup(key);
            if (!gr->key || !gr->fold) {
                free(gr->key);
                free(gr->fold);
                oom = 1;
                break;
            }
            if (agg_func != AGG_COUNT) {
                double v = 0;
                if (parse_num(rec.v[agg_col], &v)) {
                    gr->num = v;
                    gr->num_ok = 1;
                } else {
                    t.invalid_cells++;
                    table_err(&t, "row %lld col %s: not a number",
                              t.total_rows, t.cols[agg_col]);
                    gr->num_ok = 0;
                }
            }
            ngrows++;
            grows_bytes += klen * 2 + 32;
        } else if (streaming) {
            if (stream_seen >= offset && stream_seen < offset + limit) {
                int pr = rowbuf_push(&buf, rec.v, t.ncols);
                if (pr < 0) { oom = 1; break; }
            }
            stream_seen++;
        } else {
            int pr = rowbuf_push(&buf, rec.v, t.ncols);
            if (pr < 0) { oom = 1; break; }
            if (pr == 1) partial = 1;
        }
        rec_free(&rec);
        if (partial) break;
        rr = next_record(f, delim, &t.line, &rec);
    }
    rec_free(&rec);
    fclose(f);
    long long elapsed_ns = kl_platform_mono_ns() - t.t0_ns;

    if (oom) {
        where_free(&where);
        rowbuf_free(&buf);
        for (int i = 0; i < ngrows; i++) {
            free(grows[i].key);
            free(grows[i].fold);
        }
        free(grows);
        free(agg_label);
        for (int i = 0; i < t.nerrs; i++) free(t.errs[i]);
        free_cols(t.cols, t.ncols);
        *out = strdup("ERROR: out of memory reading table.");
        return -1;
    }

    // Build output columns / rows.
    char **outcols = NULL;
    int noutcols = t.ncols;
    KlBuf rowsbuf = {0};
    long long returned = 0;
    int has_more = 0;
    long long total_groups = 0;
    int rc_out = 0;

    if (group_col >= 0) {
        noutcols = 2;
        outcols = calloc(2, sizeof(char *));
        if (!outcols) rc_out = -1;
        else {
            outcols[0] = strdup(t.cols[group_col]);
            outcols[1] = strdup(agg_label);
            if (!outcols[0] || !outcols[1]) rc_out = -1;
        }
        if (rc_out == 0) {
            GroupRow *tmp = ngrows ? malloc(sizeof(GroupRow) * (size_t)ngrows) : NULL;
            if (ngrows && !tmp) rc_out = -1;
            if (rc_out == 0 && ngrows > 1) sort_grows_merge(grows, tmp, ngrows);
            free(tmp);
            // Merge by folded key into GroupOut.
            GroupOut *gouts = NULL;
            int ngouts = 0, capgouts = 0;
            for (int i = 0; i < ngrows && rc_out == 0;) {
                int j = i;
                long long count = 0;
                double sum = 0, minv = 0, maxv = 0;
                long long nnum = 0;
                while (j < ngrows && !strcmp(grows[i].fold, grows[j].fold)) {
                    count++;
                    if (agg_func != AGG_COUNT && grows[j].num_ok) {
                        double v = grows[j].num;
                        if (nnum == 0) { minv = maxv = v; }
                        else {
                            if (v < minv) minv = v;
                            if (v > maxv) maxv = v;
                        }
                        sum += v;
                        nnum++;
                    }
                    j++;
                }
                if (ngouts == capgouts) {
                    int nc = capgouts ? capgouts * 2 : 32;
                    GroupOut *nv = realloc(gouts, sizeof(GroupOut) * (size_t)nc);
                    if (!nv) { rc_out = -1; break; }
                    gouts = nv;
                    capgouts = nc;
                }
                GroupOut *go = &gouts[ngouts];
                memset(go, 0, sizeof *go);
                go->key = strdup(grows[i].key ? grows[i].key : "");
                go->sort_key = table_fold_dup(grows[i].key ? grows[i].key : "");
                if (!go->key || !go->sort_key) {
                    free(go->key);
                    free(go->sort_key);
                    rc_out = -1;
                    break;
                }
                double val = 0;
                int numeric = 1;
                if (agg_func == AGG_COUNT) {
                    go->value = kl_asprintf("%lld", count);
                    val = (double)count;
                } else if (agg_func == AGG_SUM) {
                    go->value = fmt_num(sum);
                    val = sum;
                } else if (agg_func == AGG_AVG) {
                    if (nnum) {
                        val = sum / (double)nnum;
                        go->value = fmt_num(val);
                    } else {
                        go->value = strdup("");
                        numeric = 0;
                    }
                } else if (agg_func == AGG_MIN) {
                    if (nnum) {
                        val = minv;
                        go->value = fmt_num(val);
                    } else {
                        go->value = strdup("");
                        numeric = 0;
                    }
                } else {
                    if (nnum) {
                        val = maxv;
                        go->value = fmt_num(val);
                    } else {
                        go->value = strdup("");
                        numeric = 0;
                    }
                }
                if (!go->value) {
                    free(go->key);
                    free(go->sort_key);
                    rc_out = -1;
                    break;
                }
                go->num = val;
                go->numeric = numeric;
                ngouts++;
                i = j;
            }
            if (rc_out == 0) {
                total_groups = ngouts;
                if (ngouts > 0) {
                    GroupOut *tmp2 = malloc(sizeof(GroupOut) * (size_t)ngouts);
                    if (!tmp2) rc_out = -1;
                    else {
                        sort_gouts_merge(gouts, tmp2, ngouts, group_sort_agg,
                                         desc);
                        free(tmp2);
                    }
                }
            }
            if (rc_out == 0) {
                RowBuf gbuf;
                memset(&gbuf, 0, sizeof gbuf);
                // Convert only the requested slice to text rows, but keep
                // total_groups / has_more from the full ordered list.
                long long start = offset;
                long long stop = offset + limit;
                for (long long i = start; i < (long long)ngouts && i < stop; i++) {
                    char *fields[2] = { gouts[i].key, gouts[i].value };
                    int pr = rowbuf_push(&gbuf, fields, 2);
                    if (pr < 0) { rc_out = -1; break; }
                    if (pr == 1) { has_more = 1; break; }
                }
                if (rc_out == 0) {
                    KlBuf one = {0};
                    for (int i = 0; i < gbuf.n; i++) {
                        one.n = 0;
                        if (one.p) one.p[0] = 0;
                        if (render_row_json(&one, gbuf.v[i].f, 2) != 0) {
                            rc_out = -1;
                            break;
                        }
                        if (rowsbuf.n + (size_t)one.n > TABLE_OUT_MAX) {
                            has_more = 1;
                            break;
                        }
                        if (returned && kl_buf_c(&rowsbuf, ',') != 0) {
                            rc_out = -1;
                            break;
                        }
                        if (kl_buf_add(&rowsbuf, one.p ? one.p : "", one.n) != 0) {
                            rc_out = -1;
                            break;
                        }
                        returned++;
                    }
                    kl_buf_free(&one);
                }
                if (rc_out == 0 &&
                    (long long)ngouts > offset + returned)
                    has_more = 1;
                rowbuf_free(&gbuf);
            }
            for (int i = 0; i < ngouts; i++) {
                free(gouts[i].key);
                free(gouts[i].sort_key);
                free(gouts[i].value);
            }
            free(gouts);
        }
    } else if (sort_col_idx >= 0) {
        if (buf.n > 1) {
            TableRow *tmp = malloc(sizeof(TableRow) * (size_t)buf.n);
            if (!tmp) rc_out = -1;
            else {
                sort_rows_merge(buf.v, tmp, buf.n, sort_col_idx, desc);
                free(tmp);
            }
        }
        if (rc_out == 0) {
            if (render_selected(&buf, offset, limit, &rowsbuf, &returned,
                                &has_more) != 0)
                rc_out = -1;
            if ((long long)buf.n > offset + returned) has_more = 1;
        }
    } else {
        // Streaming selected rows are already the offset..limit slice.
        for (int i = 0; i < buf.n && rc_out == 0; i++) {
            KlBuf one = {0};
            if (render_row_json(&one, buf.v[i].f, buf.v[i].ncols) != 0) {
                kl_buf_free(&one);
                rc_out = -1;
                break;
            }
            if (rowsbuf.n + (size_t)one.n > TABLE_OUT_MAX) {
                kl_buf_free(&one);
                has_more = 1;
                break;
            }
            if (returned && kl_buf_c(&rowsbuf, ',') != 0) {
                kl_buf_free(&one);
                rc_out = -1;
                break;
            }
            if (kl_buf_add(&rowsbuf, one.p ? one.p : "", one.n) != 0) {
                kl_buf_free(&one);
                rc_out = -1;
                break;
            }
            kl_buf_free(&one);
            returned++;
        }
        if (rc_out == 0 && t.matched > (long long)offset + returned)
            has_more = 1;
    }

    for (int i = 0; i < ngrows; i++) {
        free(grows[i].key);
        free(grows[i].fold);
    }
    free(grows);
    where_free(&where);
    rowbuf_free(&buf);

    if (rc_out != 0) {
        kl_buf_free(&rowsbuf);
        if (group_col >= 0) free_cols(outcols, noutcols);
        free(agg_label);
        for (int i = 0; i < t.nerrs; i++) free(t.errs[i]);
        free_cols(t.cols, t.ncols);
        *out = strdup("ERROR: out of memory building table result.");
        return -1;
    }

    double elapsed_ms = (double)elapsed_ns / 1000000.0;
    if (elapsed_ms <= 0) elapsed_ms = 0.001;
    double cells_per_sec = ((double)t.total_rows * (double)t.ncols) /
                           (elapsed_ms / 1000.0);
    KlBuf b = {0};
    kl_buf_s(&b, "{\"file\":");
    kl_json_quote(&b, path);
    kl_buf_addf(&b, ",\"format\":\"%s\",\"delimiter\":", fmt);
    char ds[2] = { (char)delim, 0 };
    kl_json_quote(&b, ds);
    kl_buf_s(&b, ",\"columns\":");
    output_columns_json(&b, group_col >= 0 ? outcols : t.cols, noutcols);
    kl_buf_s(&b, ",\"rows\":[");
    if (rowsbuf.p) kl_buf_add(&b, rowsbuf.p, rowsbuf.n);
    kl_buf_addf(&b, "],\"total_rows\":%lld,\"matched\":%lld,\"returned\":%lld,"
                    "\"offset\":%d",
                t.total_rows, t.matched, returned, offset);
    if (group_col >= 0) kl_buf_addf(&b, ",\"groups\":%lld", total_groups);
    kl_buf_addf(&b, ",\"parse_errors\":%lld,\"invalid_cells\":%lld"
                    ",\"elapsed_ms\":%.3f,\"cells_per_sec\":%.0f",
                t.parse_errors, t.invalid_cells, elapsed_ms, cells_per_sec);
    if (partial) kl_buf_s(&b, ",\"partial\":true");
    if (has_more) kl_buf_s(&b, ",\"has_more\":true");
    if (t.nerrs > 0) {
        kl_buf_s(&b, ",\"errors\":[");
        for (int i = 0; i < t.nerrs; i++) {
            if (i) kl_buf_c(&b, ',');
            kl_json_quote(&b, t.errs[i] ? t.errs[i] : "");
        }
        kl_buf_c(&b, ']');
    }
    kl_buf_c(&b, '}');
    kl_buf_free(&rowsbuf);
    if (group_col >= 0) free_cols(outcols, noutcols);
    free(agg_label);
    for (int i = 0; i < t.nerrs; i++) free(t.errs[i]);
    free_cols(t.cols, t.ncols);
    if (b.p) {
        *out = b.p;
        return 0;
    }
    *out = strdup("ERROR: out of memory.");
    return -1;
}
