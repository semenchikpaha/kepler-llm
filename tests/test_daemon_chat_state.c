#if defined(_WIN32)
// POSIX-only integration harness (fork/exec/shell/sockets); the
// Windows port tracks this test under docs/open-issues.md.
#include <stdio.h>
int main(void) {
    printf("SKIP test_daemon_chat_state: POSIX integration harness\n");
    return 0;
}
#else
// test_daemon_chat_state.c — daemon-owned main chat journal over its local
// socket: proxy append/read/count/meta/compact operations, shared state
// between clients, path isolation, at-rest passphrase kept only in the
// daemon, transparent fallback when the daemon is gone, and the real
// `kepler daemon` startup wiring.
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1
#include "chat_state_proto.h"
#include "daemon_chat_state.h"
#include "session_log.h"
#include "session_tabs.h"
#include "kl_crypto.h"
#include "kl_platform.h"
#include "kl_util.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int count_visit(void *ctx, const char *role, const char *text) {
    (void)role; (void)text;
    (*(int *)ctx)++;
    return 0;
}

typedef struct {
    int n;
    int last_idx;
    long long last_ts;
    long long last_off;
    char last_role[32];
    char last_text[128];
    char last_person[32];
    char last_tool[32];
} ScanRec;

static int stop_visit(void *ctx, int index, const char *role,
                      const char *text, long long ts, long long off) {
    (void)index; (void)role; (void)text; (void)ts; (void)off;
    (*(int *)ctx)++;
    return 1;
}

static int scan_rec_cb(void *ctx, int index, const char *role,
                       const char *text, long long ts, long long off,
                       const char *person, const char *tool) {
    ScanRec *r = ctx;
    r->n++;
    r->last_idx = index;
    r->last_ts = ts;
    r->last_off = off;
    snprintf(r->last_role, sizeof r->last_role, "%s", role ? role : "");
    snprintf(r->last_text, sizeof r->last_text, "%s", text ? text : "");
    snprintf(r->last_person, sizeof r->last_person, "%s", person ? person : "");
    snprintf(r->last_tool, sizeof r->last_tool, "%s", tool ? tool : "");
    return 0;
}

static int scan_stop_cb(void *ctx, int index, const char *role,
                        const char *text, long long ts, long long off,
                        const char *person, const char *tool) {
    (void)index; (void)role; (void)text; (void)ts; (void)off;
    (void)person; (void)tool;
    (*(int *)ctx)++;
    return 1;
}

static int fails;
static void ok(int cond, const char *what) {
    printf("%-72s %s\n", what, cond ? "OK" : "FAIL");
    if (!cond) fails++;
}

static void sleep_ms(long ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
}

static void unset_all_atrest(void) {
    unsetenv("KEPLER_ATREST_PASSPHRASE");
    unsetenv("KEPLER_ATREST_PASSPHRASE_FILE");
    kl_atrest_clear_session();
}

static int wait_socket(const char *sock, int ms) {
    for (int i = 0; i < ms; i += 20) {
        KlSocket fd = KL_SOCKET_INVALID;
        char err[128] = "";
        if (kl_socket_local_connect(&fd, sock, 0, err, sizeof err) == 0) {
            kl_socket_close(fd);
            return 1;
        }
        sleep_ms(20);
    }
    return 0;
}

static int file_contains(const char *path, const char *needle) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    if (n < 0) { fclose(f); return 0; }
    fseek(f, 0, SEEK_SET);
    char *buf = malloc((size_t)n + 1);
    if (!buf) { fclose(f); return 0; }
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    buf[got] = 0;
    int found = 0;
    size_t nl = strlen(needle);
    for (size_t i = 0; i + nl <= got; i++) {
        if (!memcmp(buf + i, needle, nl)) { found = 1; break; }
    }
    free(buf);
    return found;
}

// Child server process. When `unlock` is true it consumes the inherited
// at-rest passphrase once, keeps it in the thread-local session state and
// removes it from its environment (the real headless daemon flow).
static volatile sig_atomic_t g_child_stop;
static void child_on_term(int sig) { (void)sig; g_child_stop = 1; }

static pid_t start_server_child(const char *sock, int unlock) {
    pid_t pid = fork();
    if (pid != 0) return pid;
    if (unlock) {
        char e[256] = "";
        if (kl_atrest_unlock(e, sizeof e) != 0) _exit(30);
        unsetenv("KEPLER_ATREST_PASSPHRASE");
        unsetenv("KEPLER_ATREST_PASSPHRASE_FILE");
    }
    signal(SIGTERM, child_on_term);
    slog_set_local_mode(1);
    char err[256] = "";
    DaemonChatState *s = daemon_chat_state_start(sock, err, sizeof err);
    if (!s) _exit(31);
    while (!g_child_stop) daemon_chat_state_poll(s, 50);
    daemon_chat_state_stop(s);
    _exit(0);
}

