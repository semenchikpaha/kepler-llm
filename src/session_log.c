// session_log.c — append-only JSON Lines journal for one chat session.
#include "kl_platform.h"
#include "session_log.h"
#include "kl_json.h"
#include "kl_util.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct SessionLog {
    FILE *fp;            // append handle, NULL after a write failure or close
    char *path;
    long *off;           // byte offset of every record
    int n, cap;
    long long end;       // byte just past the last indexed record
    int broken;
};

static int parse_line_ex(const char *line, char **role, char **text,
                         long long *ts, char **person, char **tool);
static int parse_line(const char *line, char **role, char **text,
                      long long *ts);

void slog_json_escape(FILE *f, const char *s) { kl_json_fput(f, s); }

static char *meta_path_for(const char *journal) {
    if (!journal || !*journal) return NULL;
    size_t n = strlen(journal) + 6;
    char *p = malloc(n);
    if (p) snprintf(p, n, "%s.meta", journal);
    return p;
}

int slog_meta_read(const char *journal, SlogMeta *m) {
    if (!m) return -1;
    memset(m, 0, sizeof *m);
    m->ctx = -1;
    char *p = meta_path_for(journal);
    if (!p) return -1;
    FILE *f = fopen(p, "rb");
    free(p);
    if (!f) return -1;
    char line[PATH_MAX + 48];
    while (fgets(line, sizeof line, f)) {
        char *e = line + strlen(line);
        while (e > line && (e[-1] == '\n' || e[-1] == '\r')) *--e = 0;
        if (!strncmp(line, "model=", 6))
            snprintf(m->model, sizeof m->model, "%s", line + 6);
        else if (!strncmp(line, "ctx=", 4))
            m->ctx = atoi(line + 4);
        else if (!strncmp(line, "version=", 8))
            snprintf(m->version, sizeof m->version, "%s", line + 8);
    }
    fclose(f);
    return 0;
}

int slog_meta_write(const char *journal, const char *model, int ctx,
                    const char *version) {
    char *p = meta_path_for(journal);
    if (!p) return -1;
    char vm[PATH_MAX], vv[sizeof ((SlogMeta*)0)->version];
    snprintf(vm, sizeof vm, "%s", model ? model : "");
    snprintf(vv, sizeof vv, "%s", version ? version : "");
    for (char *q = vm; *q; q++) if (*q == '\n' || *q == '\r') *q = ' ';
    for (char *q = vv; *q; q++) if (*q == '\n' || *q == '\r') *q = ' ';
    KlBuf b = {0};
    if (kl_buf_addf(&b, "version=%s\nmodel=%s\nctx=%d\n", vv, vm, ctx) != 0) {
        kl_buf_free(&b);
        free(p);
        return -1;
    }
    // 0600 from the first byte: the model path can name a private checkpoint.
    int rc = kl_write_file_atomic_bytes(p, b.p, b.n, 0600, NULL, 0);
    kl_buf_free(&b);
    free(p);
    return rc;
}

int slog_default_dir(char *out, size_t cap) {
    if (!out || cap == 0) return -1;
    const char *d = getenv("KLLM_CHAT_LOG_DIR");
    if (d && *d) {
        if (snprintf(out, cap, "%s", d) >= (int)cap) return -1;
        return 0;
    }
    char dir[PATH_MAX];
    if (kl_platform_app_dir(KLLM_APPDIR_DATA, "kepler", dir,
                            sizeof dir) != 0)
        return -1;
    if (snprintf(out, cap, "%s/sessions", dir) >= (int)cap) return -1;
    return 0;
}

int slog_is_internal_role(const char *role) {
    if (!role) return 0;
    return !strcmp(role, SLOG_ROLE_COMPACT) || !strcmp(role, SLOG_ROLE_RESET);
}

int slog_main_enabled(void) {
    const char *e = getenv("KLLM_CHAT_MAIN");
    if (!e || !*e) return 1;
    return !(*e == '0' || *e == 'n' || *e == 'N' ||
             !strcmp(e, "off") || !strcmp(e, "false"));
}

