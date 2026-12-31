// chat_state_server.c — daemon-owned chat journal/state socket server.
//
// Runs on `kepler daemon`'s main thread, which is also the thread that
// unlocked the at-rest stores. Requests are single-line JSON objects; each
// connection carries one request and gets one response line. Only the
// daemon's configured main chat journal path is served, so the socket cannot
// be used to read or write arbitrary files.
#if !defined(_WIN32)
#define _GNU_SOURCE 1
#endif
#include "kl_platform.h"
#include "daemon_chat_state.h"
#include "chat_state_proto.h"
#include "session_log.h"
#include "kl_crypto.h"
#include "kl_util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if !defined(_WIN32)
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

struct DaemonChatState {
    KlSocket listen_fd;
    char path[PATH_MAX];
    SessionLog *log;
    char log_path[PATH_MAX];
};

static void cs_err(char *err, size_t cap, const char *msg) {
    if (err && cap) snprintf(err, cap, "%s", msg ? msg : "error");
}

static int cs_mkdir_parent(const char *file) {
    char dir[PATH_MAX];
    int n = snprintf(dir, sizeof dir, "%s", file ? file : "");
    if (n < 0 || (size_t)n >= sizeof dir) return -1;
    char *slash = strrchr(dir, '/');
    if (!slash || slash == dir) return 0;
    *slash = 0;
    return kl_dir_create_p(dir, 0700, NULL, 0);
}

static int cs_peer_allowed(KlSocket sock) {
#if !defined(_WIN32) && defined(SO_PEERCRED)
    struct ucred cr;
    socklen_t len = sizeof cr;
    if (getsockopt((int)sock, SOL_SOCKET, SO_PEERCRED, &cr, &len) == 0)
        return cr.uid == (uid_t)geteuid();
#endif
    (void)sock;
    return 1;
}

// ---- JSON reply helpers ---------------------------------------------------

static char *reply_error(const char *msg) {
    KlBuf b = {0};
    if (kl_buf_s(&b, "{\"ok\":false,\"error\":") ||
        kl_json_quote(&b, msg ? msg : "error") ||
        kl_buf_s(&b, "}")) {
        kl_buf_free(&b);
        return strdup("{\"ok\":false,\"error\":\"out of memory\"}");
    }
    return b.p;
}

static void kv_str(KlBuf *b, int *first, const char *key, const char *val) {
    if (*first) kl_buf_s(b, ",");
    *first = 1;
    kl_buf_s(b, "\"");
    kl_buf_s(b, key);
    kl_buf_s(b, "\":");
    kl_json_quote(b, val ? val : "");
}

static void kv_bool(KlBuf *b, int *first, const char *key, int val) {
    if (*first) kl_buf_s(b, ",");
    *first = 1;
    kl_buf_s(b, "\"");
    kl_buf_s(b, key);
    kl_buf_s(b, val ? "\":true" : "\":false");
}

static void kv_ll(KlBuf *b, int *first, const char *key, long long val) {
    if (*first) kl_buf_s(b, ",");
    *first = 1;
    kl_buf_addf(b, "\"%s\":%lld", key, val);
}

static char *reply_ok_begin(KlBuf *b, int *first) {
    *first = 1;
    if (kl_buf_s(b, "{\"ok\":true")) {
        kl_buf_free(b);
        return NULL;
    }
    return (char *)1;
}

static char *reply_ok_done(KlBuf *b) {
    if (kl_buf_s(b, "}")) {
        kl_buf_free(b);
        return strdup("{\"ok\":false,\"error\":\"out of memory\"}");
    }
    return b->p;
}

// ---- journal handle -------------------------------------------------------

static int cs_main_path(char *out, size_t cap) {
    return slog_main_path(out, cap);
}

// The daemon serves exactly its main chat journal and its sidecars. Requests
// for any other path are rejected instead of silently touching user files.
static int cs_path_allowed(const char *path) {
    char mainp[PATH_MAX];
    if (!path || !*path) return 0;
    if (cs_main_path(mainp, sizeof mainp) != 0) return 0;
    return strcmp(path, mainp) == 0;
}

