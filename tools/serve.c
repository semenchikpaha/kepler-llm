// serve.c — Ollama- and OpenAI-compatible HTTP server for kepler-llm.
// Endpoints: /api/version, /api/tags, /api/ps, /api/generate, /api/chat
// (NDJSON streaming), /v1/models, /v1/chat/completions (SSE), /api/embed,
// /api/embeddings, /v1/embeddings.
// Optional JSON grammar for structured output. Single global runtime, one
// connection at a time.
#include "runtime.h"
#include "think.h"
#include "jsongram.h"
#include "config.h"
#include "sampler.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <time.h>
#include <stdarg.h>
#include <math.h>
#include <limits.h>

#ifndef PORT
#define PORT 11434
#endif

static Runtime *g_rt = NULL;
static const char *g_model_name = "qwen3.5-0.8b";
static int g_ctx = 8192;
static volatile int g_done = 0;
static int g_status = 0;             // HTTP status of the last reply, for logs

// Prefix snapshots: for a batch whose requests share a long header (system
// prompt + few-shot examples), the header is prefilled once and its KV +
// recurrent state is restored for the following rows instead of recomputed.
// A handful are kept so alternating prompt families still hit. The blobs live
// in host RAM (a few tens of MB each), so VRAM is untouched.
#define SNAP_MAX 4
#define SNAP_MIN 8            // ignore prefixes shorter than this
static RtSnap *g_snap[SNAP_MAX];
static int g_snap_used[SNAP_MAX];

static int snap_find(const int *ids, int n) {
    int best = -1, blen = 0;
    for (int i = 0; i < SNAP_MAX; i++) {
        if (!g_snap[i]) continue;
        int l = rt_snapshot_match(g_snap[i], ids, n);
        if (l > blen) { blen = l; best = i; }
    }
    return best;
}

static void snap_put(RtSnap *s) {
    if (!s) return;
    int slot = 0;
    for (int i = 0; i < SNAP_MAX; i++)
        if (!g_snap[i]) { slot = i; goto store; }
    slot = 0;
    for (int i = 1; i < SNAP_MAX; i++)
        if (g_snap_used[i] < g_snap_used[slot]) slot = i;
    rt_snapshot_free(g_snap[slot]);
store:
    g_snap[slot] = s;
    g_snap_used[slot] = 1;
    for (int i = 0; i < SNAP_MAX; i++) if (g_snap[i] != s) g_snap_used[i]++;
}