int slog_main_path(char *out, size_t cap) {
    if (!out || cap == 0) return -1;
    const char *p = getenv("KLLM_CHAT_MAIN_JOURNAL");
    if (p && *p) {
        if (snprintf(out, cap, "%s", p) >= (int)cap) return -1;
        return 0;
    }
    char dir[PATH_MAX];
    if (slog_default_dir(dir, sizeof dir) != 0) return -1;
    if (snprintf(out, cap, "%s/chat-main.jsonl", dir) >= (int)cap) return -1;
    return 0;
}

// Cheap role test on an unparsed journal line: service markers are the only
// internal roles and never need a full JSON decode to skip.
static int line_is_internal(const char *line) {
    if (!line) return 0;
    while (*line == ' ' || *line == '\t') line++;
    if (strncmp(line, "{\"role\":\"", 9) != 0) return 0;
    const char *p = line + 9;
    size_t n = 0;
    while (p[n] && p[n] != '"' && n < 15) n++;
    if (p[n] != '"' || strncmp(p + n, "\",\"content\":\"", 13) != 0) return 0;
    return ((n == 7 && !memcmp(p, SLOG_ROLE_COMPACT, 7)) ||
            (n == 5 && !memcmp(p, SLOG_ROLE_RESET, 5)));
}

static const char *default_dir(void) {
    static char buf[PATH_MAX];
    return slog_default_dir(buf, sizeof buf) == 0 ? buf : NULL;
}

// mkdir -p with private permissions; every component is attempted and an
// existing one is fine, so the data dir's parents do not have to exist yet.
static int make_dirs(const char *dir) {
    return kl_dir_create_p(dir, 0700, NULL, 0);
}

SessionLog *slog_open(const char *dir) {
    if (!dir) dir = default_dir();
    if (!dir || make_dirs(dir) != 0) return NULL;

    SessionLog *l = calloc(1, sizeof *l);
    if (!l) return NULL;
    char path[PATH_MAX];
    time_t t = time(NULL);
    struct tm tm;
    kl_time_local(t, &tm);
    snprintf(path, sizeof path, "%s/chat-%04d%02d%02d-%02d%02d%02d-%ld.jsonl",
             dir, tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec, (long)kl_process_id());

    l->path = strdup(path);
    if (!l->path) { free(l); return NULL; }
    char oerr[128] = "";
    l->fp = kl_file_open_append(path, 0600, 1, oerr, sizeof oerr);
    if (!l->fp) {
        kl_file_remove(path, NULL, 0);
        free(l->path);
        free(l);
        return NULL;
    }
    setvbuf(l->fp, NULL, _IONBF, 0);   // each append is one O_APPEND write
    if (kl_file_tell(l->fp) < 0) l->broken = 1;
    return l;
}

void slog_close(SessionLog *l) {
    if (!l) return;
    if (l->fp) fclose(l->fp);
    free(l->off);
    free(l->path);
    free(l);
}

const char *slog_path(const SessionLog *l) { return l ? l->path : NULL; }
int slog_count(const SessionLog *l) { return l ? l->n : 0; }

// Record the byte offset of every complete line. A torn final append (no
// newline) is not indexed: appending after it would glue two records together.
static int index_scan(FILE *f, long **offp, int *np, long long *complete,
                      char **first_text, int *visible_n) {
    long *off = NULL;
    int n = 0, cap = 0, vis = 0;
    long long end = 0;
    char *line = NULL;
    size_t lc = 0;
    for (;;) {
        long long at = kl_file_tell(f);
        if (at < 0 || at > LONG_MAX) { free(off); free(line); return -1; }
        long got = kl_file_getline(&line, &lc, f);
        if (got < 0) break;
        if (got == 0) continue;
        if (line[got - 1] != '\n') break;
        if (n == cap) {
            int nc = cap ? cap * 2 : 64;
            long *p = realloc(off, sizeof *p * (size_t)nc);
            if (!p) { free(off); free(line); return -1; }
            off = p;
            cap = nc;
        }
        off[n++] = (long)at;
        end = at + got;
        if (!line_is_internal(line)) {
            vis++;
            if (first_text && !*first_text) {
                char *r = NULL, *t = NULL;
                if (parse_line(line, &r, &t, NULL) == 0) *first_text = t;
                free(r);
            }
        }
    }
    free(line);
    *offp = off;
    *np = n;
    if (complete) *complete = end;
    if (visible_n) *visible_n = vis;
    return 0;
}