static int cs_ensure_log(DaemonChatState *s, int create, char *err,
                         size_t errcap) {
    char mainp[PATH_MAX];
    if (cs_main_path(mainp, sizeof mainp) != 0) {
        cs_err(err, errcap, "main chat journal path is unavailable");
        return -1;
    }
    if (s->log && strcmp(s->log_path, mainp) != 0) {
        slog_close(s->log);
        s->log = NULL;
        s->log_path[0] = 0;
    }
    if (s->log) {
        if (slog_refresh(s->log) == 0) return 0;
        slog_close(s->log);
        s->log = NULL;
        s->log_path[0] = 0;
    }
    if (!create && !kl_file_exists(mainp)) {
        cs_err(err, errcap, "main chat journal does not exist");
        return -1;
    }
    s->log = create ? slog_open_path_create(mainp) : slog_open_path(mainp);
    if (!s->log) {
        cs_err(err, errcap,
               "cannot open the main chat journal (missing or wrong at-rest "
               "passphrase)");
        return -1;
    }
    snprintf(s->log_path, sizeof s->log_path, "%s", mainp);
    return 0;
}

// ---- request handlers -----------------------------------------------------

static char *cs_handle_ping(void) {
    char mainp[PATH_MAX] = "";
    int have = cs_main_path(mainp, sizeof mainp) == 0;
    KlBuf b = {0};
    int first = 1;
    if (!reply_ok_begin(&b, &first)) return reply_error("out of memory");
    kv_ll(&b, &first, "proto", CHAT_STATE_PROTO_VERSION);
    kv_ll(&b, &first, "pid", (long long)kl_process_id());
    kv_str(&b, &first, "journal", have ? mainp : "");
    kv_bool(&b, &first, "encrypted",
            have && kl_atrest_file_is_encrypted(mainp) == 1);
    return reply_ok_done(&b);
}

static char *cs_req_str(const char *line, const char *key) {
    return cs_reply_str(line, key);
}

static char *cs_handle_open(DaemonChatState *s, const char *line,
                            const char *path) {
    int create = cs_reply_bool(line, "create", 0);
    int existed = kl_file_exists(path);
    if (!create && !existed)
        return reply_error("main chat journal does not exist");
    char e[256] = "";
    if (cs_ensure_log(s, create, e, sizeof e) != 0)
        return reply_error(e[0] ? e : "cannot open the journal");
    KlBuf b = {0};
    int first = 1;
    if (!reply_ok_begin(&b, &first)) return reply_error("out of memory");
    kv_ll(&b, &first, "count", slog_count(s->log));
    kv_bool(&b, &first, "created", create && !existed);
    return reply_ok_done(&b);
}

static char *cs_handle_count(DaemonChatState *s) {
    char e[256] = "";
    if (cs_ensure_log(s, 0, e, sizeof e) != 0)
        return reply_error(e[0] ? e : "cannot open the journal");
    KlBuf b = {0};
    int first = 1;
    if (!reply_ok_begin(&b, &first)) return reply_error("out of memory");
    kv_ll(&b, &first, "count", slog_count(s->log));
    return reply_ok_done(&b);
}

static char *cs_handle_append(DaemonChatState *s, const char *line) {
    char *role = cs_req_str(line, "role");
    char *text = cs_req_str(line, "text");
    char *person = cs_req_str(line, "person");
    char *tool = cs_req_str(line, "tool");
    if (!role || !text) {
        free(role); free(text); free(person); free(tool);
        return reply_error("append needs role and text");
    }
    char e[256] = "";
    if (cs_ensure_log(s, 1, e, sizeof e) != 0) {
        free(role); free(text); free(person); free(tool);
        return reply_error(e[0] ? e : "cannot open the journal");
    }
    int rc = slog_append_meta(s->log, role, text, person, tool);
    free(role); free(text); free(person); free(tool);
    if (rc != 0) return reply_error("cannot append to the main chat journal");
    KlBuf b = {0};
    int first = 1;
    if (!reply_ok_begin(&b, &first)) return reply_error("out of memory");
    kv_ll(&b, &first, "count", slog_count(s->log));
    return reply_ok_done(&b);
}

