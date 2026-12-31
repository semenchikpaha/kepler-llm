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
#include "chat_sidecars.h"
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

#define CS_MAX_LEASES 64

typedef struct {
    char path[PATH_MAX];
    void *lock;
    long long token;
    long pid;
    unsigned long long start_id;
} CsLockLease;

struct DaemonChatState {
    KlSocket listen_fd;
    char path[PATH_MAX];
    SessionLog *log;
    char log_path[PATH_MAX];
    CsLockLease leases[CS_MAX_LEASES];
    int nleases;
    long long next_token;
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

static char *reply_error_flag(const char *msg, int too_large) {
    if (!too_large) return reply_error(msg);
    KlBuf b = {0};
    if (kl_buf_s(&b, "{\"ok\":false,\"error\":") ||
        kl_json_quote(&b, msg ? msg : "error") ||
        kl_buf_s(&b, ",\"too_large\":true}")) {
        kl_buf_free(&b);
        return strdup("{\"ok\":false,\"error\":\"out of memory\"}");
    }
    return b.p;
}

static char *reply_not_owner(const char *msg) {
    KlBuf b = {0};
    if (kl_buf_s(&b, "{\"ok\":false,\"not_owner\":true,\"error\":") ||
        kl_json_quote(&b, msg ? msg : "path is not daemon-owned") ||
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

// Sidecars the daemon owns beside the main chat journal. The daemon must
// never become a generic file server, so only these exact suffixes of the
// configured main journal are accepted.
static const char *cs_sidecar_allowed(const char *path) {
    static const char *const ext[] = {
        ".kv", ".queue", ".park", ".allow", ".deny",
    };
    char mainp[PATH_MAX];
    if (!path || !*path || cs_main_path(mainp, sizeof mainp) != 0)
        return NULL;
    size_t n = strlen(mainp);
    if (strncmp(path, mainp, n) == 0) {
        const char *sfx = path + n;
        for (size_t i = 0; i < sizeof ext / sizeof ext[0]; i++)
            if (!strcmp(sfx, ext[i])) return ext[i];
    }
    char tabs[PATH_MAX];
    if (chat_tabs_state_path(tabs, sizeof tabs) == 0 &&
        strcmp(path, tabs) == 0)
        return "tabs.state";
    return NULL;
}

static size_t cs_sidecar_limit(const char *suffix) {
    return suffix && !strcmp(suffix, ".kv") ? (size_t)CHAT_STATE_SIDECAR_MAX
                                            : (16u << 20);
}

static int cs_lock_path_allowed(const char *path) {
    char mainp[PATH_MAX], lockp[PATH_MAX];
    if (!path || !*path || cs_main_path(mainp, sizeof mainp) != 0) return 0;
    if (snprintf(lockp, sizeof lockp, "%s.run.lock", mainp) >=
        (int)sizeof lockp)
        return 0;
    return strcmp(path, lockp) == 0;
}

static int cs_lock_stale(const CsLockLease *l) {
    if (l->pid <= 0 || !kl_process_exists(l->pid)) return 1;
    if (l->start_id) {
        unsigned long long sid = kl_process_start_id(l->pid);
        if (sid && sid != l->start_id) return 1;
    }
    return 0;
}

static void cs_lock_drop(DaemonChatState *s, int idx) {
    if (!s || idx < 0 || idx >= s->nleases) return;
    if (s->leases[idx].lock) kl_file_unlock(s->leases[idx].lock);
    if (idx + 1 < s->nleases)
        memmove(&s->leases[idx], &s->leases[idx + 1],
                sizeof s->leases[0] * (size_t)(s->nleases - idx - 1));
    s->nleases--;
    memset(&s->leases[s->nleases], 0, sizeof s->leases[0]);
}

static void cs_lock_reap(DaemonChatState *s) {
    if (!s) return;
    for (int i = 0; i < s->nleases; ) {
        if (cs_lock_stale(&s->leases[i])) cs_lock_drop(s, i);
        else i++;
    }
}

static CsLockLease *cs_lock_find(DaemonChatState *s, long long token) {
    if (!s) return NULL;
    for (int i = 0; i < s->nleases; i++)
        if (s->leases[i].token == token) return &s->leases[i];
    return NULL;
}

static int cs_send_line(KlSocket c, const char *line) {
    char werr[128] = "";
    size_t n = line ? strlen(line) : 0;
    char *out = malloc(n + 2);
    if (!out) return -1;
    if (n) memcpy(out, line, n);
    out[n] = '\n';
    out[n + 1] = 0;
    int rc = cs_send_all(c, out, n + 1, werr, sizeof werr);
    free(out);
    return rc;
}

static int cs_read_payload(KlSocket c, char *buf, size_t n) {
    while (n) {
        char rerr[128] = "";
        long got = kl_socket_read(c, buf, n, rerr, sizeof rerr);
        if (got <= 0) return -1;
        buf += got;
        n -= (size_t)got;
    }
    return 0;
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

static char *cs_handle_read_offset(const char *line, const char *path) {
    long long off = -1;
    if (!cs_reply_ll_get(line, "off", &off) || off < 0)
        return reply_error("journal_read_offset needs a valid off");
    char *role = NULL, *text = NULL, *person = NULL, *tool = NULL;
    long long ts = 0;
    int rc = slog_read_offset_ex(path, off, &role, &text, &ts, &person, &tool);
    if (rc != 0) {
        free(role); free(text); free(person); free(tool);
        return reply_error("cannot read the main chat journal at that offset");
    }
    KlBuf b = {0};
    int first = 1;
    if (!reply_ok_begin(&b, &first)) {
        free(role); free(text); free(person); free(tool);
        return reply_error("out of memory");
    }
    kv_str(&b, &first, "role", role ? role : "");
    kv_str(&b, &first, "text", text ? text : "");
    kv_ll(&b, &first, "ts", ts);
    kv_str(&b, &first, "person", person ? person : "");
    kv_str(&b, &first, "tool", tool ? tool : "");
    free(role); free(text); free(person); free(tool);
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

static char *cs_reply_lock(int locked, long long token) {
    KlBuf b = {0};
    int first = 1;
    if (!reply_ok_begin(&b, &first)) return reply_error("out of memory");
    kv_bool(&b, &first, "locked", locked);
    if (locked) kv_ll(&b, &first, "token", token);
    return reply_ok_done(&b);
}

static char *cs_handle_lock_try(DaemonChatState *s, const char *line) {
    char *path = cs_req_str(line, "path");
    long long pid = 0;
    long long start = 0;
    if (!path || !cs_lock_path_allowed(path)) {
        free(path);
        return reply_not_owner("path is not the daemon-owned journal lock");
    }
    if (!cs_reply_ll_get(line, "pid", &pid) || pid <= 0 ||
        !cs_reply_ll_get(line, "start", &start) || start < 0) {
        free(path);
        return reply_error("lock_try needs pid and start");
    }
    cs_lock_reap(s);
    for (int i = 0; i < s->nleases; i++) {
        if (!strcmp(s->leases[i].path, path)) {
            free(path);
            return cs_reply_lock(0, 0);
        }
    }
    if (s->nleases >= CS_MAX_LEASES) {
        free(path);
        return reply_error("too many journal locks");
    }
    char err[256] = "";
    void *lk = kl_file_lock(path, 1, 1, err, sizeof err);
    if (!lk) {
        int busy = strstr(err, "locked") != NULL ||
                   strstr(err, "lock violation") != NULL;
        free(path);
        return busy ? cs_reply_lock(0, 0) : reply_error("cannot lock the journal");
    }
    CsLockLease *l = &s->leases[s->nleases++];
    memset(l, 0, sizeof *l);
    snprintf(l->path, sizeof l->path, "%s", path);
    free(path);
    l->lock = lk;
    l->token = ++s->next_token;
    l->pid = (long)pid;
    l->start_id = (unsigned long long)start;
    return cs_reply_lock(1, l->token);
}

static char *cs_handle_lock_release(DaemonChatState *s, const char *line) {
    long long token = 0;
    if (!cs_reply_ll_get(line, "token", &token) || token <= 0)
        return reply_error("lock_release needs token");
    for (int i = 0; i < s->nleases; i++) {
        if (s->leases[i].token == token) {
            cs_lock_drop(s, i);
            break;
        }
    }
    KlBuf b = {0};
    int first = 1;
    if (!reply_ok_begin(&b, &first)) return reply_error("out of memory");
    return reply_ok_done(&b);
}

static char *cs_handle_lock_transfer(DaemonChatState *s, const char *line) {
    long long token = 0, pid = 0, start = 0;
    if (!cs_reply_ll_get(line, "token", &token) || token <= 0 ||
        !cs_reply_ll_get(line, "pid", &pid) || pid <= 0 ||
        !cs_reply_ll_get(line, "start", &start) || start < 0)
        return reply_error("lock_transfer needs token, pid and start");
    CsLockLease *l = cs_lock_find(s, token);
    if (!l) return reply_error("unknown journal lock");
    l->pid = (long)pid;
    l->start_id = (unsigned long long)start;
    KlBuf b = {0};
    int first = 1;
    if (!reply_ok_begin(&b, &first)) return reply_error("out of memory");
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
    if (op && !strcmp(op, "lock_try")) {
        free(op); free(path);
        return cs_handle_lock_try(s, line);
    }
    if (op && !strcmp(op, "lock_release")) {
        free(op); free(path);
        return cs_handle_lock_release(s, line);
    }
    if (op && !strcmp(op, "lock_transfer")) {
        free(op); free(path);
        return cs_handle_lock_transfer(s, line);
    }
    if (op && !strcmp(op, "sidecar_remove")) {
        free(op);
        if (!path || !cs_sidecar_allowed(path)) {
            free(path);
            return reply_not_owner("path is not a daemon-owned chat sidecar");
        }
        int rrc = kl_file_remove(path, NULL, 0);
        int missing = rrc != 0 && !kl_file_exists(path);
        free(path);
        if (rrc != 0 && !missing)
            return reply_error("cannot remove the chat sidecar");
        return strdup("{\"ok\":true}");
    }
    if (!path || !cs_path_allowed(path)) {
        free(op); free(path);
        return reply_not_owner("path is not the daemon-owned main chat journal");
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
    } else if (!strcmp(op, "journal_read_offset")) {
        reply = cs_handle_read_offset(line, path);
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

static void cs_handle_sidecar_write(DaemonChatState *s, KlSocket c,
                                    const char *line, const char *path,
                                    const char *suffix) {
    (void)s;
    long long sz = -1;
    if (!cs_reply_ll_get(line, "size", &sz) || sz < 0) {
        char *e = reply_error("sidecar_write needs a size");
        cs_send_line(c, e);
        free(e);
        return;
    }
    size_t limit = cs_sidecar_limit(suffix);
    if ((unsigned long long)sz > (unsigned long long)limit) {
        char *e = reply_error_flag("sidecar too large", 1);
        cs_send_line(c, e);
        free(e);
        return;
    }
    size_t n = (size_t)sz;
    if (cs_send_line(c, "{\"ok\":true,\"ready\":true}") != 0) return;
    char *buf = n ? malloc(n) : NULL;
    if (n && !buf) {
        char *e = reply_error("out of memory");
        cs_send_line(c, e);
        free(e);
        return;
    }
    if (n && cs_read_payload(c, buf, n) != 0) {
        free(buf);
        char *e = reply_error("connection closed mid-payload");
        cs_send_line(c, e);
        free(e);
        return;
    }
    int rc = kl_atrest_write_file(path, buf ? buf : "", n, 0600, 0, NULL,
                                  0);
    if (buf) {
        memset(buf, 0, n);
        free(buf);
    }
    char *e = rc == 0 ? strdup("{\"ok\":true}")
                      : reply_error("cannot write the chat sidecar");
    if (!e) e = reply_error("out of memory");
    cs_send_line(c, e);
    free(e);
}

static void cs_handle_sidecar_read(DaemonChatState *s, KlSocket c,
                                    const char *line, const char *path,
                                    const char *suffix) {
    (void)s;
    long long mx = -1;
    size_t limit = cs_sidecar_limit(suffix);
    if (cs_reply_ll_get(line, "max", &mx)) {
        if (mx < 0) {
            char *e = reply_error("sidecar_read max is invalid");
            cs_send_line(c, e);
            free(e);
            return;
        }
        if ((unsigned long long)mx < (unsigned long long)limit)
            limit = (size_t)mx;
    }
    char *blob = NULL;
    size_t len = 0;
    char derr[160] = "";
    int rc = kl_atrest_read_file(path, limit, 0, &blob, &len, derr,
                                 sizeof derr);
    if (rc == -2 || (rc != 0 && strstr(derr, "too large"))) {
        char *e = reply_error_flag("sidecar too large", 1);
        cs_send_line(c, e);
        free(e);
        return;
    }
    if (rc != 0) {
        free(blob);
        char *e = reply_error("cannot read the chat sidecar");
        cs_send_line(c, e);
        free(e);
        return;
    }
    KlBuf b = {0};
    int first = 1;
    if (!reply_ok_begin(&b, &first)) {
        free(blob);
        char *e = reply_error("out of memory");
        cs_send_line(c, e);
        free(e);
        return;
    }
    kv_ll(&b, &first, "size", (long long)len);
    char *hdr = reply_ok_done(&b);
    if (cs_send_line(c, hdr) == 0 && len && blob) {
        char werr[128] = "";
        (void)cs_send_all(c, blob, len, werr, sizeof werr);
    }
    free(hdr);
    if (blob) {
        memset(blob, 0, len);
        free(blob);
    }
}

typedef struct {
    KlSocket c;
    int failed;
} CsScanStream;

static int cs_scan_visit(void *v, int index, const char *role,
                         const char *text, long long ts, long long off,
                         const char *person, const char *tool) {
    CsScanStream *x = v;
    KlBuf b = {0};
    int first = 1;
    if (!reply_ok_begin(&b, &first)) {
        x->failed = 1;
        return 1;
    }
    kv_ll(&b, &first, "index", index);
    kv_str(&b, &first, "role", role ? role : "");
    kv_str(&b, &first, "text", text ? text : "");
    kv_ll(&b, &first, "ts", ts);
    kv_ll(&b, &first, "off", off);
    kv_str(&b, &first, "person", person ? person : "");
    kv_str(&b, &first, "tool", tool ? tool : "");
    char *line = reply_ok_done(&b);
    int rc = cs_send_line(x->c, line);
    free(line);
    if (rc != 0) {
        x->failed = 1;
        return 1;
    }
    return 0;
}

static void cs_handle_scan(KlSocket c, const char *path) {
    CsScanStream x;
    x.c = c;
    x.failed = 0;
    int rc = slog_scan_file_ex(path, cs_scan_visit, &x);
    if (x.failed) return;
    if (rc != 0) {
        char *e = reply_error("cannot scan the main chat journal");
        cs_send_line(c, e);
        free(e);
        return;
    }
    KlBuf b = {0};
    int first = 1;
    if (!reply_ok_begin(&b, &first)) {
        char *e = reply_error("out of memory");
        cs_send_line(c, e);
        free(e);
        return;
    }
    kv_bool(&b, &first, "done", 1);
    char *end = reply_ok_done(&b);
    cs_send_line(c, end);
    free(end);
}

static void cs_serve_conn(DaemonChatState *s, KlSocket c) {
    CsLineReader r;
    cs_reader_init(&r);
    char err[256] = "";
    char *line = NULL;
    int rr = cs_read_line(c, &r, &line, 5000, err, sizeof err);
    cs_reader_free(&r);
    if (rr != 1) {
        char *reply = rr == 0 ? reply_error("empty request")
                    : rr == -2 ? reply_error("request line too long")
                    : rr == -3 ? reply_error("timed out reading request")
                               : reply_error("cannot read request");
        if (!reply) reply = reply_error("out of memory");
        cs_send_line(c, reply);
        free(reply);
        free(line);
        return;
    }
    int old = slog_local_mode();
    slog_set_local_mode(1);
    char *op = cs_reply_str(line, "op");
    char *path = cs_reply_str(line, "path");
    const char *sfx = path ? cs_sidecar_allowed(path) : NULL;
    if (op && !strcmp(op, "journal_scan")) {
        if (!path || !cs_path_allowed(path)) {
            char *e = reply_not_owner("path is not the daemon-owned main chat journal");
            cs_send_line(c, e);
            free(e);
        } else {
            cs_handle_scan(c, path);
        }
        slog_set_local_mode(old);
        free(op); free(path); free(line);
        return;
    }
    if (op && !strcmp(op, "sidecar_write")) {
        if (!path || !sfx) {
            char *e = reply_not_owner("path is not a daemon-owned chat sidecar");
            cs_send_line(c, e);
            free(e);
        } else {
            cs_handle_sidecar_write(s, c, line, path, sfx);
        }
        slog_set_local_mode(old);
        free(op); free(path); free(line);
        return;
    }
    if (op && !strcmp(op, "sidecar_read")) {
        if (!path || !sfx) {
            char *e = reply_not_owner("path is not a daemon-owned chat sidecar");
            cs_send_line(c, e);
            free(e);
        } else {
            cs_handle_sidecar_read(s, c, line, path, sfx);
        }
        slog_set_local_mode(old);
        free(op); free(path); free(line);
        return;
    }
    char *reply = cs_handle_request(s, line);
    slog_set_local_mode(old);
    if (!reply) reply = reply_error("out of memory");
    cs_send_line(c, reply);
    free(reply);
    free(op); free(path); free(line);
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
    cs_lock_reap(s);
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
    while (s->nleases > 0) cs_lock_drop(s, s->nleases - 1);
    free(s);
}

const char *daemon_chat_state_path(const DaemonChatState *s) {
    return s ? s->path : NULL;
}