SessionLog *slog_open_path(const char *path) {
    if (!path || !*path) return NULL;
    FILE *rf = fopen(path, "rb");
    if (!rf) return NULL;
    long *off = NULL;
    int n = 0;
    long long complete = 0;
    if (index_scan(rf, &off, &n, &complete, NULL, NULL) != 0) {
        fclose(rf);
        free(off);
        return NULL;
    }
    fclose(rf);
    KlFileInfo fi;
    if (kl_file_info(path, &fi) != 0 || !fi.regular) { free(off); return NULL; }
    if (fi.size > (unsigned long long)complete &&
        kl_file_truncate(path, (unsigned long long)complete) != 0) {
        free(off);
        return NULL;
    }
    SessionLog *l = calloc(1, sizeof *l);
    if (!l) { free(off); return NULL; }
    l->path = strdup(path);
    char oerr[128] = "";
    l->fp = l->path ? kl_file_open_append(path, 0600, 0, oerr, sizeof oerr)
                    : NULL;
    if (!l->fp) {
        free(l->path);
        free(off);
        free(l);
        return NULL;
    }
    setvbuf(l->fp, NULL, _IONBF, 0);   // each append is one O_APPEND write
    // fopen("a") starts its stream position at 0 even though writes go to the
    // end; without this the stream offset would report 0 and the first new
    // record would be indexed at the wrong byte.
    if (kl_file_seek(l->fp, 0, SEEK_END) != 0) l->broken = 1;
    l->off = off;
    l->n = n;
    l->cap = n;
    l->end = complete;
    return l;
}

SessionLog *slog_open_path_create(const char *path) {
    if (!path || !*path) return NULL;
    const char *slash = strrchr(path, '/');
    if (slash && slash != path) {
        char dir[PATH_MAX];
        size_t n = (size_t)(slash - path);
        if (n >= sizeof dir) return NULL;
        memcpy(dir, path, n);
        dir[n] = 0;
        if (make_dirs(dir) != 0) return NULL;
    }
    char oerr[128] = "";
    FILE *create = kl_file_open_append(path, 0600, 1, oerr, sizeof oerr);
    if (!create) return NULL;
    fclose(create);
    return slog_open_path(path);
}

int slog_peek(const char *path, int *count, char **first_text) {
    if (count) *count = 0;
    if (first_text) *first_text = NULL;
    if (!path || !*path) return -1;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    long *off = NULL;
    int n = 0, vis = 0;
    int rc = index_scan(f, &off, &n, NULL, first_text, &vis);
    fclose(f);
    free(off);
    if (rc != 0) return -1;
    if (count) *count = vis;
    return 0;
}

static int record_build(KlBuf *b, const char *role, const char *text,
                        long long ts, const char *person, const char *tool) {
    if (kl_buf_s(b, "{\"role\":") != 0 || kl_json_quote(b, role) != 0 ||
        kl_buf_s(b, ",\"content\":") != 0 || kl_json_quote(b, text) != 0 ||
        kl_buf_addf(b, ",\"ts\":%lld", ts) != 0)
        return -1;
    if (person && *person) {
        if (kl_buf_s(b, ",\"person\":") != 0 || kl_json_quote(b, person) != 0)
            return -1;
    }
    if (tool && *tool) {
        if (kl_buf_s(b, ",\"tool\":") != 0 || kl_json_quote(b, tool) != 0)
            return -1;
    }
    return kl_buf_s(b, "}\n");
}

