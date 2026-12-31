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

    // A request for anything other than the configured main journal must be
    // rejected and must not create the other file.
    char *req = cs_req_journal_open(other, 1);
    reply = NULL; call_ok = 0;
    prc = chat_state_call(req, &reply, &call_ok, err, sizeof err);
    free(req);
    ok(prc == 0 && !call_ok && !kl_file_exists(other),
       "daemon: rejects requests for non-main paths");
    free(reply);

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