static void stop_child(pid_t pid) {
    if (pid <= 0) return;
    kill(pid, SIGTERM);
    int st = 0;
    for (int i = 0; i < 100; i++) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) return;
        sleep_ms(20);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
}

int main(void) {
    kl_env_set("LC_ALL", "C");
    char root[] = "/tmp/kchatstate-XXXXXX";
    if (!mkdtemp(root)) { perror("mkdtemp"); return 1; }
    char mainp[PATH_MAX], sock[PATH_MAX], other[PATH_MAX];
    snprintf(mainp, sizeof mainp, "%s/plain/chat-main.jsonl", root);
    snprintf(sock, sizeof sock, "%s/plain/daemon.sock", root);
    snprintf(other, sizeof other, "%s/plain/not-main.jsonl", root);

    // ---- plaintext: socket proxy, shared state, isolation, fallback ------
    setenv("KLLM_CHAT_MAIN", "1", 1);
    setenv("KLLM_CHAT_MAIN_JOURNAL", mainp, 1);
    setenv("KEPLER_DAEMON_SOCKET", sock, 1);
    setenv("KLLM_CHAT_LOG_DIR", root, 1);
    unset_all_atrest();
    slog_set_local_mode(0);

    pid_t child = start_server_child(sock, 0);
    ok(wait_socket(sock, 3000), "daemon: local chat-state socket appears");
    struct stat sst;
    ok(stat(sock, &sst) == 0 && (sst.st_mode & 0777) == 0600,
       "daemon: chat-state socket is private (0600)");

    char *ping = cs_req_simple("ping");
    char *reply = NULL;
    int call_ok = 0;
    char err[256] = "";
    int prc = chat_state_call(ping, &reply, &call_ok, err, sizeof err);
    free(ping);
    char *j = reply ? cs_reply_str(reply, "journal") : NULL;
    ok(prc == 0 && call_ok && j && !strcmp(j, mainp) &&
       !cs_reply_bool(reply, "encrypted", 1),
       "daemon: ping reports the main journal in plaintext mode");
    free(j);
    free(reply);

    SessionLog *a = slog_open_path_create(mainp);
    ok(a != NULL, "proxy: open_path_create for the main journal works");
    ok(slog_append_meta(a, "user", "hello from a", "alice", "tool-x") == 0,
       "proxy: append through the daemon succeeds");
    ok(slog_count(a) == 1, "proxy: count advances after remote append");
    char *role = NULL, *text = NULL;
    long long ts = 0;
    ok(slog_read_ts(a, 0, &role, &text, &ts) == 0 &&
       !strcmp(role, "user") && !strcmp(text, "hello from a") && ts > 0,
       "proxy: reads role and text back from the daemon");
    free(role); free(text);

    SessionLog *b = slog_open_path(mainp);
    ok(b != NULL && slog_count(b) == 1,
       "proxy: a second client sees the daemon's record count");
    ok(slog_append(b, "assistant", "reply from b") == 0 &&
       slog_count(a) == 2,
       "proxy: second client appends into the same daemon journal");
    role = text = NULL;
    ok(slog_read(a, 1, &role, &text) == 0 &&
       !strcmp(role, "assistant") && !strcmp(text, "reply from b"),
       "proxy: first client reads the second client's append");
    free(role); free(text);
    ok(kl_file_exists(mainp) && file_contains(mainp, "hello from a") &&
       file_contains(mainp, "reply from b"),
       "proxy: data is persisted as plaintext JSONL on disk");

    ok(slog_meta_write(mainp, "model-x", 4096, "1.2") == 0,
       "proxy: meta_write succeeds through the daemon");
    SlogMeta m;
    ok(slog_meta_read(mainp, &m) == 0 && !strcmp(m.model, "model-x") &&
       m.ctx == 4096 && !strcmp(m.version, "1.2"),
       "proxy: meta_read returns the metadata written by the daemon");

    ok(slog_append(a, SLOG_ROLE_RESET, "") == 0 &&
       slog_last_role_record(mainp, SLOG_ROLE_RESET) == 2,
       "proxy: last_role_record sees internal markers");
    ok(slog_append(a, "user", "after reset") == 0 &&
       slog_visible_back(a, 0) == 3,
       "proxy: visible_back skips internal markers via daemon");
    ok(slog_append(a, SLOG_ROLE_COMPACT, "") == 0 &&
       slog_append(a, "user", "kept") == 0,
       "proxy: compaction boundary and kept record append");
    ok(slog_compact_append(mainp, 4, 5, 1, "digest text") == 0,
       "proxy: compact_append writes the sidecar through daemon");
    SlogCompact comp;
    ok(slog_compact_load(mainp, &comp) == 1 && comp.boundary == 4 &&
       comp.keep == 5 && comp.compactions == 1 &&
       !strcmp(comp.summary, "digest text"),
       "proxy: compact_load reads the sidecar through daemon");
    slog_compact_free(&comp);

    int pn = 0;
    char *first = NULL;
    ok(slog_peek(mainp, &pn, &first) == 0 && pn > 0 && first &&
       !strcmp(first, "hello from a"),
       "proxy: peek returns count and first text via daemon");
    free(first);

    // Tab-sidecars (queue/park/allow/deny) go through the daemon too.
    ok(session_queue_push_back(mainp, "queued one") == 0 &&
       session_queue_count(mainp) == 1,
       "sidecar: queue push/count works through daemon");
    char *qmsg = NULL;
    ok(session_queue_peek(mainp, &qmsg) == 1 && qmsg &&
       !strcmp(qmsg, "queued one"),
       "sidecar: queue peek returns the queued message");
    free(qmsg);
    qmsg = NULL;
    ok(session_queue_pop(mainp, &qmsg) == 1 && qmsg &&
       !strcmp(qmsg, "queued one") && session_queue_count(mainp) == 0,
       "sidecar: queue pop clears the sidecar");
    free(qmsg);
    SessionPark pk;
    memset(&pk, 0, sizeof pk);
    snprintf(pk.tool, sizeof pk.tool, "shell");
    snprintf(pk.args, sizeof pk.args, "{\"cmd\":\"ls\"}");
    snprintf(pk.message, sizeof pk.message, "need approval");
    snprintf(pk.call_id, sizeof pk.call_id, "call-1");
    snprintf(pk.hash, sizeof pk.hash, "feedface");
    ok(session_park_save(mainp, &pk) == 0 && session_park_pending(mainp),
       "sidecar: park save is visible through daemon");
    SessionPark lp;
    ok(session_park_load(mainp, &lp) == 1 && !strcmp(lp.tool, "shell") &&
       !strcmp(lp.hash, "feedface"),
       "sidecar: park load returns the saved approval request");
    ok(session_park_approve(mainp) == 1 && session_allow_pending(mainp) &&
       !session_park_pending(mainp),
       "sidecar: park approve moves the request to allow");
    char allow_tool[SESSION_PARK_TOOL] = "";
    ok(session_allow_take(mainp, allow_tool, sizeof allow_tool) == 1 &&
       !strcmp(allow_tool, "shell") && !session_allow_pending(mainp),
       "sidecar: allow take consumes the one-shot approval");
    ok(session_deny_add(mainp, "deadbeef") == 0 &&
       session_deny_check(mainp, "deadbeef") == 1,
       "sidecar: deny digest round-trips through daemon");
    ok(session_queue_push_back(mainp, "dangerous") == 0, "sidecar: queue for deny");
    memset(&pk, 0, sizeof pk);
    snprintf(pk.tool, sizeof pk.tool, "shell");
    snprintf(pk.message, sizeof pk.message, "dangerous");
    snprintf(pk.hash, sizeof pk.hash, "cafebabe");
    ok(session_park_save(mainp, &pk) == 0 && session_park_deny(mainp) == 1 &&
       session_queue_count(mainp) == 0 &&
       session_deny_check(mainp, "cafebabe") == 1,
       "sidecar: park deny drops the queue item and records deny");

    // Raw sidecar reads/writes preserve binary data (KV snapshots).
    unsigned char bin[4096];
    for (size_t i = 0; i < sizeof bin; i++) bin[i] = (unsigned char)(i * 37u + 11u);
    char kvp[PATH_MAX];
    snprintf(kvp, sizeof kvp, "%s.kv", mainp);
    ok(slog_sidecar_write(kvp, (const char *)bin, sizeof bin) == 0,
       "sidecar: raw kv write succeeds through daemon");
    char *sb = NULL;
    size_t sbn = 0;
    ok(slog_sidecar_read(kvp, sizeof bin + 16, &sb, &sbn) == 0 &&
       sbn == sizeof bin && sb && !memcmp(sb, bin, sizeof bin),
       "sidecar: raw kv read returns identical binary bytes");
    free(sb);
    ok(slog_sidecar_read(kvp, 1024, &sb, &sbn) == -2 && sb == NULL,
       "sidecar: read reports -2 when the blob exceeds max");
    ok(slog_sidecar_remove(kvp) == 0 && !kl_file_exists(kvp),
       "sidecar: remove deletes the kv sidecar through daemon");
    // tabs.state is daemon-owned beside the main journal.
    SessionTabSet tset;
    memset(&tset, 0, sizeof tset);
    tset.active = -1;
    ok(session_tabs_open(&tset, mainp) == 0 &&
       session_tabs_save(&tset) == 0,
       "sidecar: tabs.state saves through the daemon");
    char tabsp[PATH_MAX];
    ok(session_tabs_file(tabsp, sizeof tabsp) == 0 && kl_file_exists(tabsp),
       "sidecar: tabs.state is written beside the sessions dir");
    SessionTabSet tload;
    ok(session_tabs_load(&tload) == 0 && tload.n == 1 &&
       !strcmp(tload.tab[0].path, mainp) && tload.active == 0,
       "sidecar: tabs.state restores through the daemon");
    // The per-journal lock is a daemon lease for the main journal.
    void *lk1 = session_lock_try(mainp);
    ok(lk1 != NULL, "lock: main journal lock is acquired through the daemon");
    ok(session_lock_try(mainp) == NULL,
       "lock: a second acquire reports busy through the daemon");
    session_lock_release(lk1);
    void *lk2 = session_lock_try(mainp);
    ok(lk2 != NULL, "lock: release makes the lock available again");
    session_lock_release(lk2);
    int lpipe[2];
    int have_pipe = pipe(lpipe) == 0;
    pid_t lc = have_pipe ? fork() : -1;
    if (lc == 0) {
        close(lpipe[0]);
        void *cl = session_lock_try(mainp);
        char b = cl ? '1' : '0';
        ssize_t wr = write(lpipe[1], &b, 1);
        (void)wr;
        close(lpipe[1]);
        if (cl) sleep_ms(900);
        _exit(cl ? 0 : 2);
    }
    if (lc > 0) {
        close(lpipe[1]);
        char b = 0;
        ssize_t rd = read(lpipe[0], &b, 1);
        close(lpipe[0]);
        ok(rd == 1 && b == '1' && session_lock_try(mainp) == NULL,
           "lock: lease held by another live worker reports busy");
        int lst = 0;
        waitpid(lc, &lst, 0);
        void *lk3 = session_lock_try(mainp);
        ok(lk3 != NULL,
           "lock: lease of a crashed worker is reaped by the daemon");
        session_lock_release(lk3);
    } else {
        ok(0, "lock: could not fork the lease worker");
    }
    // A request for anything other than the configured main journal must be
    // rejected and must not create the other file.
    char *req = cs_req_journal_open(other, 1);
    reply = NULL; call_ok = 0;
    prc = chat_state_call(req, &reply, &call_ok, err, sizeof err);
    free(req);
    ok(prc == 0 && !call_ok && !kl_file_exists(other),
       "daemon: rejects requests for non-main paths");
    free(reply);
    char otherq[PATH_MAX];
    snprintf(otherq, sizeof otherq, "%s.queue", other);
    req = cs_req_sidecar_write(otherq, 4);
    int wok = 1;
    reply = NULL;
    prc = chat_state_blob_write(req, "evil", 4, &wok, &reply, err, sizeof err);
    free(req);
    ok(prc == -1 && !wok && !kl_file_exists(otherq),
       "daemon: rejects sidecar requests for non-main paths");
    free(reply);
    char evilp[PATH_MAX];
    snprintf(evilp, sizeof evilp, "%s.evil", mainp);
    req = cs_req_sidecar_write(evilp, 4);
    wok = 1;
    reply = NULL;
    prc = chat_state_blob_write(req, "evil", 4, &wok, &reply, err, sizeof err);
    free(req);
    ok(prc == -1 && !wok && !kl_file_exists(evilp),
       "daemon: rejects unknown sidecar suffixes of the main journal");
    free(reply);
    req = cs_req_journal_path("sidecar_remove", otherq);
    reply = NULL;
    call_ok = 0;
    prc = chat_state_call(req, &reply, &call_ok, err, sizeof err);
    free(req);
    ok(prc == 0 && !call_ok, "daemon: rejects sidecar remove for other paths");
    free(reply);
    // A client pointed at a different main journal while a daemon owns
    // another one must not be refused forever: the daemon says not_owner and
    // the client falls back to its own local journal (daemon path untouched).
    setenv("KLLM_CHAT_MAIN_JOURNAL", other, 1);
    SessionLog *o = slog_open_path_create(other);
    int ook = o && slog_append(o, "user", "other journal") == 0;
    if (o) slog_close(o);
    setenv("KLLM_CHAT_MAIN_JOURNAL", mainp, 1);
    ok(ook && file_contains(other, "other journal") &&
       !file_contains(mainp, "other journal"),
       "proxy: foreign daemon socket falls back to the client's local journal");
    char oq[PATH_MAX];
    snprintf(oq, sizeof oq, "%s.queue", other);
    ok(slog_sidecar_write(oq, "local side\n", 11) == 0 &&
       file_contains(oq, "local side"),
       "proxy: foreign daemon socket falls back for sidecars too");
    ok(slog_sidecar_read(oq, 64, &sb, &sbn) == 0 && sb && sbn == 11 &&
       !memcmp(sb, "local side\n", 11),
       "proxy: foreign daemon socket reads the local sidecar");
    free(sb); sb = NULL;
    // Large payload through the JSON line protocol.
    size_t big_n = 200000;
    char *big = malloc(big_n + 1);
    if (big) {
        memset(big, 'q', big_n);
        big[big_n] = 0;
        ok(slog_append(a, "tool", big) == 0,
           "proxy: large tool record round-trips through the socket");
        free(big);
    }

    // Walk through the proxy (each record is fetched from the daemon).
    int visited = 0;
    ok(slog_each(a, 0, -1, count_visit, &visited) == 0 &&
       visited == slog_count(a),
       "proxy: slog_each visits every record through the daemon");

    ScanRec sr;
    memset(&sr, 0, sizeof sr);
    ok(slog_scan_file_ex(mainp, scan_rec_cb, &sr) == 0 &&
       sr.n == slog_count(a) && sr.last_idx == slog_count(a) - 1 &&
       sr.last_off > 0 && !strcmp(sr.last_role, "tool") &&
       sr.last_ts > 0,
       "proxy: scan streams every record through the daemon");
    role = text = NULL;
    long long rts = 0;
    char *rperson = NULL, *rtool = NULL;
    ok(slog_read_offset_ex(mainp, sr.last_off, &role, &text, &rts,
                           &rperson, &rtool) == 0 &&
       role && !strcmp(role, "tool") && text && strlen(text) == 200000 &&
       rts == sr.last_ts && rperson && rtool && !rperson[0] && !rtool[0],
       "proxy: read_offset reads the scanned byte offset via daemon");
    free(role); free(text); free(rperson); free(rtool);
    int stopped = 0;
    ok(slog_scan_file(mainp, stop_visit, &stopped) == 0 && stopped == 1,
       "proxy: scan stops early when the callback returns non-zero");

    slog_close(a);
    slog_close(b);
    stop_child(child);
    ok(!kl_file_exists(sock), "daemon: socket path is removed on exit");

    // ---- fallback when the daemon is not running -------------------------
    SessionLog *f = slog_open_path(mainp);
    ok(f != NULL && slog_count(f) >= 4,
       "fallback: direct open works when no daemon is reachable");
    ok(slog_append(f, "user", "fallback append") == 0 &&
       file_contains(mainp, "fallback append"),
       "fallback: append goes directly to the local journal");
    slog_close(f);
    char fq[PATH_MAX];
    snprintf(fq, sizeof fq, "%s.queue", mainp);
    ok(slog_sidecar_write(fq, "local queue\n", 12) == 0 &&
       file_contains(fq, "local queue"),
       "fallback: sidecar write uses the local file when no daemon runs");
    char *fqbuf = NULL;
    size_t fqn = 0;
    ok(slog_sidecar_read(fq, 1024, &fqbuf, &fqn) == 0 && fqbuf &&
       fqn == 12 && !memcmp(fqbuf, "local queue\n", 12),
       "fallback: sidecar read uses the local file when no daemon runs");
    free(fqbuf);
    ok(slog_sidecar_remove(fq) == 0 && !kl_file_exists(fq),
       "fallback: sidecar remove uses the local file");
    ScanRec fsr;
    memset(&fsr, 0, sizeof fsr);
    ok(slog_scan_file_ex(mainp, scan_rec_cb, &fsr) == 0 && fsr.n > 0 &&
       !strcmp(fsr.last_text, "fallback append"),
       "fallback: scan reads the local journal when no daemon runs");
    role = text = NULL;
    ok(slog_read_offset_ex(mainp, fsr.last_off, &role, &text, &rts,
                           NULL, NULL) == 0 &&
       role && !strcmp(role, "user") && text &&
       !strcmp(text, "fallback append"),
       "fallback: read_offset reads the local journal when no daemon runs");
    free(role); free(text);
    // ---- encrypted: passphrase stays inside the daemon -------------------
    char enc_main[PATH_MAX], enc_sock[PATH_MAX];
    snprintf(enc_main, sizeof enc_main, "%s/enc/chat-main.jsonl", root);
    snprintf(enc_sock, sizeof enc_sock, "%s/enc/daemon.sock", root);
    setenv("KLLM_CHAT_MAIN_JOURNAL", enc_main, 1);
    setenv("KEPLER_DAEMON_SOCKET", enc_sock, 1);
    setenv("KEPLER_ATREST_PASSPHRASE", "correct horse battery", 1);
    unsetenv("KEPLER_ATREST_PASSPHRASE_FILE");
    slog_set_local_mode(1);
    SessionLog *enc = slog_open_path_create(enc_main);
    int enc_ready = enc && slog_append(enc, "user", "secret opening") == 0 &&
                    slog_meta_write(enc_main, "enc-model", 8192, "1") == 0;
    if (enc) slog_close(enc);
    slog_set_local_mode(0);
    ok(enc_ready && kl_atrest_file_is_encrypted(enc_main) == 1 &&
       !file_contains(enc_main, "secret opening"),
       "encrypted: setup journal and meta are encrypted at rest");

    pid_t echild = start_server_child(enc_sock, 1);
    unset_all_atrest();
    ok(!kl_atrest_explicit_configured() &&
       !getenv("KEPLER_ATREST_PASSPHRASE"),
       "encrypted: client environment has no passphrase configured");
    ok(wait_socket(enc_sock, 3000),
       "encrypted: daemon-side chat-state socket is up");

    reply = NULL; call_ok = 0;
    ping = cs_req_simple("ping");
    prc = chat_state_call(ping, &reply, &call_ok, err, sizeof err);
    free(ping);
    ok(prc == 0 && call_ok && cs_reply_bool(reply, "encrypted", 0),
       "encrypted: ping reports an encrypted main journal");
    free(reply);

    SessionLog *p = slog_open_path(enc_main);
    ok(p != NULL && slog_count(p) == 1,
       "encrypted: client without passphrase opens encrypted journal");
    role = text = NULL;
    ok(slog_read_ts(p, 0, &role, &text, &ts) == 0 &&
       !strcmp(text, "secret opening"),
       "encrypted: client reads decrypted text through the daemon");
    free(role); free(text);
    ok(slog_append_meta(p, "assistant", "client secret reply", NULL, NULL) == 0 &&
       slog_count(p) == 2,
       "encrypted: client appends without knowing the passphrase");
    ok(kl_atrest_file_is_encrypted(enc_main) == 1 &&
       !file_contains(enc_main, "client secret reply"),
       "encrypted: daemon re-encrypts the appended record");
    ScanRec esr;
    memset(&esr, 0, sizeof esr);
    ok(slog_scan_file_ex(enc_main, scan_rec_cb, &esr) == 0 && esr.n == 2 &&
       esr.last_idx == 1 && esr.last_off > 0 &&
       !strcmp(esr.last_role, "assistant") &&
       !strcmp(esr.last_text, "client secret reply"),
       "encrypted: scan decrypts through daemon without passphrase");
    role = text = NULL; rperson = NULL; rtool = NULL;
    rts = 0;
    ok(slog_read_offset_ex(enc_main, esr.last_off, &role, &text, &rts,
                           &rperson, &rtool) == 0 &&
       role && !strcmp(role, "assistant") && text &&
       !strcmp(text, "client secret reply") && rperson && rtool,
       "encrypted: read_offset decrypts through daemon without passphrase");
    free(role); free(text); free(rperson); free(rtool);
    SlogMeta em;
    ok(slog_meta_read(enc_main, &em) == 0 && !strcmp(em.model, "enc-model") &&
       em.ctx == 8192,
       "encrypted: encrypted meta sidecar is read via daemon");
    ok(slog_append(p, SLOG_ROLE_COMPACT, "") == 0 &&
       slog_append(p, "user", "kept") == 0 &&
       slog_compact_append(enc_main, 2, 3, 1, "private digest") == 0,
       "encrypted: compaction sidecar written via daemon");
    SlogCompact ec;
    ok(slog_compact_load(enc_main, &ec) == 1 &&
       !strcmp(ec.summary, "private digest"),
       "encrypted: compaction digest is loaded via daemon");
    slog_compact_free(&ec);
    char sump[PATH_MAX];
    snprintf(sump, sizeof sump, "%s.summary", enc_main);
    ok(kl_atrest_file_is_encrypted(sump) == 1 &&
       !file_contains(sump, "private digest"),
       "encrypted: compaction sidecar stays encrypted on disk");

    // Sidecars of the encrypted journal: the client has no passphrase, the
    // daemon decrypts/encrypts queue, approval and KV state on its behalf.
    ok(session_queue_push_back(enc_main, "encrypted queue item") == 0 &&
       session_queue_count(enc_main) == 1,
       "encrypted: queue sidecar works through daemon without passphrase");
    char eq[PATH_MAX];
    snprintf(eq, sizeof eq, "%s.queue", enc_main);
    ok(kl_atrest_file_is_encrypted(eq) == 1 &&
       !file_contains(eq, "encrypted queue item"),
       "encrypted: queue sidecar stays encrypted at rest");
    qmsg = NULL;
    ok(session_queue_pop(enc_main, &qmsg) == 1 && qmsg &&
       !strcmp(qmsg, "encrypted queue item"),
       "encrypted: queue pop returns plaintext through daemon");
    free(qmsg);
    memset(&pk, 0, sizeof pk);
    snprintf(pk.tool, sizeof pk.tool, "edit");
    snprintf(pk.args, sizeof pk.args, "{}");
    snprintf(pk.message, sizeof pk.message, "approve encrypted edit");
    snprintf(pk.hash, sizeof pk.hash, "1234abcd");
    ok(session_park_save(enc_main, &pk) == 0 &&
       session_park_approve(enc_main) == 1 &&
       session_allow_pending(enc_main),
       "encrypted: park/approve sidecars work through daemon");
    char ep[PATH_MAX];
    snprintf(ep, sizeof ep, "%s.allow", enc_main);
    ok(kl_atrest_file_is_encrypted(ep) == 1 &&
       !file_contains(ep, "approve encrypted edit"),
       "encrypted: allow sidecar stays encrypted at rest");
    ok(session_allow_check_call(enc_main, "edit", "1234abcd") == 1 &&
       !session_allow_pending(enc_main),
       "encrypted: one-shot allow consumes via daemon");
    ok(session_deny_add(enc_main, "feedcafe") == 0 &&
       session_deny_check(enc_main, "feedcafe") == 1,
       "encrypted: deny list survives at rest through daemon");
    char ekv[PATH_MAX];
    snprintf(ekv, sizeof ekv, "%s.kv", enc_main);
    unsigned char kbin[8192];
    for (size_t i = 0; i < sizeof kbin; i++) kbin[i] = (unsigned char)(i * 53u + 7u);
    ok(slog_sidecar_write(ekv, (const char *)kbin, sizeof kbin) == 0 &&
       kl_atrest_file_is_encrypted(ekv) == 1,
       "encrypted: kv snapshot is written and encrypted by daemon");
    sb = NULL;
    sbn = 0;
    ok(slog_sidecar_read(ekv, 8192, &sb, &sbn) == 0 && sb &&
       sbn == sizeof kbin && !memcmp(sb, kbin, sizeof kbin),
       "encrypted: kv snapshot round-trips through daemon without passphrase");
    free(sb);
    ok(slog_sidecar_remove(ekv) == 0 && !kl_file_exists(ekv),
       "encrypted: kv snapshot removal works through daemon");
    void *elk = session_lock_try(enc_main);
    ok(elk != NULL,
       "encrypted: main journal lock is leased by daemon without passphrase");
    session_lock_release(elk);
    SessionTabSet etabs;
    memset(&etabs, 0, sizeof etabs);
    etabs.active = -1;
    ok(session_tabs_open(&etabs, enc_main) == 0 &&
       session_tabs_save(&etabs) == 0,
       "encrypted: tabs.state saves through daemon without passphrase");
    char etabsp[PATH_MAX];
    ok(session_tabs_file(etabsp, sizeof etabsp) == 0 &&
       kl_atrest_file_is_encrypted(etabsp) == 1 &&
       !file_contains(etabsp, enc_main),
       "encrypted: tabs.state stays encrypted at rest");
    SessionTabSet etload;
    ok(session_tabs_load(&etload) == 0 && etload.n == 1 &&
       !strcmp(etload.tab[0].path, enc_main),
       "encrypted: tabs.state restores through daemon without passphrase");
    session_tabs_refresh_labels(&etload);
    ok(!strcmp(etload.tab[0].label, "secret opening"),
       "encrypted: tab label is read through daemon scan");
    slog_close(p);
    stop_child(echild);

    // Without the daemon the same client has no passphrase and cannot open
    // the encrypted journal directly.
    ok(slog_open_path(enc_main) == NULL,
       "encrypted: direct fallback fails cleanly without passphrase");

    // ---- real daemon CLI: socket + encrypted unlock at startup -----------
    char data[PATH_MAX], rt[PATH_MAX], sched[PATH_MAX], csock[PATH_MAX];
    char cli_main[PATH_MAX], outlog[PATH_MAX];
    snprintf(data, sizeof data, "%s/cli/data", root);
    snprintf(rt, sizeof rt, "%s/cli/rt", root);
    snprintf(sched, sizeof sched, "%s/cli/sched", root);
    snprintf(csock, sizeof csock, "%s/cli/daemon.sock", root);
    snprintf(cli_main, sizeof cli_main, "%s/cli/chat-main.jsonl", root);
    snprintf(outlog, sizeof outlog, "%s/cli/daemon.log", root);
    kl_dir_create_p(data, 0700, NULL, 0);
    kl_dir_create_p(rt, 0700, NULL, 0);
    kl_dir_create_p(sched, 0700, NULL, 0);
    setenv("XDG_DATA_HOME", data, 1);
    setenv("XDG_RUNTIME_DIR", rt, 1);
    setenv("KEPLER_SCHEDULE_DIR", sched, 1);
    setenv("KEPLER_DAEMON_SOCKET", csock, 1);
    setenv("KLLM_CHAT_MAIN_JOURNAL", cli_main, 1);
    char clitabs[PATH_MAX];
    snprintf(clitabs, sizeof clitabs, "%s/cli", root);
    setenv("KEPLER_TABS_DIR", clitabs, 1);
    unset_all_atrest();

    const char *kepler = getenv("KLLM_KEPLER_BIN");
    if (!kepler) kepler = "./tools/kepler";
    pid_t dpid = fork();
    if (dpid == 0) {
        int fd = open(outlog, O_CREAT | O_WRONLY | O_TRUNC, 0600);
        if (fd >= 0) {
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            close(fd);
        }
        execl(kepler, "kepler", "daemon", "--interval", "1", "--json", NULL);
        _exit(127);
    }
    ok(dpid > 0 && wait_socket(csock, 5000),
       "cli: kepler daemon starts the chat-state socket");
    reply = NULL; call_ok = 0;
    ping = cs_req_simple("ping");
    prc = chat_state_call(ping, &reply, &call_ok, err, sizeof err);
    free(ping);
    ok(prc == 0 && call_ok && !cs_reply_bool(reply, "encrypted", 1),
       "cli: socket answers ping from the real daemon");
    free(reply);
    SessionLog *cl = slog_open_path_create(cli_main);
    ok(cl && slog_append(cl, "user", "daemon client") == 0 &&
       file_contains(cli_main, "daemon client"),
       "cli: main journal append goes through the real daemon");
    if (cl) slog_close(cl);
    kill(dpid, SIGTERM);
    int dst = 0;
    int reaped = 0;
    for (int i = 0; i < 150; i++) {
        if (waitpid(dpid, &dst, WNOHANG) == dpid) { reaped = 1; break; }
        sleep_ms(20);
    }
    if (!reaped) { kill(dpid, SIGKILL); waitpid(dpid, &dst, 0); }
    ok(reaped && !kl_file_exists(csock),
       "cli: daemon exits cleanly and removes the socket");

    // Encrypted main journal without a passphrase must stop daemon startup
    // with a clear unlock error before serving anything.
    setenv("KLLM_CHAT_MAIN_JOURNAL", enc_main, 1);
    setenv("KEPLER_DAEMON_SOCKET", csock, 1);
    unsetenv("KEPLER_ATREST_PASSPHRASE");
    unsetenv("KEPLER_ATREST_PASSPHRASE_FILE");
    kl_atrest_clear_session();
    pid_t failpid = fork();
    if (failpid == 0) {
        int fd = open(outlog, O_CREAT | O_WRONLY | O_TRUNC, 0600);
        if (fd >= 0) {
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            close(fd);
        }
        execl(kepler, "kepler", "daemon", "--interval", "1", "--json", NULL);
        _exit(127);
    }
    int fst = 0;
    waitpid(failpid, &fst, 0);
    ok((WIFEXITED(fst) && WEXITSTATUS(fst) != 0) &&
       !kl_file_exists(csock) && file_contains(outlog, "passphrase"),
       "cli: daemon refuses an encrypted main journal without passphrase");

    char rmcmd[PATH_MAX + 16];
    snprintf(rmcmd, sizeof rmcmd, "rm -rf '%s'", root);
    if (system(rmcmd) != 0) { /* best effort */ }

    printf("\n%s (%d failure%s)\n", fails ? "FAILED" : "PASSED", fails,
           fails == 1 ? "" : "s");
    return fails ? 1 : 0;
}
#endif