int slog_append_path_meta(const char *path, const char *role,
                          const char *text, const char *person,
                          const char *tool) {
    if (!path || !*path) return -1;
    const char *slash = strrchr(path, '/');
    if (slash && slash != path) {
        char dir[PATH_MAX];
        size_t n = (size_t)(slash - path);
        if (n >= sizeof dir) return -1;
        memcpy(dir, path, n);
        dir[n] = 0;
        if (make_dirs(dir) != 0) return -1;
    }
    KlBuf b = {0};
    int rc = -1;
    if (record_build(&b, role, text, (long long)time(NULL), person, tool) != 0)
        goto done;
    char oerr[128] = "";
    FILE *af = kl_file_open_append(path, 0600, 1, oerr, sizeof oerr);
    if (!af) goto done;
    size_t wrote = fwrite(b.p, 1, b.n, af);
    int close_rc = fclose(af);
    if (wrote == b.n && close_rc == 0) rc = 0;
done:
    kl_buf_free(&b);
    return rc;
}

int slog_append_path(const char *path, const char *role, const char *text) {
    return slog_append_path_meta(path, role, text, NULL, NULL);
}

// Another process (the main chat is shared by the text REPL and chatd) may
// have appended since our index was built. Rescan before appending so record
// indices stay aligned with the file.
static int refresh_tail(SessionLog *l) {
    unsigned long long sz = 0;
    if (kl_file_size(l->path, &sz) != 0) return -1;
    if ((long long)sz == l->end) return 0;
    FILE *rf = fopen(l->path, "rb");
    if (!rf) return -1;
    long *off = NULL;
    int n = 0;
    long long complete = 0;
    if (index_scan(rf, &off, &n, &complete, NULL, NULL) != 0) {
        fclose(rf);
        free(off);
        return -1;
    }
    fclose(rf);
    if ((unsigned long long)complete < sz) {
        // A torn tail (crashed writer) would glue onto the next record.
        if (kl_file_truncate(l->path, (unsigned long long)complete) != 0) {
            free(off);
            return -1;
        }
    }
    free(l->off);
    l->off = off;
    l->n = n;
    l->cap = n;
    l->end = complete;
    return 0;
}

int slog_append_meta(SessionLog *l, const char *role, const char *text,
                     const char *person, const char *tool) {
    if (!l || l->broken || !l->fp) return -1;
    if (refresh_tail(l) != 0) {
        l->broken = 1;
        fclose(l->fp);
        l->fp = NULL;
        return -1;
    }
    if (l->end < 0 || l->end > LONG_MAX) { l->broken = 1; return -1; }
    long long at = l->end;
    KlBuf b = {0};
    if (record_build(&b, role, text, (long long)time(NULL), person, tool) != 0) {
        kl_buf_free(&b);
        return -1;
    }
    size_t wrote = fwrite(b.p, 1, b.n, l->fp);
    int flush_rc = wrote == b.n ? fflush(l->fp) : -1;
    if (wrote != b.n || flush_rc != 0) {
        kl_buf_free(&b);
        l->broken = 1;
        fclose(l->fp);
        l->fp = NULL;
        return -1;
    }
    long long len = (long long)b.n;
    kl_buf_free(&b);
    unsigned long long sz_after = 0;
    if (kl_file_size(l->path, &sz_after) == 0 &&
        (long long)sz_after != at + len) {
        // Another process (text REPL + chatd on the shared main journal)
        // appended between our size check and this write. Rebuild the index
        // from disk so every offset in l->off still names its own record.
        if (refresh_tail(l) != 0) {
            l->broken = 1;
            fclose(l->fp);
            l->fp = NULL;
            return -1;
        }
        return 0;
    }
    if (l->n == l->cap) {
        int cap = l->cap ? l->cap * 2 : 64;
        long *p = realloc(l->off, sizeof *p * (size_t)cap);
        if (!p) {
            // The record is on disk but unindexed; stop using the journal
            // rather than read pages with a wrong index.
            l->broken = 1;
            fclose(l->fp);
            l->fp = NULL;
            return -1;
        }
        l->off = p;
        l->cap = cap;
    }
    l->off[l->n++] = (long)at;
    l->end += len;
    return 0;
}

int slog_append(SessionLog *l, const char *role, const char *text) {
    return slog_append_meta(l, role, text, NULL, NULL);
}

