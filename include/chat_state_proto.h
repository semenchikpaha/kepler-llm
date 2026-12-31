// chat_state_proto.h — newline-delimited JSON protocol for the chat journal
// and chat sidecar state owned by the main `kepler daemon`.
//
// Header-only on purpose: `session_log.c` (linked into chat tools and tests)
// and the daemon server both include this file without pulling in model or
// frontend modules. Every request and response is one JSON object on one
// line over a local stream socket.
#ifndef KLLM_CHAT_STATE_PROTO_H
#define KLLM_CHAT_STATE_PROTO_H

#include "kl_platform.h"
#include "kl_util.h"
#include "../src/kl_json.h"

#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define CHAT_STATE_PROTO_VERSION 1
#define CHAT_STATE_LINE_MAX (16 * 1024 * 1024)

// Resolve the daemon control socket: explicit path, KEPLER_DAEMON_SOCKET,
// $XDG_RUNTIME_DIR/kepler/daemon.sock, then /tmp/kepler-daemon-<uid>.sock.
// Returns 0 when the path fits, -1 when it does not.
static inline int chat_state_default_socket(const char *explicit_path,
                                            char *out, size_t cap) {
    if (!out || cap == 0) return -1;
    const char *p = explicit_path && *explicit_path ? explicit_path : NULL;
    if (!p) {
        const char *env = getenv("KEPLER_DAEMON_SOCKET");
        if (env && *env) p = env;
    }
    int n;
    if (p) {
        n = snprintf(out, cap, "%s", p);
    } else {
        const char *rt = getenv("XDG_RUNTIME_DIR");
        if (rt && *rt) {
            n = snprintf(out, cap, "%s/kepler/daemon.sock", rt);
        } else {
#if defined(_WIN32)
            char td[512];
            if (kl_platform_tmp_dir(td, sizeof td) == 0)
                n = snprintf(out, cap, "%s\\kepler-daemon.sock", td);
            else
                n = snprintf(out, cap, "kepler-daemon.sock");
#else
            n = snprintf(out, cap, "/tmp/kepler-daemon-%ld.sock",
                         kl_process_uid());
#endif
        }
    }
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

// ---- requests -------------------------------------------------------------

static inline char *cs_req_simple(const char *op) {
    KlBuf b = {0};
    if (kl_buf_s(&b, "{\"op\":") || kl_json_quote(&b, op) ||
        kl_buf_s(&b, "}\n")) {
        kl_buf_free(&b);
        return NULL;
    }
    return b.p;
}

static inline char *cs_req_journal_open(const char *path, int create) {
    KlBuf b = {0};
    if (kl_buf_s(&b, "{\"op\":\"journal_open\",\"path\":") ||
        kl_json_quote(&b, path ? path : "") ||
        kl_buf_s(&b, create ? ",\"create\":true}\n" : ",\"create\":false}\n")) {
        kl_buf_free(&b);
        return NULL;
    }
    return b.p;
}

static inline char *cs_req_journal_path(const char *op, const char *path) {
    KlBuf b = {0};
    if (kl_buf_s(&b, "{\"op\":") || kl_json_quote(&b, op) ||
        kl_buf_s(&b, ",\"path\":") || kl_json_quote(&b, path ? path : "") ||
        kl_buf_s(&b, "}\n")) {
        kl_buf_free(&b);
        return NULL;
    }
    return b.p;
}

static inline char *cs_req_journal_index(const char *op, const char *path,
                                         long long index) {
    KlBuf b = {0};
    if (kl_buf_s(&b, "{\"op\":") || kl_json_quote(&b, op) ||
        kl_buf_s(&b, ",\"path\":") || kl_json_quote(&b, path ? path : "") ||
        kl_buf_addf(&b, ",\"index\":%lld}\n", index)) {
        kl_buf_free(&b);
        return NULL;
    }
    return b.p;
}

static inline char *cs_req_journal_back(const char *path, int back) {
    KlBuf b = {0};
    if (kl_buf_s(&b, "{\"op\":\"journal_visible_back\",\"path\":") ||
        kl_json_quote(&b, path ? path : "") ||
        kl_buf_addf(&b, ",\"back\":%d}\n", back)) {
        kl_buf_free(&b);
        return NULL;
    }
    return b.p;
}

static inline char *cs_req_last_role(const char *path, const char *role) {
    KlBuf b = {0};
    if (kl_buf_s(&b, "{\"op\":\"journal_last_role\",\"path\":") ||
        kl_json_quote(&b, path ? path : "") ||
        kl_buf_s(&b, ",\"role\":") || kl_json_quote(&b, role ? role : "") ||
        kl_buf_s(&b, "}\n")) {
        kl_buf_free(&b);
        return NULL;
    }
    return b.p;
}

static inline char *cs_req_append(const char *path, const char *role,
                                  const char *text, const char *person,
                                  const char *tool) {
    KlBuf b = {0};
    if (kl_buf_s(&b, "{\"op\":\"journal_append\",\"path\":") ||
        kl_json_quote(&b, path ? path : "") ||
        kl_buf_s(&b, ",\"role\":") || kl_json_quote(&b, role ? role : "") ||
        kl_buf_s(&b, ",\"text\":") || kl_json_quote(&b, text ? text : ""))
        goto fail;
    if (person && *person) {
        if (kl_buf_s(&b, ",\"person\":") || kl_json_quote(&b, person))
            goto fail;
    }
    if (tool && *tool) {
        if (kl_buf_s(&b, ",\"tool\":") || kl_json_quote(&b, tool))
            goto fail;
    }
    if (kl_buf_s(&b, "}\n")) goto fail;
    return b.p;
fail:
    kl_buf_free(&b);
    return NULL;
}

static inline char *cs_req_meta_write(const char *path, const char *model,
                                      int ctx, const char *version) {
    KlBuf b = {0};
    if (kl_buf_s(&b, "{\"op\":\"meta_write\",\"path\":") ||
        kl_json_quote(&b, path ? path : "") ||
        kl_buf_s(&b, ",\"model\":") || kl_json_quote(&b, model ? model : "") ||
        kl_buf_addf(&b, ",\"ctx\":%d,\"version\":", ctx) ||
        kl_json_quote(&b, version ? version : "") ||
        kl_buf_s(&b, "}\n")) {
        kl_buf_free(&b);
        return NULL;
    }
    return b.p;
}

static inline char *cs_req_compact_append(const char *path, int boundary,
                                          int keep, int compactions,
                                          const char *summary) {
    KlBuf b = {0};
    if (kl_buf_s(&b, "{\"op\":\"compact_append\",\"path\":") ||
        kl_json_quote(&b, path ? path : "") ||
        kl_buf_addf(&b, ",\"boundary\":%d,\"keep\":%d,\"compactions\":%d,"
                        "\"summary\":", boundary, keep, compactions) ||
        kl_json_quote(&b, summary ? summary : "") ||
        kl_buf_s(&b, "}\n")) {
        kl_buf_free(&b);
        return NULL;
    }
    return b.p;
}

// ---- response field access ------------------------------------------------

static inline int cs_reply_get(const char *json, const char *key,
                               KlJsonCur *out) {
    if (!json || !key) return 0;
    KlJsonCur root = { json, json + strlen(json) };
    return kl_json_member(root, key, out);
}

static inline int cs_reply_ok(const char *json) {
    KlJsonCur v;
    if (!cs_reply_get(json, "ok", &v)) return 0;
    return kl_json_bool(v);
}

static inline char *cs_reply_str(const char *json, const char *key) {
    KlJsonCur v;
    if (!cs_reply_get(json, key, &v)) return NULL;
    return kl_json_str(&v);
}

static inline int cs_reply_bool(const char *json, const char *key, int def) {
    KlJsonCur v;
    if (!cs_reply_get(json, key, &v)) return def;
    return kl_json_bool(v);
}

static inline int cs_reply_ll(const char *json, const char *key,
                              long long def) {
    KlJsonCur v;
    if (!cs_reply_get(json, key, &v)) return (int)def;
    kl_json_ws(&v);
    long long got = kl_json_ll(v);
    return got == -1 ? (int)def : (int)got;
}

static inline int cs_reply_ll_get(const char *json, const char *key,
                                  long long *out) {
    KlJsonCur v;
    if (!cs_reply_get(json, key, &v)) return 0;
    kl_json_ws(&v);
    if (out) *out = kl_json_ll(v);
    return 1;
}

// ---- socket I/O -----------------------------------------------------------

static inline int cs_send_all(KlSocket fd, const char *buf, size_t n,
                              char *err, size_t errcap) {
    while (n) {
        char werr[128] = "";
        long w = kl_socket_write(fd, buf, n, werr, sizeof werr);
        if (w <= 0) {
            if (err && errcap)
                snprintf(err, errcap, "%s",
                         werr[0] ? werr : "socket write failed");
            return -1;
        }
        buf += w;
        n -= (size_t)w;
    }
    return 0;
}

typedef struct {
    char *buf;
    size_t n, cap;
} CsLineReader;

static inline void cs_reader_init(CsLineReader *r) {
    r->buf = NULL;
    r->n = r->cap = 0;
}

static inline void cs_reader_free(CsLineReader *r) {
    free(r->buf);
    r->buf = NULL;
    r->n = r->cap = 0;
}

// 1 = line (malloc'd, no CR/LF), 0 = EOF, -1 = error, -2 = line too long,
// -3 = timeout. `timeout_ms` < 0 waits forever.
static inline int cs_read_line(KlSocket fd, CsLineReader *r, char **out,
                               int timeout_ms, char *err, size_t errcap) {
    if (out) *out = NULL;
    for (;;) {
        char *nl = r->n ? memchr(r->buf, '\n', r->n) : NULL;
        if (nl) {
            size_t len = (size_t)(nl - r->buf);
            size_t copy = len;
            if (copy && r->buf[copy - 1] == '\r') copy--;
            char *line = malloc(copy + 1);
            if (!line) {
                if (err && errcap)
                    snprintf(err, errcap, "out of memory");
                return -1;
            }
            if (copy) memcpy(line, r->buf, copy);
            line[copy] = 0;
            size_t rest = r->n - (len + 1);
            if (rest) memmove(r->buf, r->buf + len + 1, rest);
            r->n = rest;
            if (out) *out = line;
            else free(line);
            return 1;
        }
        if (r->n >= CHAT_STATE_LINE_MAX) {
            if (err && errcap) snprintf(err, errcap, "line too long");
            return -2;
        }
        KlSocketPoll pfd = { fd, KL_SOCKET_POLL_READ, 0 };
        int pr = kl_socket_poll(&pfd, 1, timeout_ms, err, errcap);
        if (pr < 0) return -1;
        if (pr == 0) return -3;
        if (pfd.revents & KL_SOCKET_POLL_ERR) {
            if (err && errcap)
                snprintf(err, errcap, "socket error");
            return -1;
        }
        char chunk[4096];
        char rerr[160] = "";
        long got = kl_socket_read(fd, chunk, sizeof chunk, rerr, sizeof rerr);
        if (got < 0) {
            if (err && errcap)
                snprintf(err, errcap, "%s",
                         rerr[0] ? rerr : "socket read failed");
            return -1;
        }
        if (got == 0) {
            if (r->n == 0) return 0;
            if (err && errcap)
                snprintf(err, errcap, "connection closed mid-line");
            return -1;
        }
        if (r->n + (size_t)got > r->cap) {
            size_t nc = r->cap ? r->cap : 4096;
            while (nc < r->n + (size_t)got) nc *= 2;
            char *p = realloc(r->buf, nc);
            if (!p) {
                if (err && errcap) snprintf(err, errcap, "out of memory");
                return -1;
            }
            r->buf = p;
            r->cap = nc;
        }
        memcpy(r->buf + r->n, chunk, (size_t)got);
        r->n += (size_t)got;
        if (r->n > CHAT_STATE_LINE_MAX) {
            if (err && errcap) snprintf(err, errcap, "line too long");
            return -2;
        }
    }
}

// One request -> one response line on an explicit socket path.
// Returns 0 when a reply line was received (stored in *reply when non-NULL,
// *ok set from its "ok" field), 1 when the daemon is not reachable (connect
// failed before any request byte was sent), -1 on a transport/protocol error
// after connecting.
static inline int cs_call_at(const char *socket_path, const char *req_line,
                             int timeout_ms, char **reply, int *ok,
                             char *err, size_t errcap) {
    if (reply) *reply = NULL;
    if (ok) *ok = 0;
    if (err && errcap) err[0] = 0;
    if (!socket_path || !*socket_path) {
        if (err && errcap) snprintf(err, errcap, "%s", "socket path is empty");
        return 1;
    }
    KlSocket fd = KL_SOCKET_INVALID;
    if (kl_socket_local_connect(&fd, socket_path, 0, err, errcap) != 0)
        return 1;
    size_t rn = req_line ? strlen(req_line) : 0;
    int need_nl = rn == 0 || req_line[rn - 1] != '\n';
    if (cs_send_all(fd, req_line ? req_line : "", rn, err, errcap) != 0 ||
        (need_nl && cs_send_all(fd, "\n", 1, err, errcap) != 0)) {
        kl_socket_close(fd);
        return -1;
    }
    CsLineReader r;
    cs_reader_init(&r);
    char *line = NULL;
    int rr = cs_read_line(fd, &r, &line, timeout_ms, err, errcap);
    cs_reader_free(&r);
    kl_socket_close(fd);
    if (rr == 1) {
        if (ok) *ok = cs_reply_ok(line);
        if (reply) *reply = line;
        else free(line);
        return 0;
    }
    if (rr == -3 && err && errcap)
        snprintf(err, errcap, "timed out waiting for kepler daemon");
    else if (rr == 0 && err && errcap)
        snprintf(err, errcap, "kepler daemon closed the connection");
    else if (rr < 0 && err && errcap && !*err)
        snprintf(err, errcap, "kepler daemon response unreadable");
    return -1;
}

static inline int chat_state_call_at(const char *socket_path,
                                     const char *req_line, char **reply,
                                     int *ok, char *err, size_t errcap) {
    return cs_call_at(socket_path, req_line, 10000, reply, ok, err, errcap);
}

static inline int chat_state_call(const char *req_line, char **reply, int *ok,
                                  char *err, size_t errcap) {
    char sock[PATH_MAX];
    if (chat_state_default_socket(NULL, sock, sizeof sock) != 0) {
        if (err && errcap) snprintf(err, errcap, "socket path too long");
        return 1;
    }
    return cs_call_at(sock, req_line, 10000, reply, ok, err, errcap);
}

#endif // KLLM_CHAT_STATE_PROTO_H