static char *cs_handle_read(DaemonChatState *s, const char *line) {
    long long idx = 0;
    if (!cs_reply_ll_get(line, "index", &idx))
        return reply_error("read needs an index");
    if (idx < 0 || idx > INT_MAX) return reply_error("index out of range");
    char e[256] = "";
    if (cs_ensure_log(s, 0, e, sizeof e) != 0)
        return reply_error(e[0] ? e : "cannot open the journal");
    char *role = NULL, *text = NULL;
    long long ts = 0;
    if (slog_read_ts(s->log, (int)idx, &role, &text, &ts) != 0) {
        free(role); free(text);
        return reply_error("record index out of range");
    }
    KlBuf b = {0};
    int first = 1;
    if (!reply_ok_begin(&b, &first)) {
        free(role); free(text);
        return reply_error("out of memory");
    }
    kv_str(&b, &first, "role", role ? role : "");
    kv_str(&b, &first, "text", text ? text : "");
    kv_ll(&b, &first, "ts", ts);
    free(role); free(text);
    return reply_ok_done(&b);
}

static char *cs_handle_visible_back(DaemonChatState *s, const char *line) {
    long long back = 0;
    if (!cs_reply_ll_get(line, "back", &back))
        return reply_error("visible_back needs back");
    if (back < 0 || back > INT_MAX) return reply_error("back out of range");
    char e[256] = "";
    if (cs_ensure_log(s, 0, e, sizeof e) != 0)
        return reply_error(e[0] ? e : "cannot open the journal");
    int idx = slog_visible_back(s->log, (int)back);
    KlBuf b = {0};
    int first = 1;
    if (!reply_ok_begin(&b, &first)) return reply_error("out of memory");
    kv_ll(&b, &first, "index", idx);
    return reply_ok_done(&b);
}

static char *cs_handle_last_role(DaemonChatState *s, const char *line,
                                 const char *path) {
    (void)s;
    char *role = cs_req_str(line, "role");
    if (!role || !*role) {
        free(role);
        return reply_error("last_role needs a role");
    }
    int idx = slog_last_role_record(path, role);
    free(role);
    KlBuf b = {0};
    int first = 1;
    if (!reply_ok_begin(&b, &first)) return reply_error("out of memory");
    kv_ll(&b, &first, "index", idx);
    return reply_ok_done(&b);
}

static char *cs_handle_peek(const char *path) {
    int count = 0;
    char *first_text = NULL;
    if (slog_peek(path, &count, &first_text) != 0) {
        free(first_text);
        return reply_error("cannot read the main chat journal");
    }
    KlBuf b = {0};
    int first = 1;
    if (!reply_ok_begin(&b, &first)) {
        free(first_text);
        return reply_error("out of memory");
    }
    kv_ll(&b, &first, "count", count);
    if (first_text) kv_str(&b, &first, "first", first_text);
    free(first_text);
    return reply_ok_done(&b);
}

static char *cs_handle_meta_read(const char *path) {
    SlogMeta m;
    if (slog_meta_read(path, &m) != 0)
        return reply_error("journal metadata is missing or unreadable");
    KlBuf b = {0};
    int first = 1;
    if (!reply_ok_begin(&b, &first)) return reply_error("out of memory");
    kv_str(&b, &first, "model", m.model);
    kv_ll(&b, &first, "ctx", m.ctx);
    kv_str(&b, &first, "version", m.version);
    return reply_ok_done(&b);
}

static char *cs_handle_meta_write(const char *line, const char *path) {
    char *model = cs_req_str(line, "model");
    char *version = cs_req_str(line, "version");
    long long ctx = -1;
    if (!cs_reply_ll_get(line, "ctx", &ctx) || ctx < -1 || ctx > INT_MAX) {
        free(model); free(version);
        return reply_error("meta_write needs ctx");
    }
    int rc = slog_meta_write(path, model ? model : "", (int)ctx,
                             version ? version : "");
    free(model); free(version);
    if (rc != 0) return reply_error("cannot write journal metadata");
    KlBuf b = {0};
    int first = 1;
    if (!reply_ok_begin(&b, &first)) return reply_error("out of memory");
    return reply_ok_done(&b);
}