// Decode the escapes our writer produces (and the usual JSON set). `out` has
// room for at least end - p + 1 bytes; returns the written length.
static size_t json_unescape(const char *p, const char *end, char *out) {
    size_t n = 0;
    while (p < end) {
        unsigned char c = (unsigned char)*p++;
        if (c != '\\' || p >= end) { out[n++] = (char)c; continue; }
        unsigned char e = (unsigned char)*p++;
        switch (e) {
        case '"': out[n++] = '"'; break;
        case '\\': out[n++] = '\\'; break;
        case '/': out[n++] = '/'; break;
        case 'b': out[n++] = '\b'; break;
        case 'f': out[n++] = '\f'; break;
        case 'n': out[n++] = '\n'; break;
        case 'r': out[n++] = '\r'; break;
        case 't': out[n++] = '\t'; break;
        case 'u': {
            unsigned cp = 0;
            int k = 0;
            for (; k < 4 && p < end; k++) {
                int d = (unsigned char)*p;
                if (d >= '0' && d <= '9') d -= '0';
                else if (d >= 'a' && d <= 'f') d -= 'a' - 10;
                else if (d >= 'A' && d <= 'F') d -= 'A' - 10;
                else break;
                cp = cp * 16 + (unsigned)d;
                p++;
            }
            if (k < 4) { out[n++] = '?'; break; }   // malformed: keep going
            if (cp < 0x80) out[n++] = (char)cp;
            else if (cp < 0x800) {
                out[n++] = (char)(0xC0 | (cp >> 6));
                out[n++] = (char)(0x80 | (cp & 0x3F));
            } else {
                out[n++] = (char)(0xE0 | (cp >> 12));
                out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                out[n++] = (char)(0x80 | (cp & 0x3F));
            }
            break;
        }
        default: out[n++] = (char)e;
        }
    }
    out[n] = 0;
    return n;
}

// ---- compaction summary sidecar ------------------------------------------

static char *summary_path_for(const char *journal) {
    if (!journal || !*journal) return NULL;
    size_t n = strlen(journal) + 9;
    char *p = malloc(n);
    if (p) snprintf(p, n, "%s.summary", journal);
    return p;
}

static int parse_nonneg_ll(const char **pp, long long *out) {
    const char *p = *pp;
    if (*p < '0' || *p > '9') return -1;
    long long v = 0;
    while (*p >= '0' && *p <= '9') {
        if (v > 1000000000000000LL) return -1;
        v = v * 10 + (*p - '0');
        p++;
    }
    *pp = p;
    *out = v;
    return 0;
}

// One JSONL sidecar line:
// {"boundary":N,"keep":N,"compactions":N,"ts":N,"summary":"..."}
static int compact_parse_line(const char *line, SlogCompact *e) {
    if (!e) return -1;
    memset(e, 0, sizeof *e);
    const char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    if (strncmp(p, "{\"boundary\":", 12) != 0) return -1;
    p += 12;
    long long boundary = 0, keep = 0, comp = 0, stamp = 0;
    if (parse_nonneg_ll(&p, &boundary) != 0 ||
        strncmp(p, ",\"keep\":", 8) != 0) return -1;
    p += 8;
    if (parse_nonneg_ll(&p, &keep) != 0 ||
        strncmp(p, ",\"compactions\":", 15) != 0) return -1;
    p += 15;
    if (parse_nonneg_ll(&p, &comp) != 0 ||
        strncmp(p, ",\"ts\":", 6) != 0) return -1;
    p += 6;
    if (parse_nonneg_ll(&p, &stamp) != 0 ||
        strncmp(p, ",\"summary\":\"", 12) != 0) return -1;
    p += 12;
    const char *q = p;
    while (*q) {
        if (*q == '\\' && q[1]) { q += 2; continue; }
        if (*q == '"') break;
        q++;
    }
    if (*q != '"') return -1;
    const char *after = q + 1;
    while (*after == ' ' || *after == '\t' || *after == '\r' || *after == '\n')
        after++;
    if (*after != '}') return -1;
    after++;
    while (*after == ' ' || *after == '\t' || *after == '\r' || *after == '\n')
        after++;
    if (*after) return -1;
    if (boundary > INT_MAX || keep > INT_MAX || comp > INT_MAX) return -1;
    size_t sn = (size_t)(q - p);
    char *sum = malloc(sn + 1);
    if (!sum) return -1;
    json_unescape(p, q, sum);
    e->boundary = (int)boundary;
    e->keep = (int)keep;
    e->compactions = (int)comp;
    e->ts = stamp;
    e->summary = sum;
    return 0;
}

