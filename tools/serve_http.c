// serve_http.c — sockets, HTTP parsing and the minimal JSON reader used
// by serve.c. Split out so the endpoint logic stays readable.
#include "serve_http.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <poll.h>
#include <time.h>

// ---- growing buffer helpers ----
#define BUF_ENSURE(b, n, cap) do { \
    if ((n) >= (cap)) { \
        (cap) = (cap) ? (cap) * 2 : 64; \
        while ((n) >= (cap)) (cap) *= 2; \
        (b) = realloc((b), (cap)); \
        if (!(b)) { /* oom */ } \
    } \
} while (0)
#define BUF_C(b, n, cap, c) do { \
    BUF_ENSURE(b, (n) + 1, cap); \
    if (!(b)) return -1; \
    (b)[(n)++] = (c); \
} while (0)
#define BUF_S(b, n, cap, s) do { \
    const char *_p = (s); size_t _m = strlen(_p); \
    BUF_ENSURE(b, (n) + _m, cap); \
    if (!(b)) return -1; \
    memcpy((b) + (n), _p, _m); (n) += _m; \
} while (0)

// ---- minimal JSON output ----
int json_escape_cat(char **b, size_t *n, size_t *cap, const char *s) {
    char *buf = *b;
    size_t nn = *n, c = *cap;
    for (const char *p = s; *p; p++) {
        unsigned char cc = (unsigned char)*p;
        switch (cc) {
        case '"':   BUF_S(buf, nn, c, "\\\""); break;
        case '\\':  BUF_S(buf, nn, c, "\\\\"); break;
        case '\n':  BUF_S(buf, nn, c, "\\n"); break;
        case '\r':  BUF_S(buf, nn, c, "\\r"); break;
        case '\t':  BUF_S(buf, nn, c, "\\t"); break;
        case '\b':  BUF_S(buf, nn, c, "\\b"); break;
        case '\f':  BUF_S(buf, nn, c, "\\f"); break;
        default:
            if (cc < 0x20) { char t[8]; snprintf(t, sizeof t, "\\u%04x", cc); BUF_S(buf, nn, c, t); break; }
            BUF_C(buf, nn, c, (char)cc); break;
        }
    }
    *b = buf;
    *n = nn;
    *cap = c;
    return 0;
}

// ---- socket helpers ----
int swrite(int fd, const char *s, size_t n) {
    size_t w = 0;
    while (w < n) {
        ssize_t r = write(fd, s + w, n - w);
        if (r <= 0) return -1;
        w += (size_t)r;
    }
    return 0;
}
int swrite_s(int fd, const char *s) { return swrite(fd, s, strlen(s)); }

int http_reply(int fd, int code, const char *status, const char *body) {
    g_status = code;
    char head[512];
    int h = snprintf(head, sizeof head,
        "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
        code, status, strlen(body));
    if (h < 0) return -1;
    if (swrite_s(fd, head)) return -1;
    return swrite(fd, body, strlen(body));
}

// JSON error body with the message escaped. Used where the reason is known
// (a failed generation names the buffer or context that ran out, not just
// "generation failed"), so clients can show something actionable.
int reply_error(int fd, int code, const char *reason, const char *msg) {
    char esc[512];
    size_t k = 0;
    for (const char *p = msg ? msg : ""; *p && k + 6 < sizeof esc; p++) {
        unsigned char ch = (unsigned char)*p;
        if (ch == '"' || ch == '\\') { esc[k++] = '\\'; esc[k++] = (char)ch; }
        else if (ch == '\n')          { esc[k++] = '\\'; esc[k++] = 'n'; }
        else if (ch == '\r' || ch == '\t') esc[k++] = ' ';
        else if (ch < 0x20)           esc[k++] = '?';
        else                          esc[k++] = (char)ch;
    }
    esc[k] = 0;
    char body[600];
    snprintf(body, sizeof body, "{\"error\":\"%s\"}\n", esc);
    return http_reply(fd, code, reason, body);
}


// ---- minimal JSON input ----

static int j_ws(J *j) { while (j->s < j->end && (*j->s == ' ' || *j->s == '\t' || *j->s == '\r' || *j->s == '\n')) j->s++; return 0; }
int j_peek(J *j) { j_ws(j); return j->s < j->end ? (unsigned char)*j->s : -1; }
int j_next(J *j) { j_ws(j); return j->s < j->end ? (unsigned char)*j->s++ : -1; }