static char *cs_handle_compact_append(const char *line, const char *path) {
    long long boundary = 0, keep = 0, compactions = 0;
    if (!cs_reply_ll_get(line, "boundary", &boundary) ||
        !cs_reply_ll_get(line, "keep", &keep) ||
        !cs_reply_ll_get(line, "compactions", &compactions) ||
        boundary < 0 || keep < 0 || compactions < 0 ||
        boundary > INT_MAX || keep > INT_MAX || compactions > INT_MAX)
        return reply_error("compact_append needs boundary, keep and compactions");
    char *summary = cs_req_str(line, "summary");
    int rc = slog_compact_append(path, (int)boundary, (int)keep,
                                 (int)compactions, summary ? summary : "");
    free(summary);
    if (rc != 0) return reply_error("cannot write the compaction sidecar");
    KlBuf b = {0};
    int first = 1;
    if (!reply_ok_begin(&b, &first)) return reply_error("out of memory");
    return reply_ok_done(&b);
}

static char *cs_handle_compact_load(const char *path) {
    SlogCompact comp;
    int found = slog_compact_load(path, &comp) == 1;
    KlBuf b = {0};
    int first = 1;
    if (!reply_ok_begin(&b, &first)) {
        if (found) slog_compact_free(&comp);
        return reply_error("out of memory");
    }
    kv_bool(&b, &first, "found", found);
    if (found) {
        kv_ll(&b, &first, "boundary", comp.boundary);
        kv_ll(&b, &first, "keep", comp.keep);
        kv_ll(&b, &first, "compactions", comp.compactions);
        kv_ll(&b, &first, "ts", comp.ts);
        kv_str(&b, &first, "summary", comp.summary ? comp.summary : "");
        slog_compact_free(&comp);
    }
    return reply_ok_done(&b);
}

static char *cs_handle_request(DaemonChatState *s, const char *line) {
    char *op = cs_req_str(line, "op");
    if (!op || !*op) {
        free(op);
        return reply_error("request needs op");
    }
    char *reply = NULL;
    if (!strcmp(op, "ping")) {
        free(op);
        return cs_handle_ping();
    }
    char *path = cs_req_str(line, "path");
    if (!path || !cs_path_allowed(path)) {
        free(op); free(path);
        return reply_error("path is not the daemon-owned main chat journal");
    }
    if (!strcmp(op, "journal_open")) {
        reply = cs_handle_open(s, line, path);
    } else if (!strcmp(op, "journal_count")) {
        reply = cs_handle_count(s);
    } else if (!strcmp(op, "journal_append")) {
        reply = cs_handle_append(s, line);
    } else if (!strcmp(op, "journal_read")) {
        reply = cs_handle_read(s, line);
    } else if (!strcmp(op, "journal_visible_back")) {
        reply = cs_handle_visible_back(s, line);
    } else if (!strcmp(op, "journal_last_role")) {
        reply = cs_handle_last_role(s, line, path);
    } else if (!strcmp(op, "journal_peek")) {
        reply = cs_handle_peek(path);
    } else if (!strcmp(op, "meta_read")) {
        reply = cs_handle_meta_read(path);
    } else if (!strcmp(op, "meta_write")) {
        reply = cs_handle_meta_write(line, path);
    } else if (!strcmp(op, "compact_append")) {
        reply = cs_handle_compact_append(line, path);
    } else if (!strcmp(op, "compact_load")) {
        reply = cs_handle_compact_load(path);
    } else {
        reply = reply_error("unknown op");
    }
    free(op);
    free(path);
    return reply;
}

// ---- server lifecycle -----------------------------------------------------