static int compact_matches_journal(const char *journal, int boundary,
                                   int keep) {
    if (!journal || !*journal || boundary < 0 || keep < 0) return 0;
    FILE *f = fopen(journal, "rb");
    if (!f) return 0;
    char *line = NULL;
    size_t lc = 0;
    int idx = 0, ok_boundary = 0, ok_keep = 0;
    for (;;) {
        long got = kl_file_getline(&line, &lc, f);
        if (got < 0) break;
        if (got == 0) continue;
        if (line[got - 1] != '\n') break;   // torn tail is not a record
        if (idx == boundary || idx == keep) {
            char *r = NULL, *t = NULL;
            if (parse_line(line, &r, &t, NULL) == 0) {
                if (idx == boundary && r && !strcmp(r, SLOG_ROLE_COMPACT))
                    ok_boundary = 1;
                if (idx == keep && !slog_is_internal_role(r))
                    ok_keep = 1;
            }
            free(r);
            free(t);
        }
        idx++;
    }
    free(line);
    fclose(f);
    if (boundary >= idx) return 0;
    if (keep > idx) return 0;
    if (!ok_boundary) return 0;
    if (keep < idx && !ok_keep) return 0;
    return 1;
}

int slog_compact_append(const char *journal, int boundary, int keep,
                        int compactions, const char *summary) {
    char *sp = summary_path_for(journal);
    if (!sp) return -1;
    if (boundary < 0 || keep < 0) { free(sp); return -1; }
    KlBuf b = {0};
    int rc = -1;
    if (kl_buf_addf(&b, "{\"boundary\":%d,\"keep\":%d,\"compactions\":%d,"
                        "\"ts\":%lld,\"summary\":",
                    boundary, keep, compactions,
                    (long long)time(NULL)) != 0 ||
        kl_json_quote(&b, summary ? summary : "") != 0 ||
        kl_buf_s(&b, "}\n") != 0)
        goto done;
    char oerr[128] = "";
    FILE *af = kl_file_open_append(sp, 0600, 1, oerr, sizeof oerr);
    if (!af) goto done;
    size_t wrote = fwrite(b.p, 1, b.n, af);
    int close_rc = fclose(af);
    if (wrote == b.n && close_rc == 0) rc = 0;
done:
    kl_buf_free(&b);
    free(sp);
    return rc;
}

int slog_compact_load(const char *journal, SlogCompact *out) {
    if (out) memset(out, 0, sizeof *out);
    if (!journal || !*journal || !out) return 0;
    char *sp = summary_path_for(journal);
    if (!sp) return 0;
    FILE *f = fopen(sp, "rb");
    free(sp);
    if (!f) return 0;
    SlogCompact best;
    memset(&best, 0, sizeof best);
    int have = 0;
    char *line = NULL;
    size_t lc = 0;
    for (;;) {
        long got = kl_file_getline(&line, &lc, f);
        if (got < 0) break;
        if (got == 0) continue;
        if (line[got - 1] != '\n') break;   // torn final append
        SlogCompact e;
        if (compact_parse_line(line, &e) != 0) continue;
        if (!compact_matches_journal(journal, e.boundary, e.keep)) {
            slog_compact_free(&e);
            continue;
        }
        if (have) slog_compact_free(&best);
        best = e;
        have = 1;
    }
    free(line);
    fclose(f);
    if (!have) return 0;
    *out = best;
    return 1;
}

void slog_compact_free(SlogCompact *e) {
    if (!e) return;
    free(e->summary);
    memset(e, 0, sizeof *e);
}

