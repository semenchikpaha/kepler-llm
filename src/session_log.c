// session_log.c — append-only JSON Lines journal for one chat session.
#define _POSIX_C_SOURCE 200809L

#include "session_log.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

struct SessionLog {
    FILE *fp;            // append handle, NULL after a write failure or close
    char *path;
    long *off;           // byte offset of every record
    int n, cap;
    int broken;
};

static void json_escape(FILE *f, const char *s) {
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        switch (*p) {
        case '"':  fputs("\\\"", f); break;
        case '\\': fputs("\\\\", f); break;
        case '\n': fputs("\\n", f); break;
        case '\r': fputs("\\r", f); break;
        case '\t': fputs("\\t", f); break;
        default:
            if (*p < 0x20) fprintf(f, "\\u%04x", *p);
            else fputc(*p, f);
        }
    }
}

void slog_json_escape(FILE *f, const char *s) { json_escape(f, s); }

static const char *default_dir(void) {
    const char *d = getenv("KLLM_CHAT_LOG_DIR");
    if (d && *d) return d;
    static char buf[PATH_MAX];
    const char *xdg = getenv("XDG_DATA_HOME");
    if (xdg && *xdg)
        snprintf(buf, sizeof buf, "%s/kepler/sessions", xdg);
    else {
        const char *home = getenv("HOME");
        if (!home || !*home) return NULL;
        snprintf(buf, sizeof buf, "%s/.local/share/kepler/sessions", home);
    }
    return buf;
}

// mkdir -p with private permissions; every component is attempted and an
// existing one is fine, so the data dir's parents do not have to exist yet.
static int make_dirs(const char *dir) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s", dir);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(tmp, 0700) != 0 && errno != EEXIST) return -1;
        *p = '/';
    }
    if (mkdir(tmp, 0700) != 0 && errno != EEXIST) return -1;
    return 0;
}

SessionLog *slog_open(const char *dir) {
    if (!dir) dir = default_dir();
    if (!dir || make_dirs(dir) != 0) return NULL;

    SessionLog *l = calloc(1, sizeof *l);
    if (!l) return NULL;
    char path[PATH_MAX];
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    snprintf(path, sizeof path, "%s/chat-%04d%02d%02d-%02d%02d%02d-%ld.jsonl",
             dir, tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec, (long)getpid());

    l->path = strdup(path);
    if (!l->path) { free(l); return NULL; }
    int fd = open(path, O_CREAT | O_WRONLY | O_APPEND, 0600);
    if (fd < 0) { free(l->path); free(l); return NULL; }
    l->fp = fdopen(fd, "a");
    if (!l->fp) { close(fd); unlink(path); free(l->path); free(l); return NULL; }
    if (ftello(l->fp) < 0) l->broken = 1;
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

int slog_append(SessionLog *l, const char *role, const char *text) {
    if (!l || l->broken || !l->fp) return -1;
    off_t at = ftello(l->fp);
    if (at < 0 || at > LONG_MAX) { l->broken = 1; return -1; }
    fputs("{\"role\":\"", l->fp);
    json_escape(l->fp, role ? role : "");
    fputs("\",\"content\":\"", l->fp);
    json_escape(l->fp, text ? text : "");
    fputs("\"}\n", l->fp);
    if (fflush(l->fp) != 0) {
        l->broken = 1;
        fclose(l->fp);
        l->fp = NULL;
        return -1;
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
    return 0;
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

// Parse one line of our own format:
//   {"role":"...","content":"..."}
static int parse_line(const char *line, char **role, char **text) {
    const char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    if (strncmp(p, "{\"role\":\"", 9) != 0) return -1;
    p += 9;
    const char *re = p;
    while (*re && *re != '"') re += (*re == '\\' && re[1]) ? 2 : 1;
    if (!*re || strncmp(re, "\",\"content\":\"", 13) != 0) return -1;
    const char *ce = re + 13;
    const char *te = ce;
    for (;;) {
        if (!*te) return -1;
        if (*te == '\\' && te[1]) { te += 2; continue; }
        if (*te == '"' && te[1] == '}') {
            const char *q = te + 2;
            while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
            if (!*q) break;
        }
        te++;
    }
    size_t rn = (size_t)(re - p), tn = (size_t)(te - ce);
    char *r = malloc(rn + 1), *t = malloc(tn + 1);
    if (!r || !t) { free(r); free(t); return -1; }
    json_unescape(p, re, r);
    json_unescape(ce, te, t);
    *role = r;
    *text = t;
    return 0;
}

static int read_at(FILE *f, long off, char **role, char **text) {
    char *line = NULL;
    size_t cap = 0;
    if (fseeko(f, (off_t)off, SEEK_SET) != 0) return -1;
    ssize_t got = getline(&line, &cap, f);
    if (got < 0) { free(line); return -1; }
    int rc = parse_line(line, role, text);
    free(line);
    return rc;
}

int slog_read(SessionLog *l, int i, char **role, char **text) {
    if (role) *role = NULL;
    if (text) *text = NULL;
    if (!l || i < 0 || i >= l->n) return -1;
    FILE *f = fopen(l->path, "r");
    if (!f) return -1;
    int rc = read_at(f, l->off[i], role, text);
    fclose(f);
    return rc;
}

int slog_each(SessionLog *l, int from, int to, SlogVisit fn, void *ctx) {
    if (!l || !fn) return -1;
    if (from < 0) from = 0;
    if (to < 0 || to > l->n) to = l->n;
    if (from >= to) return 0;
    FILE *f = fopen(l->path, "r");
    if (!f) return -1;
    int rc = 0;
    for (int i = from; i < to; i++) {
        char *role = NULL, *text = NULL;
        if (read_at(f, l->off[i], &role, &text) != 0) { rc = -1; break; }
        int stop = fn(ctx, role, text);
        free(role);
        free(text);
        if (stop) break;
    }
    fclose(f);
    return rc;
}