static uint64_t now_ns(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void iso8601(char *buf, size_t cap) {
    time_t t = time(NULL);
    struct tm *g = gmtime(&t);
    strftime(buf, cap, "%Y-%m-%dT%H:%M:%SZ", g);
}

static void handle_signal(int s) { (void)s; g_done = 1; }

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
static int json_escape_cat(char **b, size_t *n, size_t *cap, const char *s) {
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
static int swrite(int fd, const char *s, size_t n) {
    size_t w = 0;
    while (w < n) {
        ssize_t r = write(fd, s + w, n - w);
        if (r <= 0) return -1;
        w += (size_t)r;
    }
    return 0;
}
static int swrite_s(int fd, const char *s) { return swrite(fd, s, strlen(s)); }

static int http_reply(int fd, int code, const char *status, const char *body) {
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
static int reply_error(int fd, int code, const char *reason, const char *msg) {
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

static int http_stream_start(int fd) {
    int rc = swrite_s(fd,
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/x-ndjson\r\n"
        "Connection: close\r\n\r\n");
    if (!rc) g_status = 200;
    return rc;
}

// Think/session splitter: separates reasoning from the final answer, like Ollama.
// answer, like Ollama. Streaming emits thinking chunks first, then content.
typedef struct {
    int state;   // 0 = before think, 1 = in think, 2 = after think
    char buf[128];
    int blen;
} ThinkSplit;

static void think_reset(ThinkSplit *ts) {
    ts->state = 0; ts->blen = 0;
}

// Feed one generated piece. Calls cb_think / cb_content with the routed bytes.
// Think-tags are consumed and never emitted.
// The tokenizer emits these as single whole tokens, so each piece is classified
// atomically; no cross-piece scanning is needed.
static void think_feed(ThinkSplit *ts, const char *s, int len,
                       void (*cb_think)(void*, const char*, int),
                       void (*cb_content)(void*, const char*, int), void *ctx) {
    if (think_is_open(s, len)) {
        ts->state = 1;
        return;
    }
    if (think_is_close(s, len)) {
        ts->state = 2;
        return;
    }
    if (ts->state == 1) cb_think(ctx, s, len);
    else                cb_content(ctx, s, len);
}


typedef struct {
    int fd, chat, wire_oai;
    int aborted;                 // client closed the socket: stop generating
    const char *model, *created;
    const char *oai_id;
    long oai_ts;
} SinkCtx;

static int oai_chunk(int fd, const char *model, const char *id, long created,
                     const char *piece, int first, const char *finish);
static int ndjson_chunk(int fd, int chat, const char *model, const char *created,
                        const char *content, const char *thinking, int done, const char *reason,
                        int eval_count, uint64_t eval_ns,
                        int prompt_count, uint64_t prompt_ns, int cached);

static void sink_think(void *ctx, const char *s, int len) {
    SinkCtx *c = ctx;
    if (c->wire_oai) return; // OpenAI chat.completions has no thinking field
    char *buf = malloc((size_t)len + 1);
    if (!buf) return;
    memcpy(buf, s, (size_t)len); buf[len] = 0;
    if (ndjson_chunk(c->fd, c->chat, c->model, c->created, NULL, buf, 0, NULL,
                     0, 0, 0, 0, 0))
        c->aborted = 1;
    free(buf);
}

static void sink_content(void *ctx, const char *s, int len) {
    SinkCtx *c = ctx;
    char *buf = malloc((size_t)len + 1);
    if (!buf) return;
    memcpy(buf, s, (size_t)len); buf[len] = 0;
    if (c->wire_oai) {
        if (oai_chunk(c->fd, c->model, c->oai_id, c->oai_ts, buf, 0, NULL))
            c->aborted = 1;
    } else {
        if (ndjson_chunk(c->fd, c->chat, c->model, c->created, buf, NULL, 0, NULL,
                         0, 0, 0, 0, 0))
            c->aborted = 1;
    }
    free(buf);
}

// Split a finished generation into thinking + final content. Returns freshly
// allocated strings (caller frees); either may be NULL.
// Открывающий тег  think уже есть в промпте (шаблоне), поэтому в сгенерированном
// тексте ищем закрывающий  answer: всё до него — thinking, после — ответ.
static void split_think(const char *resp, int assume_open,
                        char **thinking_out, char **content_out) {
    think_split_final_ex(resp, assume_open, thinking_out, content_out);
}

static int ndjson_chunk(int fd, int chat, const char *model, const char *created,
                        const char *content, const char *thinking, int done, const char *reason,
                        int eval_count, uint64_t eval_ns,
                        int prompt_count, uint64_t prompt_ns, int cached) {
    char *b = NULL; size_t n = 0, cap = 0;
    char tmp[32];
    BUF_S(b, n, cap, "{\"model\":\"");
    json_escape_cat(&b, &n, &cap, model ? model : "");
    BUF_S(b, n, cap, "\",\"created_at\":\"");
    BUF_S(b, n, cap, created);
    if (chat) {
        BUF_S(b, n, cap, "\",\"message\":{\"role\":\"assistant\"");
        if (thinking) {
            BUF_S(b, n, cap, ",\"thinking\":\"");
            json_escape_cat(&b, &n, &cap, thinking);
            BUF_S(b, n, cap, "\"");
        }
        BUF_S(b, n, cap, ",\"content\":\"");
        json_escape_cat(&b, &n, &cap, content ? content : "");
        BUF_S(b, n, cap, "\"}");
    } else {
        BUF_S(b, n, cap, "\",\"response\":\"");
        json_escape_cat(&b, &n, &cap, content ? content : "");
        BUF_S(b, n, cap, "\"");
        if (thinking) {
            BUF_S(b, n, cap, ",\"thinking\":\"");
            json_escape_cat(&b, &n, &cap, thinking);
            BUF_S(b, n, cap, "\"");
        }
    }
    BUF_S(b, n, cap, ",\"done\":");
    BUF_S(b, n, cap, done ? "true" : "false");
    if (done && reason) {
        BUF_S(b, n, cap, ",\"done_reason\":\"");
        BUF_S(b, n, cap, reason);
        BUF_S(b, n, cap, "\"");
    }
    BUF_S(b, n, cap, ",\"eval_count\":");
    snprintf(tmp, sizeof tmp, "%d", eval_count); BUF_S(b, n, cap, tmp);
    BUF_S(b, n, cap, ",\"eval_duration\":");
    snprintf(tmp, sizeof tmp, "%llu", (unsigned long long)eval_ns); BUF_S(b, n, cap, tmp);
    BUF_S(b, n, cap, ",\"prompt_eval_count\":");
    snprintf(tmp, sizeof tmp, "%d", prompt_count); BUF_S(b, n, cap, tmp);
    BUF_S(b, n, cap, ",\"prompt_eval_duration\":");
    snprintf(tmp, sizeof tmp, "%llu", (unsigned long long)prompt_ns); BUF_S(b, n, cap, tmp);
    BUF_S(b, n, cap, ",\"cached_tokens\":");
    snprintf(tmp, sizeof tmp, "%d", cached); BUF_S(b, n, cap, tmp);
    BUF_S(b, n, cap, "}\n");
    int w = swrite(fd, b, n);
    free(b);
    return w;
}

// ---- minimal JSON input ----
typedef struct { const char *s, *end; } J;

static int j_ws(J *j) { while (j->s < j->end && (*j->s == ' ' || *j->s == '\t' || *j->s == '\r' || *j->s == '\n')) j->s++; return 0; }
static int j_peek(J *j) { j_ws(j); return j->s < j->end ? (unsigned char)*j->s : -1; }
static int j_next(J *j) { j_ws(j); return j->s < j->end ? (unsigned char)*j->s++ : -1; }

// skip one JSON value, leaving j->s just past it
static void j_skip(J *j) {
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

static char *j_str(J *j) {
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

// find key in object; `obj` is not advanced, so repeated lookups work
static int j_find_key(const J *obj, const char *key, J *val) {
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

static int j_get_str(const J *j, const char *key, char **out) {
    J v; if (j_find_key(j, key, &v)) return -1;
    *out = j_str(&v); return *out ? 0 : -1;
}
static double j_get_num(const J *j, const char *key, double def) {
    J v; if (j_find_key(j, key, &v)) return def;
    int c = j_peek(&v);
    if (c != '-' && (c < '0' || c > '9')) return def;
    return strtod(v.s, NULL);
}
// Constrained JSON output, Ollama style ("format":"json") or OpenAI style
// (response_format:{"type":"json_object"}). Schema objects are rejected: the
// grammar here is the generic JSON language, not a per-request schema.
static int j_get_json_format(const J *j, int *unsupported) {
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

// One complete top-level object/array, no trailing garbage. Without this the
// tolerant j_get_* helpers read garbage as empty defaults and answer 200 with
// an empty prompt.
static int json_body_bad(const char *body, size_t len) {
    if (!body || !len || len > (size_t)INT_MAX) return 1;
    JsonGram g;
    jgram_reset_object(&g);
    if (jgram_feed(&g, (const unsigned char *)body, (int)len)) return 1;
    return !jgram_complete(&g);
}

static int j_get_bool(const J *j, const char *key, int def) {
    J v; if (j_find_key(j, key, &v)) return def;
    int c = j_peek(&v);
    if (c == 't') return 1;
    if (c == 'f') return 0;
    return def;
}

// {"logit_bias":{"1234":5.0,"Paris":-2}} — numeric keys are token ids,
// non-numeric keys are encoded to ids. Bias is applied before top-k, so a
// large positive value can lift an otherwise unlikely token into the window.
#define SP_MAX_BIAS 256
static int j_get_logit_bias(const J *j, int *ids, float *vals, int max) {
    J v;
    int n = 0;
    if (j_find_key(j, "logit_bias", &v)) return 0;
    if (j_next(&v) != '{') return 0;
    while (v.s < v.end) {
        int c = j_peek(&v);
        if (c == '}') { v.s++; break; }
        if (c == ',') { v.s++; continue; }
        char *k = j_str(&v);
        if (!k) break;
        if (j_next(&v) != ':') { free(k); break; }
        int c2 = j_peek(&v);
        if (c2 != '-' && (c2 < '0' || c2 > '9')) { free(k); j_skip(&v); continue; }
        float b = strtof(v.s, NULL);
        j_skip(&v);
        char *ep = NULL;
        long id = strtol(k, &ep, 10);
        if (*k && ep && *ep == 0 && id >= 0) {
            if (n < max) { ids[n] = (int)id; vals[n] = b; n++; }
        } else {
            int tmp[16];
            int nt = rt_encode(g_rt, k, tmp, 16);
            for (int i = 0; i < nt && n < max; i++) { ids[n] = tmp[i]; vals[n] = b; n++; }
        }
        free(k);
    }
    return n;
}

// array helpers
static int j_arr_next(J *arr, J *elem) {
    int c = j_peek(arr);
    if (c == '[') { arr->s++; c = j_peek(arr); }
    if (c == ']') { arr->s++; return -1; }
    if (c == ',') arr->s++;
    elem->s = arr->s;
    j_skip(arr);
    elem->end = arr->s;
    return 0;
}
static char *j_arr_str_next(J *arr) {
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

static int read_header(int fd, char *buf, size_t cap) {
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

static int get_content_length(const char *head) {
    const char *p = strcasestr(head, "content-length:");
    if (!p) return 0;
    p += 15;
    while (*p == ' ') p++;
    char *end = NULL;
    long v = strtol(p, &end, 10);
    if (end == p || v < 0 || (unsigned long)v > SERVE_MAX_BODY) return -1;
    return (int)v;
}
static int parse_req_line(const char *head, int *method, char *path, size_t pathsz) {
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
static int read_body(int fd, char **buf, size_t *len, size_t cl) {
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

static int has_stop(char *resp, size_t len, char **stop, int nstop) {
    for (int i = 0; i < nstop; i++) {
        size_t sl = strlen(stop[i]);
        if (sl && len >= sl && !memcmp(resp + len - sl, stop[i], sl)) return i;
    }
    return -1;
}

// ---- OpenAI-compatible wire format (/v1/chat/completions) ----
static long unix_now(void) { return (long)time(NULL); }

static int oai_sse_start(int fd) {
    int rc = swrite_s(fd, "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Cache-Control: no-cache\r\nConnection: close\r\n\r\n");
    if (!rc) g_status = 200;
    return rc;
}

static int oai_chunk(int fd, const char *model, const char *id, long created,
                     const char *piece, int first, const char *finish) {
    char *b = NULL; size_t n = 0, cap = 0; char tmp[64];
    BUF_S(b, n, cap, "data: {\"id\":\"chatcmpl-");
    BUF_S(b, n, cap, id);
    BUF_S(b, n, cap, "\",\"object\":\"chat.completion.chunk\",\"created\":");
    snprintf(tmp, sizeof tmp, "%ld", created); BUF_S(b, n, cap, tmp);
    BUF_S(b, n, cap, ",\"model\":\"");
    json_escape_cat(&b, &n, &cap, model ? model : "");
    BUF_S(b, n, cap, "\",\"choices\":[{\"index\":0,\"delta\":{");
    int wrote = 0;
    if (first) { BUF_S(b, n, cap, "\"role\":\"assistant\""); wrote = 1; }
    if (piece && *piece) {
        if (wrote) BUF_S(b, n, cap, ",");
        BUF_S(b, n, cap, "\"content\":\"");
        json_escape_cat(&b, &n, &cap, piece);
        BUF_S(b, n, cap, "\"");
    }
    BUF_S(b, n, cap, "},\"finish_reason\":");
    if (finish) { BUF_S(b, n, cap, "\""); BUF_S(b, n, cap, finish); BUF_S(b, n, cap, "\""); }
    else BUF_S(b, n, cap, "null");
    BUF_S(b, n, cap, "}]}\n\n");
    int w = swrite(fd, b, n);
    free(b);
    return w;
}

static int oai_reply(int fd, const char *model, const char *id, long created,
                     const char *resp, const char *finish, int ntok, int gen) {
    char *b = NULL; size_t n = 0, cap = 0; char tmp[64];
    BUF_S(b, n, cap, "{\"id\":\"chatcmpl-"); BUF_S(b, n, cap, id);
    BUF_S(b, n, cap, "\",\"object\":\"chat.completion\",\"created\":");
    snprintf(tmp, sizeof tmp, "%ld", created); BUF_S(b, n, cap, tmp);
    BUF_S(b, n, cap, ",\"model\":\"");
    json_escape_cat(&b, &n, &cap, model ? model : "");
    BUF_S(b, n, cap, "\",\"choices\":[{\"index\":0,\"message\":{\"role\":\"assistant\",\"content\":\"");
    json_escape_cat(&b, &n, &cap, resp ? resp : "");
    BUF_S(b, n, cap, "\"},\"finish_reason\":\""); BUF_S(b, n, cap, finish); BUF_S(b, n, cap, "\"}]");
    BUF_S(b, n, cap, ",\"usage\":{\"prompt_tokens\":");
    snprintf(tmp, sizeof tmp, "%d", ntok); BUF_S(b, n, cap, tmp);
    BUF_S(b, n, cap, ",\"completion_tokens\":");
    snprintf(tmp, sizeof tmp, "%d", gen); BUF_S(b, n, cap, tmp);
    BUF_S(b, n, cap, ",\"total_tokens\":");
    snprintf(tmp, sizeof tmp, "%d", ntok + gen); BUF_S(b, n, cap, tmp);
    BUF_S(b, n, cap, "}}\n");
    char head[256];
    snprintf(head, sizeof head,
        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n", n);
    int w = swrite_s(fd, head) || swrite(fd, b, n);
    free(b);
    return w;
}

// Vocabulary view used by the JSON mask. Scanning all 248k tokens every step is
// too slow, so tokens are bucketed by first byte and, inside strings, a single
// precomputed bit says "contains no quote, backslash or control byte" — such a
// token can never leave the string state, so it is always allowed there.
typedef struct {
    int nv;
    unsigned char *allow, *safe;
    const unsigned char **tb;
    int *tl;
    unsigned *boff;        // 257 counting-sort offsets
    int *ord;              // token ids ordered by first byte
    int eog[16], neog;
    int last_st;           // previous grammar state (string fast path)
} JsonMask;

static void jm_free(JsonMask *m) {
    if (!m) return;
    free(m->allow); free(m->safe); free(m->boff); free(m->ord);
    free(m);
}

static JsonMask *jm_new(Runtime *rt) {
    int nv = rt_n_vocab(rt);
    JsonMask *m = calloc(1, sizeof *m);
    if (!m) return NULL;
    m->nv = nv;
    m->allow = malloc((size_t)nv);
    m->safe = malloc((size_t)nv);
    m->tb = malloc(sizeof(*m->tb) * (size_t)nv);
    m->tl = malloc(sizeof(*m->tl) * (size_t)nv);
    m->boff = calloc(257, sizeof(*m->boff));
    m->ord = malloc(sizeof(*m->ord) * (size_t)nv);
    if (!m->allow || !m->safe || !m->tb || !m->tl || !m->boff || !m->ord) { jm_free(m); return NULL; }

    for (int i = 0; i < nv; i++) {
        m->tl[i] = rt_token_bytes(rt, i, &m->tb[i]);
        int safe = m->tl[i] > 0;
        for (int k = 0; safe && k < m->tl[i]; k++) {
            unsigned char c = m->tb[i][k];
            if (c < 0x20 || c == '"' || c == '\\') safe = 0;
        }
        m->safe[i] = (unsigned char)safe;
        if (m->tl[i] > 0) m->boff[m->tb[i][0] + 1]++;
    }
    for (int b = 0; b < 256; b++) m->boff[b + 1] += m->boff[b];
    unsigned *cur = malloc(sizeof(*cur) * 256);
    if (!cur) { jm_free(m); return NULL; }
    memcpy(cur, m->boff, sizeof(*cur) * 256);
    for (int i = 0; i < nv; i++)
        if (m->tl[i] > 0) m->ord[cur[m->tb[i][0]]++] = i;
    free(cur);
    for (int i = 0; i < nv && m->neog < 16; i++)
        if (rt_is_eog(rt, i)) m->eog[m->neog++] = i;
    m->last_st = -1;
    return m;
}

static inline int jm_test(const JsonGram *g, const JsonMask *m, int i) {
    JsonGram t = *g;
    return jgram_feed(&t, m->tb[i], m->tl[i]) == 0;
}

// Mask every token that would break the JSON document. EOG is allowed only
// once a complete top-level value exists.
static void jm_apply(const JsonGram *g, Runtime *rt, JsonMask *m) {
    // A complete document ends the turn: the only legal continuation is EOG.
    // This also stops models that would otherwise pad the tail with spaces.
    if (jgram_complete(g)) {
        memset(m->allow, 0, (size_t)m->nv);
        for (int k = 0; k < m->neog; k++) m->allow[m->eog[k]] = 1;
        m->last_st = g->st;
        return;
    }
    // While we stay inside a string the allowed set cannot change: every token
    // without a quote/backslash/control byte is legal and transitions nowhere.
    if (g->st == JG_STR && m->last_st == JG_STR) return;
    m->last_st = g->st;

    memcpy(m->allow, m->safe, (size_t)m->nv);      // fast path for string states
    if (g->st != JG_STR) {
        memset(m->allow, 0, (size_t)m->nv);
        for (int b = 0; b < 256; b++) {
            if (!jgram_can_byte(g, b)) continue;
            for (unsigned k = m->boff[b]; k < m->boff[b + 1]; k++) {
                int i = m->ord[k];
                m->allow[i] = (unsigned char)jm_test(g, m, i);
            }
        }
    } else {
        // Only tokens that can close the string or inject an escape need work.
        for (int i = 0; i < m->nv; i++)
            if (!m->safe[i] && m->tl[i] > 0) m->allow[i] = (unsigned char)jm_test(g, m, i);
    }
    for (int k = 0; k < m->neog; k++) m->allow[m->eog[k]] = 0;   // not complete yet
}

// common sampling loop; writes chunks to fd when stream != 0
static int run_generation(int fd, int chat, const char *model, Runtime *rt, const char *text,
                          int raw, int stream, int think, int json,
                          SampleParams *sp, int npred, char **stop, int nstop) {
    // chat == 2 means OpenAI /v1/chat/completions wire format.
    int wire_oai = chat == 2; if (wire_oai) chat = 1;
    int n_ctx = rt_n_ctx(rt);
    int *ids = malloc(sizeof(int) * (size_t)n_ctx);
    if (!ids) return -1;
    int n = rt_encode(rt, text, ids, n_ctx);
    if (n < 0) {
        free(ids);
        char b[256];
        snprintf(b, sizeof b,
                 "{\"error\":\"prompt exceeds the context window (%d tokens); "
                 "raise [model] ctx or shorten the prompt\"}\n", n_ctx);
        http_reply(fd, 413, "Payload Too Large", b);
        return 0;
    }

    int lcp = rt_lcp(rt, ids, n);
    int cached = rt_reusable_prefix(rt, ids, n);
    int restored = 0;
    int si = snap_find(ids, n);
    if (si >= 0) {
        int sl = rt_snapshot_len(g_snap[si]);
        if (sl > cached && rt_restore(rt, g_snap[si]) == 0) {
            cached = sl;
            restored = 1;
            g_snap_used[si] = 0;
            for (int i = 0; i < SNAP_MAX; i++)
                if (i != si && g_snap[i]) g_snap_used[i]++;
        }
    }
    if (!cached) rt_reset(rt);
    uint64_t prefill_t0 = now_ns();
    if (g_done) {
        free(ids);
        http_reply(fd, 503, "Service Unavailable", "{\"error\":\"server is stopping\"}\n");
        return 0;
    }
    // Learn a snapshot from the shared prefix the next row will reuse. This
    // costs one ordinary prefill (the first two rows of a batch), then every
    // later row starts from the cached header.
    int snap_at = 0;
    if (!restored && lcp >= SNAP_MIN && lcp < n) {
        int have = 0;
        for (int i = 0; i < SNAP_MAX; i++)
            if (g_snap[i] && rt_snapshot_len(g_snap[i]) == lcp &&
                rt_snapshot_match(g_snap[i], ids, n)) have = 1;
        if (!have) snap_at = lcp;
    }
    if (snap_at) {
        if (rt_prefill(rt, ids + cached, snap_at - cached)) { free(ids); return -1; }
        snap_put(rt_snapshot(rt));
        if (rt_prefill(rt, ids + snap_at, n - snap_at)) { free(ids); return -1; }
    } else {
        if (rt_prefill(rt, ids + cached, n - cached)) { free(ids); return -1; }
    }
    uint64_t prefill_t1 = now_ns();

    char created[32]; iso8601(created, sizeof created);

    JsonGram gram; JsonMask *jm = NULL;
    if (json) {
        jm = jm_new(rt);
        if (!jm) { free(ids); return -1; }
        jgram_reset_object(&gram);
    }

    char *resp = NULL; size_t rlen = 0, rcap = 0;
    int gen = 0, stop_reason = 0; // 0 limit, 1 eos, 2 stop-str, 3 ctx
    int tok = -1;
    char oai_id[48]; long oai_ts = unix_now();
    snprintf(oai_id, sizeof oai_id, "%ld-%d", oai_ts, (int)getpid());
    if (stream && (wire_oai ? oai_sse_start(fd) : http_stream_start(fd))) { free(ids); return -1; }
    if (stream && wire_oai && oai_chunk(fd, model, oai_id, oai_ts, "", 1, NULL)) {
        free(ids); return -1;
    }
    ThinkSplit ts; think_reset(&ts);
    if (think) ts.state = 1;  // think=true: сгенерированное до  answer — это рассуждение
    SinkCtx sc = {fd, chat, wire_oai, 0, model, created, oai_id, oai_ts};
    while (npred < 0 || gen < npred) {
        if (g_done) { stop_reason = 3; break; }
        if (json) {
            jm_apply(&gram, rt, jm);
            tok = rt_sample_allow(rt, sp, jm->allow);
            if (tok < 0) { stop_reason = 3; break; }
            if (rt_is_eog(rt, tok)) { stop_reason = 1; break; }
            // Allowed by construction, so this only fires on a tokenizer skew.
            if (jgram_feed(&gram, jm->tb[tok], jm->tl[tok])) { stop_reason = 3; break; }
        } else {
            tok = (sp->temp <= 0.0f && !(sp->n_bias > 0)) ? rt_greedy(rt) : rt_sample(rt, sp);
            if (tok < 0) { stop_reason = 3; break; }
            if (rt_is_eog(rt, tok)) { stop_reason = 1; break; }
        }
        char piece[512];
        int pn = rt_piece(rt, tok, piece, (int)sizeof piece);
        if (pn > 0) {
            BUF_ENSURE(resp, rlen + (size_t)pn, rcap);
            if (!resp) { free(ids); return -1; }
            memcpy(resp + rlen, piece, (size_t)pn);
            rlen += (size_t)pn;
            resp[rlen] = 0;
            int m = has_stop(resp, rlen, stop, nstop);
            if (m >= 0) { stop_reason = 2; rlen -= strlen(stop[m]); resp[rlen] = 0; break; }
        }
        gen++;
        if (stream) {
            if (pn > 0)
                think_feed(&ts, piece, pn, sink_think, sink_content, &sc);
            if (sc.aborted) { stop_reason = 2; break; }   // client is gone
        }
        if (rt_feed(rt, tok)) { stop_reason = 3; break; }
    }
    uint64_t gen_t1 = now_ns();
    uint64_t gen_ns = gen_t1 - prefill_t1;
    const char *reason = stop_reason == 1 ? "stop" : stop_reason == 2 ? "stop" : "length";

    if (!stream && wire_oai) {
        char *thinking = NULL, *content = NULL;
        split_think(resp ? resp : "", think, &thinking, &content);
        if (oai_reply(fd, model, oai_id, oai_ts, content ? content : "", reason, n, gen)) {
            free(ids); free(resp); free(thinking); free(content); jm_free(jm); return -1;
        }
        free(thinking); free(content);
    } else if (!stream) {
        char *thinking = NULL, *content = NULL;
        split_think(resp ? resp : "", think, &thinking, &content);
        char *b = NULL; size_t nb = 0, cb = 0;
        char tmp[32];
        BUF_S(b, nb, cb, "{\"model\":\"");
        json_escape_cat(&b, &nb, &cb, model ? model : "");
        BUF_S(b, nb, cb, "\",\"created_at\":\"");
        BUF_S(b, nb, cb, created);
        if (chat) {
            BUF_S(b, nb, cb, "\",\"message\":{\"role\":\"assistant\"");
            if (thinking) {
                BUF_S(b, nb, cb, ",\"thinking\":\"");
                json_escape_cat(&b, &nb, &cb, thinking);
                BUF_S(b, nb, cb, "\"");
            }
            BUF_S(b, nb, cb, ",\"content\":\"");
            json_escape_cat(&b, &nb, &cb, content ? content : "");
            BUF_S(b, nb, cb, "\"}");
        } else {
            BUF_S(b, nb, cb, "\",\"response\":\"");
            json_escape_cat(&b, &nb, &cb, content ? content : "");
            BUF_S(b, nb, cb, "\"");
            if (thinking) {
                BUF_S(b, nb, cb, ",\"thinking\":\"");
                json_escape_cat(&b, &nb, &cb, thinking);
                BUF_S(b, nb, cb, "\"");
            }
        }
        BUF_S(b, nb, cb, ",\"done\":true,\"done_reason\":\"");
        BUF_S(b, nb, cb, reason);
        BUF_S(b, nb, cb, "\",\"eval_count\":");
        snprintf(tmp, sizeof tmp, "%d", gen); BUF_S(b, nb, cb, tmp);
        BUF_S(b, nb, cb, ",\"eval_duration\":");
        snprintf(tmp, sizeof tmp, "%llu", (unsigned long long)gen_ns); BUF_S(b, nb, cb, tmp);
        BUF_S(b, nb, cb, ",\"prompt_eval_count\":");
        snprintf(tmp, sizeof tmp, "%d", n); BUF_S(b, nb, cb, tmp);
        BUF_S(b, nb, cb, ",\"prompt_eval_duration\":");
        snprintf(tmp, sizeof tmp, "%llu", (unsigned long long)(prefill_t1 - prefill_t0)); BUF_S(b, nb, cb, tmp);
        BUF_S(b, nb, cb, ",\"cached_tokens\":");
        snprintf(tmp, sizeof tmp, "%d", cached); BUF_S(b, nb, cb, tmp);
        BUF_S(b, nb, cb, "}\n");
        char head[256];
        snprintf(head, sizeof head,
            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n", nb);
        int w = swrite_s(fd, head) || swrite(fd, b, nb);
        free(b);
        if (w) { free(ids); free(resp); jm_free(jm); return -1; }
    } else if (!sc.aborted && wire_oai) {
        if (oai_chunk(fd, model, oai_id, oai_ts, "", 0, reason)) {
            free(ids); free(resp); jm_free(jm); return -1;
        }
        swrite_s(fd, "data: [DONE]\n\n");
    } else if (!sc.aborted) {
        ndjson_chunk(fd, chat, model, created, "", NULL, 1, reason, gen, gen_ns, n, (uint64_t)(prefill_t1 - prefill_t0), cached);
    }

    free(ids);
    free(resp);
    jm_free(jm);
    return 0;
}

static int handle_generate(int fd, const char *body, size_t blen) {
    J j; j.s = body; j.end = body + blen;
    char *prompt = NULL, *system = NULL, *model = NULL;
    j_get_str(&j, "model", &model);
    j_get_str(&j, "prompt", &prompt);
    j_get_str(&j, "system", &system);
    int stream = j_get_bool(&j, "stream", 1);
    int think = j_get_bool(&j, "think", 0);
    int raw = j_get_bool(&j, "raw", 0);
    int badfmt = 0, json_fmt = j_get_json_format(&j, &badfmt);
    if (badfmt) {
        free(model); free(prompt); free(system);
        return http_reply(fd, 400, "Bad Request",
            "{\"error\":\"format must be \\\"json\\\"; JSON schema objects are not supported\"}\n");
    }
    J opt; j_find_key(&j, "options", &opt);
    SampleParams sp; sp_defaults(&sp);
    sp.temp = (float)j_get_num(&opt, "temperature", sp.temp);
    sp.top_k = (int)j_get_num(&opt, "top_k", sp.top_k);
    sp.top_p = (float)j_get_num(&opt, "top_p", sp.top_p);
    sp.min_p = (float)j_get_num(&opt, "min_p", sp.min_p);
    sp.repeat_penalty = (float)j_get_num(&opt, "repeat_penalty", sp.repeat_penalty);
    sp.repeat_last = (int)j_get_num(&opt, "repeat_last_n", sp.repeat_last);
    sp.seed = (uint64_t)j_get_num(&opt, "seed", sp.seed);
    int bias_ids[SP_MAX_BIAS]; float bias_vals[SP_MAX_BIAS];
    sp.n_bias = j_get_logit_bias(&opt, bias_ids, bias_vals, SP_MAX_BIAS);
    if (!sp.n_bias) sp.n_bias = j_get_logit_bias(&j, bias_ids, bias_vals, SP_MAX_BIAS);
    if (sp.n_bias) { sp.bias_ids = bias_ids; sp.bias_vals = bias_vals; }
    int npred = (int)j_get_num(&opt, "num_predict", -1);
    // stop strings
    char **stop = NULL; int nstop = 0;
    J st; if (!j_find_key(&j, "stop", &st) || !j_find_key(&opt, "stop", &st)) {
        if (j_peek(&st) == '[') {
            J a = st;
            while (1) {
                char *s = j_arr_str_next(&a);
                if (!s) break;
                char **tmp = realloc(stop, sizeof(char *) * (size_t)(nstop + 1));
                if (!tmp) { free(s); break; }
                stop = tmp; stop[nstop++] = s;
            }
        }
    }
    // think can live at top level too
    if (j_get_bool(&j, "think", -1) >= 0) think = j_get_bool(&j, "think", think);

    char *text = NULL;
    if (raw) {
        text = strdup(prompt ? prompt : "");
    } else {
        size_t cap = (prompt ? strlen(prompt) : 0) + (system ? strlen(system) : 0) + 512;
        text = malloc(cap);
        if (text) {
            ChatMsg msgs[2]; int nm = 0;
            if (system) msgs[nm++] = (ChatMsg){ "system", system };
            msgs[nm++] = (ChatMsg){ "user", prompt ? prompt : "" };
            int plen = rt_chat_prompt(g_rt, msgs, nm, text, cap, think);
            if (plen < 0) {
                free(text);
                for (int i = 0; i < nstop; i++) free(stop[i]);
                free(stop); free(prompt); free(system); free(model);
                return http_reply(fd, 413, "Entity Too Large", "{\"error\":\"prompt too long\"}\n");
            }
        }
    }
    if (!text) {
        for (int i = 0; i < nstop; i++) free(stop[i]);
        free(stop); free(prompt); free(system); free(model);
        return http_reply(fd, 500, "Internal Server Error", "{\"error\":\"out of memory\"}\n");
    }

    int rc = run_generation(fd, 0, model ? model : g_model_name, g_rt, text, raw, stream, think,
                            json_fmt, &sp, npred, stop, nstop);
    for (int i = 0; i < nstop; i++) free(stop[i]);
    free(stop);
    free(text);
    free(prompt); free(system); free(model);
    return rc;
}

static int handle_chat(int fd, const char *body, size_t blen) {
    J j; j.s = body; j.end = body + blen;
    char *model = NULL; j_get_str(&j, "model", &model);
    int stream = j_get_bool(&j, "stream", 1);
    int think_top = j_get_bool(&j, "think", -1);
    int think = think_top >= 0 ? think_top : 0;
    int badfmt = 0, json_fmt = j_get_json_format(&j, &badfmt);
    if (badfmt) {
        free(model);
        return http_reply(fd, 400, "Bad Request",
            "{\"error\":\"format must be \\\"json\\\"; JSON schema objects are not supported\"}\n");
    }
    J opt; j_find_key(&j, "options", &opt);
    if (think_top < 0) think = j_get_bool(&opt, "think", 0);
    SampleParams sp; sp_defaults(&sp);
    sp.temp = (float)j_get_num(&opt, "temperature", sp.temp);
    sp.top_k = (int)j_get_num(&opt, "top_k", sp.top_k);
    sp.top_p = (float)j_get_num(&opt, "top_p", sp.top_p);
    sp.min_p = (float)j_get_num(&opt, "min_p", sp.min_p);
    sp.repeat_penalty = (float)j_get_num(&opt, "repeat_penalty", sp.repeat_penalty);
    sp.repeat_last = (int)j_get_num(&opt, "repeat_last_n", sp.repeat_last);
    sp.seed = (uint64_t)j_get_num(&opt, "seed", sp.seed);
    int bias_ids[SP_MAX_BIAS]; float bias_vals[SP_MAX_BIAS];
    sp.n_bias = j_get_logit_bias(&opt, bias_ids, bias_vals, SP_MAX_BIAS);
    if (!sp.n_bias) sp.n_bias = j_get_logit_bias(&j, bias_ids, bias_vals, SP_MAX_BIAS);
    if (sp.n_bias) { sp.bias_ids = bias_ids; sp.bias_vals = bias_vals; }
    int npred = (int)j_get_num(&opt, "num_predict", -1);
    char **stop = NULL; int nstop = 0;
    J st; if (!j_find_key(&j, "stop", &st) || !j_find_key(&opt, "stop", &st)) {
        if (j_peek(&st) == '[') {
            J a = st;
            while (1) {
                char *s = j_arr_str_next(&a);
                if (!s) break;
                char **tmp = realloc(stop, sizeof(char *) * (size_t)(nstop + 1));
                if (!tmp) { free(s); break; }
                stop = tmp; stop[nstop++] = s;
            }
        }
    }

    J msgarr;
    if (j_find_key(&j, "messages", &msgarr)) {
        return http_reply(fd, 400, "Bad Request", "{\"error\":\"messages required\"}\n");
    }
    ChatMsg *msgs = calloc(64, sizeof(ChatMsg));
    int nm = 0, capm = 64;
    J m;
    while (!j_arr_next(&msgarr, &m)) {
        if (nm == capm) {
            capm *= 2;
            ChatMsg *tmp = realloc(msgs, sizeof(ChatMsg) * (size_t)capm);
            if (!tmp) break;
            msgs = tmp;
        }
        char *role = NULL, *content = NULL;
        j_get_str(&m, "role", &role);
        j_get_str(&m, "content", &content);
        msgs[nm].role = role ? role : strdup("user");
        msgs[nm].content = content ? content : strdup("");
        nm++;
    }

    size_t tcap = 4096;
    for (int i = 0; i < nm; i++) { tcap += strlen(msgs[i].role) + strlen(msgs[i].content); }
    char *text = malloc(tcap);
    if (!text) {
        for (int i = 0; i < nm; i++) { free((void*)msgs[i].role); free((void*)msgs[i].content); }
        free(msgs);
        for (int i = 0; i < nstop; i++) free(stop[i]);
        free(stop); free(model);
        return http_reply(fd, 500, "Internal Server Error", "{\"error\":\"out of memory\"}\n");
    }
    int plen = rt_chat_prompt(g_rt, msgs, nm, text, tcap, think);
    for (int i = 0; i < nm; i++) { free((void*)msgs[i].role); free((void*)msgs[i].content); }
    free(msgs);
    if (plen < 0) { free(text); return http_reply(fd, 413, "Entity Too Large", "{\"error\":\"prompt too long\"}\n"); }

    int rc = run_generation(fd, 1, model ? model : g_model_name, g_rt, text, 0, stream, think,
                            json_fmt, &sp, npred, stop, nstop);
    for (int i = 0; i < nstop; i++) free(stop[i]);
    free(stop);
    free(text);
    free(model);
    return rc;
}

// Shared stop-string parser: accepts a bare string or an array of strings.
static char **parse_stop(const J *j, const char *key, int *nout) {
    *nout = 0;
    J v;
    if (j_find_key(j, key, &v)) return NULL;
    char **stop = NULL;
    int n = 0;
    if (j_peek(&v) == '[') {
        J a = v;
        while (1) {
            char *s2 = j_arr_str_next(&a);
            if (!s2) break;
            char **tmp = realloc(stop, sizeof(char *) * (size_t)(n + 1));
            if (!tmp) { free(s2); break; }
            stop = tmp; stop[n++] = s2;
        }
    } else {
        char *s2 = j_str(&v);
        if (s2) { stop = malloc(sizeof(char *)); if (stop) stop[n++] = s2; else free(s2); }
    }
    *nout = n;
    return stop;
}

static int handle_openai_chat(int fd, const char *body, size_t blen) {
    J j; j.s = body; j.end = body + blen;
    char *model = NULL; j_get_str(&j, "model", &model);
    int stream = j_get_bool(&j, "stream", 0);
    int badfmt = 0, json_fmt = j_get_json_format(&j, &badfmt);
    if (badfmt) {
        free(model);
        return http_reply(fd, 400, "Bad Request",
            "{\"error\":{\"message\":\"only response_format {\\\"type\\\":\\\"json_object\\\"} is supported\"}}\n");
    }
    SampleParams sp; sp_defaults(&sp);
    sp.temp = (float)j_get_num(&j, "temperature", sp.temp);
    sp.top_p = (float)j_get_num(&j, "top_p", sp.top_p);
    sp.seed = (uint64_t)j_get_num(&j, "seed", sp.seed);
    int bias_ids[SP_MAX_BIAS]; float bias_vals[SP_MAX_BIAS];
    sp.n_bias = j_get_logit_bias(&j, bias_ids, bias_vals, SP_MAX_BIAS);
    if (sp.n_bias) { sp.bias_ids = bias_ids; sp.bias_vals = bias_vals; }
    int npred = (int)j_get_num(&j, "max_tokens", -1);
    if (npred < 0) npred = (int)j_get_num(&j, "max_completion_tokens", -1);
    int nstop = 0;
    char **stop = parse_stop(&j, "stop", &nstop);

    J msgarr;
    if (j_find_key(&j, "messages", &msgarr)) {
        free(model);
        for (int i = 0; i < nstop; i++) free(stop[i]);
        free(stop);
        return http_reply(fd, 400, "Bad Request", "{\"error\":{\"message\":\"messages required\"}}\n");
    }
    ChatMsg *msgs = calloc(64, sizeof(ChatMsg));
    int nm = 0, capm = 64;
    J m;
    while (!j_arr_next(&msgarr, &m)) {
        if (nm == capm) {
            capm *= 2;
            ChatMsg *tmp = realloc(msgs, sizeof(ChatMsg) * (size_t)capm);
            if (!tmp) break;
            msgs = tmp;
        }
        char *role = NULL, *content = NULL;
        j_get_str(&m, "role", &role);
        j_get_str(&m, "content", &content);
        msgs[nm].role = role ? role : strdup("user");
        msgs[nm].content = content ? content : strdup("");
        nm++;
    }
    size_t tcap = 4096;
    for (int i = 0; i < nm; i++) tcap += strlen(msgs[i].role) + strlen(msgs[i].content);
    char *text = malloc(tcap);
    int plen = text ? rt_chat_prompt(g_rt, msgs, nm, text, tcap, 0) : -1;
    for (int i = 0; i < nm; i++) { free((void*)msgs[i].role); free((void*)msgs[i].content); }
    free(msgs);
    if (plen < 0) {
        free(text); free(model);
        for (int i = 0; i < nstop; i++) free(stop[i]);
        free(stop);
        return http_reply(fd, 413, "Payload Too Large", "{\"error\":{\"message\":\"prompt too long\"}}\n");
    }
    int rc = run_generation(fd, 2, model ? model : g_model_name, g_rt, text, 0, stream, 0,
                            json_fmt, &sp, npred, stop, nstop);
    for (int i = 0; i < nstop; i++) free(stop[i]);
    free(stop);
    free(text);
    free(model);
    return rc;
}

typedef struct { char *p; size_t n, cap; } SB;
static void sb_printf(SB *b, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int k = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (k < 0) { va_end(ap2); return; }
    size_t need = b->n + (size_t)k + 1;
    if (need > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 4096;
        while (nc < need) nc *= 2;
        char *np = realloc(b->p, nc);
        if (!np) { va_end(ap2); return; }
        b->p = np; b->cap = nc;
    }
    vsnprintf(b->p + b->n, b->cap - b->n, fmt, ap2);
    va_end(ap2);
    b->n += (size_t)k;
}

// /api/embed (mode 0), OpenAI /v1/embeddings (mode 1), legacy /api/embeddings
// (mode 2). The runtime returns mean-pooled, L2-normalised vectors.
static int handle_embed(int fd, const char *body, size_t blen, int mode) {
    J j; j.s = body; j.end = body + blen;
    char *model = NULL; j_get_str(&j, "model", &model);
    J in;
    int have = !j_find_key(&j, "input", &in);
    if (!have) have = !j_find_key(&j, "prompt", &in);
    char *inputs[16]; int ni = 0;
    if (have) {
        if (j_peek(&in) == '[') {
            while (ni < 16) { char *s = j_arr_str_next(&in); if (!s) break; inputs[ni++] = s; }
        } else {
            char *s = j_str(&in); if (s) inputs[ni++] = s;
        }
    }
    if (!have || ni == 0) {
        free(model);
        return http_reply(fd, 400, "Bad Request", "{\"error\":\"input required\"}\n");
    }
    if (mode == 2) {                 // legacy endpoint takes one prompt
        for (int i = 1; i < ni; i++) free(inputs[i]);
        ni = 1;
    }

    int ctx = rt_n_ctx(g_rt);
    int *ids = malloc((size_t)ctx * sizeof(int));
    float *v = malloc(8192 * sizeof(float));
    SB b = {0};
    int dim = 0, bad = !ids || !v;
    long total = 0;
    if (!bad) {
        if (mode == 1) sb_printf(&b, "{\"object\":\"list\",\"data\":[");
        else if (mode == 0) {
            sb_printf(&b, "{\"model\":\""); json_escape_cat(&b.p, &b.n, &b.cap, model ? model : g_model_name);
            sb_printf(&b, "\",\"embeddings\":[");
        } else sb_printf(&b, "{\"embedding\":[");
        for (int k = 0; k < ni && !bad; k++) {
            int nt = rt_encode(g_rt, inputs[k], ids, ctx);
            int d = nt > 0 ? rt_embed(g_rt, ids, nt, v, 8192) : -1;
            if (d <= 0) { bad = 1; break; }
            dim = d; total += nt;
            if (mode == 1) sb_printf(&b, "%s{\"object\":\"embedding\",\"index\":%d,\"embedding\":[",
                                     k ? "," : "", k);
            else if (mode == 0) sb_printf(&b, "%s[", k ? "," : "");
            for (int i = 0; i < d; i++) {
                float x = v[i];
                if (!isfinite(x)) x = 0;
                sb_printf(&b, "%s%.7g", i ? "," : "", x);
            }
            if (mode == 1) sb_printf(&b, "]}");
            else if (mode == 0) sb_printf(&b, "]");
        }
        if (!bad) {
            if (mode == 1) {
                sb_printf(&b, "],\"model\":\"");
                json_escape_cat(&b.p, &b.n, &b.cap, model ? model : g_model_name);
                sb_printf(&b, "\",\"usage\":{\"prompt_tokens\":%ld,\"total_tokens\":%ld}}\n", total, total);
            } else if (mode == 0) {
                sb_printf(&b, "],\"prompt_eval_count\":%ld}\n", total);
            } else sb_printf(&b, "]}\n");
        }
    }
    int rc;
    if (bad || dim <= 0) {
        rc = http_reply(fd, 500, "Error", "{\"error\":\"embedding failed\"}\n");
    } else {
        rc = http_reply(fd, 200, "OK", b.p);
    }
    free(b.p);
    free(ids); free(v);
    for (int i = 0; i < ni; i++) free(inputs[i]);
    free(model);
    return rc;
}

// A client that opens a connection and dribbles bytes must not pin the single
// accept loop forever. Reads (header + body) time out at 30 s; writes get a
// longer budget so a slow reader can still drain a streamed answer.
static void sock_timeouts(int fd) {
    struct timeval rv = { 30, 0 }, sv = { 60, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rv, sizeof rv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sv, sizeof sv);
}

static int srv_listen(const char *host, int port) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    // Same policy as the engine: opt in to the LAN with host = 0.0.0.0,
    // everything else stays on loopback.
    a.sin_addr.s_addr = (host && !strcmp(host, "0.0.0.0"))
                            ? htonl(INADDR_ANY) : htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    if (bind(s, (struct sockaddr*)&a, sizeof a) < 0) { close(s); return -1; }
    if (listen(s, 8) < 0) { close(s); return -1; }
    return s;
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            printf("serve - OpenAI/Ollama-compatible HTTP server for kepler-llm\n"
                   "\n"
                   "usage: serve -m MODEL.gguf [options]\n"
                   "\n"
                   "  -m, --model PATH   GGUF file (or KLLM_MODEL)\n"
                   "      --ctx N        context size (default 8192, `auto` = fit VRAM)\n"
                   "      --port N       listen port (default from kepler.conf, else 11435)\n"
                   "      --host H       bind address (default from kepler.conf: 127.0.0.1;\n"
                   "                     use 0.0.0.0 to expose the server on the LAN)\n"
                   "      --config FILE  alternate kepler.conf\n"
                   "  -h, --help         this text\n"
                   "\n"
                   "Endpoints: /api/generate /api/chat /api/embed /v1/chat/completions\n"
                   "           /v1/embeddings /v1/models /api/tags /api/ps /api/version\n");
            return 0;
        }
    }

    KeplerConfig kc;
    kc_defaults(&kc);
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--config") && i + 1 < argc) { setenv("KEPLER_CONFIG", argv[++i], 1); }
    kc_load_default(&kc);
    kc_export_kv(&kc);
    if (!getenv("KLLM_CPU") && kc_backend_cpu(&kc)) setenv("KLLM_CPU", "1", 1);

    const char *model = getenv("KLLM_MODEL");
    if (!model && kc.model[0]) model = kc.model;
    int port = kc.port;
    const char *host = kc.host;
    const char *ep = getenv("KLLM_PORT");
    if (ep) port = atoi(ep);
    const char *eh = getenv("KLLM_HOST");
    if (eh) host = eh;
    int ctx = kc.ctx;
    const char *ec = getenv("KLLM_CTX");
    if (ec) ctx = atoi(ec);

    for (int i = 1; i < argc; i++) {
        if ((!strcmp(argv[i], "-m") || !strcmp(argv[i], "--model")) && i + 1 < argc) { model = argv[++i]; }
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) { port = atoi(argv[++i]); }
        else if (!strcmp(argv[i], "--host") && i + 1 < argc) { host = argv[++i]; }
        else if (!strcmp(argv[i], "--ctx") && i + 1 < argc) { ctx = atoi(argv[++i]); }
        else if (!strcmp(argv[i], "--config") && i + 1 < argc) { i++; }
        else { fprintf(stderr, "unknown arg: %s\n", argv[i]); return 1; }
    }

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);

    if (kc.threads > 0 && !getenv("KLLM_THREADS")) {
        char tb[16];
        snprintf(tb, sizeof tb, "%d", kc.threads);
        setenv("KLLM_THREADS", tb, 1);
    }
    if (!model) {
        fprintf(stderr, "serve: no model selected\n"
                        "       use --model PATH, set KLLM_MODEL, or `kepler run <model>`\n");
        return 1;
    }
    if (ctx <= 0) {
        const char *gl = getenv("KLLM_GPU_LAYERS");
        if (gl && *gl) kc.n_gpu_layers = atoi(gl);
        kc.ctx = 0;
        kc_ctx_auto(model, &kc);
        ctx = kc.ctx;
    }
    g_rt = rt_new(model, ctx);
    if (!g_rt) { fprintf(stderr, "serve: failed to load model\n"); return 1; }
    g_ctx = ctx;
    const char *base = strrchr(model, '/');
    g_model_name = base ? base + 1 : model;

    int srv = srv_listen(host, port);
    if (srv < 0) { fprintf(stderr, "serve: cannot listen on %s:%d\n", host, port); rt_free(g_rt); return 1; }
    fprintf(stderr, "serve: model=%s host=%s port=%d ctx=%d backend=%s\n",
            g_model_name, host, port, ctx, rt_gpu_active(g_rt) ? "gpu" : "cpu");

    while (!g_done) {
        struct pollfd pfd = { srv, POLLIN, 0 };
        if (poll(&pfd, 1, 200) <= 0) continue;
        int c = accept(srv, NULL, NULL);
        if (c < 0) continue;
        sock_timeouts(c);

        char head[8192];
        int hlen = read_header(c, head, sizeof head);
        if (hlen < 0) { close(c); continue; }
        int method; char path[256];
        if (parse_req_line(head, &method, path, sizeof path) < 0) { close(c); continue; }
        int cl = get_content_length(head);
        char *body = NULL; size_t blen = 0;
        if (cl < 0) {
            http_reply(c, 413, "Payload Too Large",
                       "{\"error\":\"bad or too large Content-Length\"}\n");
            close(c);
            continue;
        }
        if (read_body(c, &body, &blen, (size_t)cl) < 0) {
            free(body);
            http_reply(c, 400, "Bad Request", "{\"error\":\"truncated request body\"}\n");
            close(c);
            continue;
        }
        if (method == 1 && json_body_bad(body, blen)) {
            free(body);
            reply_error(c, 400, "Bad Request", "request body is not a JSON object");
            close(c);
            continue;
        }
        uint64_t req_t0 = now_ns();
        g_status = 0;

        int rc = -1;
        if (!strcmp(path, "/api/version") && method == 0)
            rc = http_reply(c, 200, "OK", "{\"version\":\"0.0.1\"}\n");
        else if (!strcmp(path, "/api/tags") && method == 0) {
            char b[512]; snprintf(b, sizeof b, "{\"models\":[{\"name\":\"%s\"}]}\n", g_model_name);
            rc = http_reply(c, 200, "OK", b);
        } else if (!strcmp(path, "/api/show")) {
            char b[1024];
            snprintf(b, sizeof b,
                "{\"model\":\"%s\",\"details\":{\"format\":\"gguf\",\"family\":\"qwen35\","
                "\"families\":[\"qwen35\"]},\"model_info\":{\"general.architecture\":\"qwen35\","
                "\"context_length\":%d},\"backend\":\"%s\"}\n",
                g_model_name, g_ctx, rt_gpu_active(g_rt) ? "gpu" : "cpu");
            rc = http_reply(c, 200, "OK", b);
        } else if (!strcmp(path, "/api/ps") && method == 0) {
            char b[512]; snprintf(b, sizeof b, "{\"models\":[{\"name\":\"%s\",\"size\":0}]}\n", g_model_name);
            rc = http_reply(c, 200, "OK", b);
        } else if (!strcmp(path, "/api/embed") && method == 1)
            rc = handle_embed(c, body, blen, 0);
        else if (!strcmp(path, "/api/embeddings") && method == 1)
            rc = handle_embed(c, body, blen, 2);
        else if (!strcmp(path, "/v1/embeddings") && method == 1)
            rc = handle_embed(c, body, blen, 1);
        else if (!strcmp(path, "/api/generate") && method == 1)
            rc = handle_generate(c, body, blen);
        else if (!strcmp(path, "/api/chat") && method == 1)
            rc = handle_chat(c, body, blen);
        else if (!strcmp(path, "/v1/chat/completions") && method == 1)
            rc = handle_openai_chat(c, body, blen);
        else if (!strcmp(path, "/v1/models") && method == 0) {
            char b[512];
            snprintf(b, sizeof b,
                "{\"object\":\"list\",\"data\":[{\"id\":\"%s\",\"object\":\"model\","
                "\"created\":0,\"owned_by\":\"kepler\"}]}\n", g_model_name);
            rc = http_reply(c, 200, "OK", b);
        }
        else
            rc = http_reply(c, 404, "Not Found", "{\"error\":\"not found\"}\n");

        if (rc && !g_status) {
            const char *why = rt_last_error();
            reply_error(c, 500, "Internal Server Error",
                        why && *why ? why : "generation failed");
        }
        double req_ms = (double)(now_ns() - req_t0) / 1e6;
        fprintf(stderr, "serve: %s %s -> %d%s (%.1f ms)\n",
                method == 0 ? "GET" : method == 1 ? "POST" : "OTHER", path,
                g_status ? g_status : (rc ? 499 : 200),
                rc && !g_status ? " client-gone" : "", req_ms);
        free(body);
        close(c);
        if (g_done) break;          // only a signal stops the server
    }

    for (int i = 0; i < SNAP_MAX; i++) rt_snapshot_free(g_snap[i]);
    rt_free(g_rt);
    return 0;
}