int slog_last_role_record(const char *journal, const char *role) {
    if (!journal || !*journal || !role) return -1;
    FILE *f = fopen(journal, "rb");
    if (!f) return -1;
    char *line = NULL;
    size_t lc = 0;
    int idx = 0, last = -1;
    for (;;) {
        long got = kl_file_getline(&line, &lc, f);
        if (got < 0) break;
        if (got == 0) continue;
        if (line[got - 1] != '\n') break;
        char *r = NULL, *t = NULL;
        if (parse_line(line, &r, &t, NULL) == 0 && r && !strcmp(r, role))
            last = idx;
        free(r);
        free(t);
        idx++;
    }
    free(line);
    fclose(f);
    return last;
}

// Parse one line of our format:
//   {"role":"...","content":"...","ts":N[,"person":"..."][,"tool":"..."]}
// Optional metadata fields are accepted in any order after content. Older
// journals without them still parse; person/tool are returned as "" when
// requested.
static int parse_line_ex(const char *line, char **role, char **text,
                         long long *ts, char **person, char **tool) {
    if (role) *role = NULL;
    if (text) *text = NULL;
    if (ts) *ts = 0;
    if (person) *person = NULL;
    if (tool) *tool = NULL;
    if (!line) return -1;
    KlJsonCur obj = { line, line + strlen(line) };
    KlJsonCur v;
    char *r = NULL, *t = NULL, *pp = NULL, *tl = NULL;
    if (!kl_json_member(obj, "role", &v) || !(r = kl_json_str(&v)) ||
        !kl_json_member(obj, "content", &v) || !(t = kl_json_str(&v)))
        goto bad;
    long long stamp = 0;
    if (kl_json_member(obj, "ts", &v)) {
        stamp = kl_json_ll(v);
        if (stamp < 0) goto bad;
    }
    if (kl_json_member(obj, "person", &v)) {
        if (!(pp = kl_json_str(&v))) goto bad;
    } else {
        pp = strdup("");
        if (!pp) goto bad;
    }
    if (kl_json_member(obj, "tool", &v)) {
        if (!(tl = kl_json_str(&v))) goto bad;
    } else {
        tl = strdup("");
        if (!tl) goto bad;
    }
    if (role) *role = r; else free(r);
    if (text) *text = t; else free(t);
    if (ts) *ts = stamp;
    if (person) *person = pp; else free(pp);
    if (tool) *tool = tl; else free(tl);
    return 0;
bad:
    free(r); free(t); free(pp); free(tl);
    return -1;
}

static int parse_line(const char *line, char **role, char **text,
                      long long *ts) {
    return parse_line_ex(line, role, text, ts, NULL, NULL);
}

static int read_at_ex(FILE *f, long off, char **role, char **text,
                      long long *ts, char **person, char **tool) {
    char *line = NULL;
    size_t cap = 0;
    if (kl_file_seek(f, off, SEEK_SET) != 0) return -1;
    long got = kl_file_getline(&line, &cap, f);
    if (got < 0) { free(line); return -1; }
    int rc = parse_line_ex(line, role, text, ts, person, tool);
    free(line);
    return rc;
}

static int read_at(FILE *f, long off, char **role, char **text,
                   long long *ts) {
    return read_at_ex(f, off, role, text, ts, NULL, NULL);
}

int slog_visible_back(const SessionLog *l, int back) {
    if (!l || !l->path || back < 0 || l->n <= 0) return -1;
    FILE *f = fopen(l->path, "rb");
    if (!f) return -1;
    int cap = back + 1;
    int *ring = malloc(sizeof(int) * (size_t)cap);
    if (!ring) { fclose(f); return -1; }
    char *line = NULL;
    size_t lc = 0;
    long long seen = 0;
    int idx = 0, rc = -1;
    for (;;) {
        if (idx >= l->n) break;
        long got = kl_file_getline(&line, &lc, f);
        if (got < 0) break;
        if (got == 0) continue;
        if (line[got - 1] != '\n') break;
        if (!line_is_internal(line)) {
            ring[seen % cap] = idx;
            seen++;
        }
        idx++;
    }
    free(line);
    fclose(f);
    if (seen > back)
        rc = ring[(seen - 1 - (long long)back) % cap];
    free(ring);
    return rc;
}

