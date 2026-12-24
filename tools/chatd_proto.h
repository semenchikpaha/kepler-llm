// chatd_proto.h — tiny newline-delimited JSON protocol shared by tools/chat
// (the persistent chatd daemon) and the kepler CLI client.
//
// Header-only on purpose: tools/kepler links its own object set and must not
// pull in chat frontend modules just to talk to the daemon. Every request and
// response is one JSON object on one line over an AF_UNIX SOCK_STREAM socket.
#ifndef KLLM_CHATD_PROTO_H
#define KLLM_CHATD_PROTO_H

#include "kl_platform.h"
#include "kl_util.h"
#include "../src/kl_json.h"

#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <unistd.h>
#endif

#define CHATD_PROTO_VERSION 1
#define CHATD_LINE_MAX (1024 * 1024)

// Resolve the control socket: explicit --socket, KEPLER_CHATD_SOCKET,
// $XDG_RUNTIME_DIR/kepler/chatd.sock, then /tmp/kepler-chatd-<uid>.sock.
// Returns 0 when the path fits, -1 when it does not.
static inline int chatd_default_socket(const char *explicit_path,
                                       char *out, size_t cap) {
    if (!out || cap == 0) return -1;
    const char *p = explicit_path && *explicit_path ? explicit_path : NULL;
    if (!p) {
        const char *env = getenv("KEPLER_CHATD_SOCKET");
        if (env && *env) p = env;
    }
    int n;
    if (p) {
        n = snprintf(out, cap, "%s", p);
    } else {
        const char *rt = getenv("XDG_RUNTIME_DIR");
        if (rt && *rt) {
            n = snprintf(out, cap, "%s/kepler/chatd.sock", rt);
        } else {
#if defined(_WIN32)
            char td[512];
            if (kl_platform_tmp_dir(td, sizeof td) == 0)
                n = snprintf(out, cap, "%s\\kepler-chatd.sock", td);
            else
                n = snprintf(out, cap, "kepler-chatd.sock");
#else
            n = snprintf(out, cap, "/tmp/kepler-chatd-%lu.sock",
                         (unsigned long)getuid());
#endif
        }
    }
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

// ---- requests -------------------------------------------------------------

static inline char *chatd_req_simple(const char *op) {
    KlBuf b = {0};
    if (kl_buf_s(&b, "{\"op\":") || kl_json_quote(&b, op) ||
        kl_buf_s(&b, "}\n")) {
        kl_buf_free(&b);
        return NULL;
    }
    return b.p;
}

static inline char *chatd_req_ask(const char *text, const char *mode,
                                  int max_steps, int speak) {
    KlBuf b = {0};
    if (kl_buf_s(&b, "{\"op\":\"ask\",\"text\":") ||
        kl_json_quote(&b, text ? text : ""))
        goto fail;
    if (mode && *mode) {
        if (kl_buf_s(&b, ",\"mode\":") || kl_json_quote(&b, mode)) goto fail;
    }
    if (max_steps >= 0) {
        if (kl_buf_addf(&b, ",\"max_steps\":%d", max_steps)) goto fail;
    }
    if (speak >= 0) {
        if (kl_buf_s(&b, speak ? ",\"speak\":true" : ",\"speak\":false"))
            goto fail;
    }
    if (kl_buf_s(&b, "}\n")) goto fail;
    return b.p;
fail:
    kl_buf_free(&b);
    return NULL;
}

static inline char *chatd_req_speak(const char *text) {
    KlBuf b = {0};
    if (kl_buf_s(&b, "{\"op\":\"speak\",\"text\":") ||
        kl_json_quote(&b, text ? text : "") ||
        kl_buf_s(&b, "}\n")) {
        kl_buf_free(&b);
        return NULL;
    }
    return b.p;
}

static inline char *chatd_req_voice(int enable, const char *wake_word) {
    KlBuf b = {0};
    if (kl_buf_s(&b, "{\"op\":\"voice\",\"enable\":") ||
        kl_buf_s(&b, enable ? "true" : "false"))
        goto fail;
    if (wake_word && *wake_word) {
        if (kl_buf_s(&b, ",\"wake_word\":") || kl_json_quote(&b, wake_word))
            goto fail;
    }
    if (kl_buf_s(&b, "}\n")) goto fail;
    return b.p;
fail:
    kl_buf_free(&b);
    return NULL;
}

// ---- response field access ------------------------------------------------

static inline int chatd_reply_get(const char *json, const char *key,
                                  KlJsonCur *out) {
    if (!json || !key) return 0;
    KlJsonCur root = { json, json + strlen(json) };
    return kl_json_member(root, key, out);
}

static inline char *chatd_reply_str(const char *json, const char *key) {
    KlJsonCur v;
    if (!chatd_reply_get(json, key, &v)) return NULL;
    return kl_json_str(&v);
}

static inline int chatd_reply_bool(const char *json, const char *key,
                                   int def) {
    KlJsonCur v;
    if (!chatd_reply_get(json, key, &v)) return def;
    return kl_json_bool(v);
}

static inline long long chatd_reply_ll(const char *json, const char *key,
                                       long long def) {
    KlJsonCur v;
    if (!chatd_reply_get(json, key, &v)) return def;
    kl_json_ws(&v);
    long long got = kl_json_ll(v);
    return got == -1 ? def : got;
}

static inline double chatd_reply_double(const char *json, const char *key,
                                        double def) {
    KlJsonCur v;
    if (!chatd_reply_get(json, key, &v)) return def;
    kl_json_ws(&v);
    return kl_json_double(v);
}

// ---- socket I/O -----------------------------------------------------------

static inline int chatd_send_all(KlSocket fd, const char *buf, size_t n,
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

// Buffered newline reader for persistent connections. The buffer keeps the
// bytes after the first line so one connection can send several requests.
typedef struct {
    char *buf;
    size_t n, cap;
} ChatdLineReader;

static inline void chatd_reader_init(ChatdLineReader *r) {
    r->buf = NULL;
    r->n = r->cap = 0;
}

static inline void chatd_reader_free(ChatdLineReader *r) {
    free(r->buf);
    r->buf = NULL;
    r->n = r->cap = 0;
}

// 1 = line (malloc'd, no CR/LF), 0 = EOF, -1 = error, -2 = line too long,
// -3 = timeout. `timeout_ms` < 0 waits forever.
static inline int chatd_read_line(KlSocket fd, ChatdLineReader *r, char **out,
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
        if (r->n >= CHATD_LINE_MAX) {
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
        if (r->n > CHATD_LINE_MAX) {
            if (err && errcap) snprintf(err, errcap, "line too long");
            return -2;
        }
    }
}

static inline KlSocket chatd_connect_unix(const char *socket_path,
                                           int timeout_ms, char *err,
                                           size_t errcap) {
    if (err && errcap) err[0] = 0;
    if (!socket_path || !*socket_path) {
        if (err && errcap)
            snprintf(err, errcap, "%s", "socket path is empty");
        return KL_SOCKET_INVALID;
    }
    (void)timeout_ms;   // response timeout; connecting locally is one attempt
    KlSocket s = KL_SOCKET_INVALID;
    if (kl_socket_local_connect(&s, socket_path, 0, err, errcap) != 0)
        return KL_SOCKET_INVALID;
    return s;
}

// One request -> one response line. `req_line` should include its newline or
// will get one appended here. Returns 0 on success storing the malloc'd line
// without newline; -1 on connection/timeout/protocol failure writing `err`.
static inline int chatd_client_call(const char *socket_path,
                                    const char *req_line, int timeout_ms,
                                    char **reply, char *err, size_t errcap) {
    if (reply) *reply = NULL;
    if (err && errcap) err[0] = 0;
    KlSocket fd = chatd_connect_unix(socket_path, timeout_ms, err, errcap);
    if (fd == KL_SOCKET_INVALID) return -1;
    size_t rn = req_line ? strlen(req_line) : 0;
    int need_nl = rn == 0 || req_line[rn - 1] != '\n';
    if (chatd_send_all(fd, req_line ? req_line : "", rn, err, errcap) != 0 ||
        (need_nl && chatd_send_all(fd, "\n", 1, err, errcap) != 0)) {
        kl_socket_close(fd);
        return -1;
    }
    ChatdLineReader r;
    chatd_reader_init(&r);
    char *line = NULL;
    int rr = chatd_read_line(fd, &r, &line, timeout_ms, err, errcap);
    chatd_reader_free(&r);
    kl_socket_close(fd);
    if (rr == 1) {
        if (reply) *reply = line;
        else free(line);
        return 0;
    }
    if (rr == -3 && err && errcap)
        snprintf(err, errcap, "timed out waiting for chatd");
    else if (rr == 0 && err && errcap)
        snprintf(err, errcap, "chatd closed the connection");
    else if (rr < 0 && err && errcap && !*err)
        snprintf(err, errcap, "chatd response unreadable");
    return -1;
}

#endif // KLLM_CHATD_PROTO_H