// skip one JSON value, leaving j->s just past it
void j_skip(J *j) {
    int c = j_peek(j);
    if (c == '"') { j->s++; while (j->s < j->end) { char ch = *j->s++; if (ch == '"') break; if (ch == '\\' && j->s < j->end) j->s++; } return; }
    if (c == '{') { int d = 1; j->s++;
        while (j->s < j->end && d) { char ch = *j->s++;
            if (ch == '{') d++; else if (ch == '}') d--;
            else if (ch == '"') { while (j->s < j->end) { char c2 = *j->s++; if (c2 == '"') break; if (c2 == '\\' && j->s < j->end) j->s++; } }
            else if (ch == '\\' && j->s < j->end) j->s++; } return; }
    if (c == '[') { int d = 1; j->s++;
        while (j->s < j->end && d) { char ch = *j->s++;
            if (ch == '[') d++; else if (ch == ']') d--;
            else if (ch == '"') { while (j->s < j->end) { char c2 = *j->s++; if (c2 == '"') break; if (c2 == '\\' && j->s < j->end) j->s++; } }
            else if (ch == '\\' && j->s < j->end) j->s++; } return; }
    while (j->s < j->end) { char ch = *j->s;
        if (ch == ',' || ch == '}' || ch == ']' || ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') break;
        j->s++; }
}

char *j_str(J *j) {
    if (j_next(j) != '"') return NULL;
    char *b = NULL; size_t n = 0, cap = 0;
    while (j->s < j->end) {
        char c = *j->s++;
        if (c == '"') break;
        if (c == '\\') {
            if (j->s >= j->end) break;   // trailing backslash: malformed JSON
            char e = *j->s++;
            if (e == '"') c = '"'; else if (e == '\\') c = '\\'; else if (e == '/') c = '/';
            else if (e == 'b') c = '\b'; else if (e == 'f') c = '\f'; else if (e == 'n') c = '\n';
            else if (e == 'r') c = '\r'; else if (e == 't') c = '\t';
            else if (e == 'u') {
                unsigned int cp = 0;
                if (j->s + 4 > j->end) { free(b); return NULL; }
                char hb[5]; memcpy(hb, j->s, 4); hb[4] = 0; j->s += 4;
                cp = (unsigned int)strtoul(hb, NULL, 16);
                if (cp < 0x80) {
                    if (n + 1 > cap) { cap = n + 1; b = realloc(b, cap); if (!b) return NULL; }
                    b[n++] = (char)cp; continue;
                }
                else if (cp < 0x800) {
                    if (n + 2 > cap) { cap = n + 2; b = realloc(b, cap); if (!b) return NULL; }
                    b[n++] = (char)(0xC0 | (cp >> 6)); b[n++] = (char)(0x80 | (cp & 0x3F)); continue;
                } else if ((cp < 0xD800 || cp >= 0xE000) && cp < 0x110000) {
                    if (n + 3 > cap) { cap = n + 3; b = realloc(b, cap); if (!b) return NULL; }
                    b[n++] = (char)(0xE0 | (cp >> 12)); b[n++] = (char)(0x80 | ((cp >> 6) & 0x3F)); b[n++] = (char)(0x80 | (cp & 0x3F)); continue;
                } else { c = '?'; }
            }
        }
        if (n + 1 > cap) { cap = n + 1; b = realloc(b, cap); if (!b) return NULL; }
        b[n++] = c;
    }
    if (n + 1 > cap) { cap = n + 1; b = realloc(b, cap); }
    if (!b) { b = malloc(1); if (!b) return NULL; n = 0; }
    b[n] = 0;
    return b;
}

// Copy a raw JSON span verbatim (used to replay argument values).
char *j_span_dup(const char *s, size_t n) {
    char *r = malloc(n + 1);
    if (!r) return NULL;
    memcpy(r, s, n);
    r[n] = 0;
    return r;
}
// find key in object; `obj` is not advanced, so repeated lookups work
int j_find_key(const J *obj, const char *key, J *val) {
    J j = *obj;
    if (j_next(&j) != '{') return -1;
    while (j.s < j.end) {
        int c = j_peek(&j);
        if (c == '}') { j.s++; return -1; }
        if (c == ',') { j.s++; continue; }
        char *k = j_str(&j);
        if (!k) return -1;
        if (j_next(&j) != ':') { free(k); return -1; }
        int match = !strcmp(k, key);
        free(k);
        if (match) {
            val->s = j.s; val->end = j.end;
            j_skip(&j);
            val->end = j.s;
            return 0;
        }
        j_skip(&j);
    }
    return -1;
}

int j_get_str(const J *j, const char *key, char **out) {
    J v; if (j_find_key(j, key, &v)) return -1;
    *out = j_str(&v); return *out ? 0 : -1;
}
double j_get_num(const J *j, const char *key, double def) {
    J v; if (j_find_key(j, key, &v)) return def;
    int c = j_peek(&v);
    if (c != '-' && (c < '0' || c > '9')) return def;
    return strtod(v.s, NULL);
}
// Constrained JSON output, Ollama style ("format":"json") or OpenAI style
// (response_format:{"type":"json_object"}). Schema objects are rejected: the
// grammar here is the generic JSON language, not a per-request schema.
int j_get_json_format(const J *j, int *unsupported) {
    *unsupported = 0;
    J v;
    if (!j_find_key(j, "format", &v)) {
        int c = j_peek(&v);
        if (c == '"') { char *s = j_str(&v); int r = s && !strcmp(s, "json"); free(s); return r; }
        if (c == '{' || c == '[') { *unsupported = 1; return 0; }
    }
    if (!j_find_key(j, "response_format", &v)) {
        J t;
        if (!j_find_key(&v, "type", &t)) {
            char *s = j_str(&t);
            int r = s && !strcmp(s, "json_object");
            free(s);
            return r;
        }
    }
    return 0;
}

int j_get_bool(const J *j, const char *key, int def) {
    J v; if (j_find_key(j, key, &v)) return def;
    int c = j_peek(&v);
    if (c == 't') return 1;
    if (c == 'f') return 0;
    return def;
}


// array helpers
int j_arr_next(J *arr, J *elem) {
    int c = j_peek(arr);
    if (c == '[') { arr->s++; c = j_peek(arr); }
    if (c == ']') { arr->s++; return -1; }
    if (c == ',') arr->s++;
    elem->s = arr->s;
    j_skip(arr);
    elem->end = arr->s;
    return 0;
}
char *j_arr_str_next(J *arr) {
    J e; if (j_arr_next(arr, &e)) return NULL;
    J t = e; return j_str(&t);
}

// ---- HTTP ----
// Total header/body budgets, not per-read: a client that dribbles a byte every
// few seconds still has to finish within the deadline. The env overrides exist
// so the stress test does not wait 30/120 s.
static int env_seconds(const char *name, int def) {
    const char *v = getenv(name);
    if (!v || !*v) return def;
    int n = atoi(v);
    return n > 0 ? n : def;
}

int read_header(int fd, char *buf, size_t cap) {
    size_t n = 0;
    time_t deadline = time(NULL) + env_seconds("KLLM_HEADER_TIMEOUT", 30);
    while (n + 3 < cap) {
        if (time(NULL) > deadline) return -1;
        char c;
        if (read(fd, &c, 1) <= 0) return -1;
        buf[n++] = c;
        if (n >= 4 && memcmp(buf + n - 4, "\r\n\r\n", 4) == 0) { buf[n] = 0; return (int)n; }
    }
    return -1;
}
#define SERVE_MAX_BODY (64u << 20)   // same ceiling as the engine front-end

int get_content_length(const char *head) {
    const char *p = strcasestr(head, "content-length:");
    if (!p) return 0;
    p += 15;
    while (*p == ' ') p++;
    char *end = NULL;
    long v = strtol(p, &end, 10);
    if (end == p || v < 0 || (unsigned long)v > SERVE_MAX_BODY) return -1;
    return (int)v;
}
int parse_req_line(const char *head, int *method, char *path, size_t pathsz) {
    const char *p = head;
    while (*p == ' ') p++;
    if (!strncmp(p, "GET ", 4)) { *method = 0; p += 4; }
    else if (!strncmp(p, "POST ", 5)) { *method = 1; p += 5; }
    else { *method = -1; return -1; }
    size_t i = 0;
    while (*p && *p != ' ' && i + 1 < pathsz) path[i++] = *p++;
    path[i] = 0;
    return 0;
}
int read_body(int fd, char **buf, size_t *len, size_t cl) {
    if (cl > SERVE_MAX_BODY) return -1;
    char *b = malloc(cl + 1);          // always NUL-terminated for the JSON parsers
    if (!b) return -1;
    size_t got = 0;
    time_t deadline = time(NULL) + env_seconds("KLLM_BODY_TIMEOUT", 120);
    while (got < cl) {
        if (time(NULL) > deadline) { free(b); return -1; }
        ssize_t r = read(fd, b + got, cl - got);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            free(b);
            return -1;                 // client hung up mid-body
        }
        got += (size_t)r;
    }
    b[got] = 0;
    *buf = b; *len = got;
    return 0;
}