int slog_read_ts(SessionLog *l, int i, char **role, char **text,
                 long long *ts) {
    if (role) *role = NULL;
    if (text) *text = NULL;
    if (ts) *ts = 0;
    if (!l || i < 0 || i >= l->n) return -1;
    FILE *f = fopen(l->path, "rb");
    if (!f) return -1;
    int rc = read_at(f, l->off[i], role, text, ts);
    fclose(f);
    return rc;
}

int slog_read(SessionLog *l, int i, char **role, char **text) {
    return slog_read_ts(l, i, role, text, NULL);
}

int slog_each(SessionLog *l, int from, int to, SlogVisit fn, void *ctx) {
    if (!l || !fn) return -1;
    if (from < 0) from = 0;
    if (to < 0 || to > l->n) to = l->n;
    if (from >= to) return 0;
    FILE *f = fopen(l->path, "rb");
    if (!f) return -1;
    int rc = 0;
    for (int i = from; i < to; i++) {
        char *role = NULL, *text = NULL;
        if (read_at(f, l->off[i], &role, &text, NULL) != 0) { rc = -1; break; }
        int stop = fn(ctx, role, text);
        free(role);
        free(text);
        if (stop) break;
    }
    fclose(f);
    return rc;
}

int slog_scan_file_ex(const char *path, SlogScanVisitEx fn, void *ctx) {
    if (!path || !*path || !fn) return -1;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    char *line = NULL;
    size_t lc = 0;
    int idx = 0, rc = 0;
    for (;;) {
        long long at = kl_file_tell(f);
        if (at < 0 || at > LONG_MAX) { rc = -1; break; }
        long got = kl_file_getline(&line, &lc, f);
        if (got < 0) break;
        if (got == 0) continue;
        if (line[got - 1] != '\n') break;   // torn final line: not a record
        char *role = NULL, *text = NULL, *person = NULL, *tool = NULL;
        long long ts = 0;
        int ok = parse_line_ex(line, &role, &text, &ts, &person, &tool) == 0;
        int stop = 0;
        if (ok)
            stop = fn(ctx, idx, role, text, ts, (long long)at,
                      person ? person : "", tool ? tool : "");
        free(role);
        free(text);
        free(person);
        free(tool);
        idx++;
        if (stop) break;
    }
    free(line);
    fclose(f);
    return rc;
}

int slog_scan_file(const char *path, SlogScanVisit fn, void *ctx) {
    if (!path || !*path || !fn) return -1;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    char *line = NULL;
    size_t lc = 0;
    int idx = 0, rc = 0;
    for (;;) {
        long long at = kl_file_tell(f);
        if (at < 0 || at > LONG_MAX) { rc = -1; break; }
        long got = kl_file_getline(&line, &lc, f);
        if (got < 0) break;
        if (got == 0) continue;
        if (line[got - 1] != '\n') break;
        char *role = NULL, *text = NULL;
        long long ts = 0;
        int ok = parse_line(line, &role, &text, &ts) == 0;
        int stop = 0;
        if (ok) stop = fn(ctx, idx, role, text, ts, (long long)at);
        free(role);
        free(text);
        idx++;
        if (stop) break;
    }
    free(line);
    fclose(f);
    return rc;
}

int slog_read_offset_ex(const char *path, long long off, char **role,
                        char **text, long long *ts, char **person,
                        char **tool) {
    if (role) *role = NULL;
    if (text) *text = NULL;
    if (ts) *ts = 0;
    if (person) *person = NULL;
    if (tool) *tool = NULL;
    if (!path || !*path || off < 0 || off > LONG_MAX) return -1;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    int rc = read_at_ex(f, (long)off, role, text, ts, person, tool);
    fclose(f);
    return rc;
}

int slog_read_offset(const char *path, long long off, char **role,
                     char **text, long long *ts) {
    return slog_read_offset_ex(path, off, role, text, ts, NULL, NULL);
}