static void cs_serve_conn(DaemonChatState *s, KlSocket c) {
    CsLineReader r;
    cs_reader_init(&r);
    char err[256] = "";
    char *line = NULL;
    int rr = cs_read_line(c, &r, &line, 5000, err, sizeof err);
    cs_reader_free(&r);
    char *reply = NULL;
    if (rr == 1) {
        int old = slog_local_mode();
        slog_set_local_mode(1);
        reply = cs_handle_request(s, line);
        slog_set_local_mode(old);
        free(line);
    } else if (rr == 0) {
        reply = reply_error("empty request");
    } else if (rr == -2) {
        reply = reply_error("request line too long");
    } else if (rr == -3) {
        reply = reply_error("timed out reading request");
    } else {
        reply = reply_error("cannot read request");
    }
    if (!reply) reply = reply_error("out of memory");
    size_t n = strlen(reply);
    char werr[128] = "";
    char *out = malloc(n + 2);
    if (out) {
        memcpy(out, reply, n);
        out[n] = '\n';
        out[n + 1] = 0;
        (void)cs_send_all(c, out, n + 1, werr, sizeof werr);
        free(out);
    }
    free(reply);
}

DaemonChatState *daemon_chat_state_start(const char *sock_path,
                                         char *err, size_t errcap) {
    if (err && errcap) err[0] = 0;
    char path[PATH_MAX];
    if (chat_state_default_socket(sock_path, path, sizeof path) != 0) {
        cs_err(err, errcap, "chat-state socket path is too long");
        return NULL;
    }
    // Refuse to steal a live socket from another daemon. A stale path (no
    // listener) is unlinked by kl_socket_local_listen below.
    KlSocket probe = KL_SOCKET_INVALID;
    char perr[128] = "";
    if (kl_socket_local_connect(&probe, path, 0, perr, sizeof perr) == 0) {
        kl_socket_close(probe);
        cs_err(err, errcap, "another kepler daemon already owns the "
                            "chat-state socket");
        return NULL;
    }
    if (cs_mkdir_parent(path) != 0) {
        cs_err(err, errcap, "cannot create the chat-state socket directory");
        return NULL;
    }
    DaemonChatState *s = calloc(1, sizeof *s);
    if (!s) {
        cs_err(err, errcap, "out of memory");
        return NULL;
    }
    s->listen_fd = KL_SOCKET_INVALID;
    char lerr[256] = "";
    if (kl_socket_local_listen(&s->listen_fd, path, 16, lerr,
                               sizeof lerr) != 0) {
        if (err && errcap)
            snprintf(err, errcap, "%s",
                     lerr[0] ? lerr : "cannot listen on chat-state socket");
        free(s);
        return NULL;
    }
    snprintf(s->path, sizeof s->path, "%s", path);
    return s;
}

void daemon_chat_state_poll(DaemonChatState *s, int timeout_ms) {
    if (!s || s->listen_fd == KL_SOCKET_INVALID) {
        if (timeout_ms > 0) kl_sleep_ms(timeout_ms);
        return;
    }
    int wait = timeout_ms < 0 ? 0 : timeout_ms;
    int handled = 0;
    for (;;) {
        KlSocketPoll p = { s->listen_fd, KL_SOCKET_POLL_READ, 0 };
        char perr[128] = "";
        int pr = kl_socket_poll(&p, 1, wait, perr, sizeof perr);
        if (pr <= 0) break;
        if (!(p.revents & KL_SOCKET_POLL_READ)) break;
        KlSocket c = KL_SOCKET_INVALID;
        char aerr[128] = "";
        if (kl_socket_accept(s->listen_fd, &c, aerr, sizeof aerr) != 0)
            break;
        if (cs_peer_allowed(c)) cs_serve_conn(s, c);
        kl_socket_close(c);
        handled++;
        wait = 0;   // drain queued connections, then return to the caller
        if (handled > 64) break;
    }
}

void daemon_chat_state_stop(DaemonChatState *s) {
    if (!s) return;
    if (s->listen_fd != KL_SOCKET_INVALID) {
        kl_socket_close(s->listen_fd);
        s->listen_fd = KL_SOCKET_INVALID;
    }
    if (s->path[0]) kl_file_remove(s->path, NULL, 0);
    if (s->log) slog_close(s->log);
    s->log = NULL;
    free(s);
}

const char *daemon_chat_state_path(const DaemonChatState *s) {
    return s ? s->path : NULL;
}
