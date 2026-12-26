// agent_shell.c — persistent pipe-protocol shell session for run_command.
// See include/agent_shell.h for the contract. POSIX only; Windows keeps the
// existing one-shot cmd.exe /c path in agent_tools.c.
#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   // memmem()
#endif
#include "agent_shell.h"
#include "kl_platform.h"
#include "kl_util.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#if defined(_WIN32)

int agent_shell_available(void) { return 0; }

int agent_shell_run(const char *command, int timeout_ms, size_t max_output,
                    const volatile sig_atomic_t *cancel,
                    char **out, AgentShellInfo *info,
                    char *err, size_t errcap) {
    (void)command; (void)timeout_ms; (void)max_output; (void)cancel;
    (void)info;
    if (out) *out = strdup("ERROR: persistent shell is unavailable on "
                           "Windows; run_command uses cmd.exe /c.");
    if (err && errcap)
        snprintf(err, errcap, "persistent shell unavailable on Windows");
    return -1;
}

int agent_shell_last_info(AgentShellInfo *out) { (void)out; return -1; }
void agent_shell_reset(void) {}

#else

#include <fcntl.h>
#include <poll.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct {
    int pid_fd;
    int out_fd;
    pid_t pid;
    int spawned_once;
    char nonce[32];
    char initial_cwd[PATH_MAX];
    char cwd[PATH_MAX];
    char env_hash[AGENT_SHELL_HASH];
    long long seq;
} AgentShell;

typedef struct {
    uint64_t a, b;
} Fnv;

static AgentShell g_sh = { .pid = -1, .pid_fd = -1, .out_fd = -1 };
static AgentShellInfo g_last;
static int g_last_valid;

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void fnv_init(Fnv *h) {
    h->a = 1469598103934665603ULL;
    h->b = 1469598103934665603ULL ^ 0x9e3779b97f4a7c15ULL;
}

static void fnv_update(Fnv *h, const void *data, size_t n) {
    const unsigned char *p = data;
    for (size_t i = 0; i < n; i++) {
        h->a = (h->a ^ p[i]) * 1099511628211ULL;
        h->b = (h->b ^ (unsigned char)(p[i] + 0x5a)) * 1099511628211ULL;
    }
}

static void fnv_hex(const Fnv *h, char out[AGENT_SHELL_HASH]) {
    snprintf(out, AGENT_SHELL_HASH, "%016llx%016llx",
             (unsigned long long)h->a, (unsigned long long)h->b);
}

static int set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) return -1;
    return fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static void make_nonce(char out[32]) {
    unsigned char raw[8];
    int got = 0;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        ssize_t n = read(fd, raw, sizeof raw);
        close(fd);
        got = n == (ssize_t)sizeof raw;
    }
    if (!got) {
        uint64_t v = (uint64_t)time(NULL) ^ ((uint64_t)getpid() << 32) ^
                     (uint64_t)++g_sh.seq * 0x9e3779b97f4a7c15ULL;
        for (size_t i = 0; i < sizeof raw; i++) {
            raw[i] = (unsigned char)(v >> (8 * (i % 8)));
            v = v * 6364136223846793005ULL + 1442695040888963407ULL;
        }
    }
    uint64_t v = 0;
    for (size_t i = 0; i < sizeof raw; i++) v = (v << 8) | raw[i];
    snprintf(out, 32, "%016llx%016llx",
             (unsigned long long)v,
             (unsigned long long)(0xa5a5a5a500000000ULL ^
                                  ((uint64_t)getpid() << 16) ^
                                  (uint64_t)++g_sh.seq));
}

static void close_fds(AgentShell *s) {
    if (s->pid_fd >= 0) close(s->pid_fd);
    if (s->out_fd >= 0) close(s->out_fd);
    s->pid_fd = -1;
    s->out_fd = -1;
}

// Terminate the shell and its process group. Returns the wait status (or -1).
static int kill_shell(AgentShell *s, int hard) {
    int status = -1;
    if (s->pid > 0) {
        pid_t p = s->pid;
        kill(-p, hard ? SIGKILL : SIGTERM);
        kill(p, hard ? SIGKILL : SIGTERM);
        if (!hard) {
            for (int i = 0; i < 20; i++) {
                pid_t r = waitpid(p, &status, WNOHANG);
                if (r == p) { s->pid = -1; break; }
                if (r < 0 && errno == ECHILD) { s->pid = -1; break; }
                struct timespec ts = { 0, 10 * 1000000L };
                nanosleep(&ts, NULL);
            }
        }
        if (s->pid > 0) {
            kill(-p, SIGKILL);
            kill(p, SIGKILL);
            while (waitpid(p, &status, 0) < 0 && errno == EINTR) {}
            s->pid = -1;
        }
    }
    close_fds(s);
    s->nonce[0] = 0;
    s->env_hash[0] = 0;
    return status;
}

static int spawn_shell(AgentShell *s, char *err, size_t errcap) {
    const char *shell = NULL;
    int bash = 0;
    if (access("/bin/bash", X_OK) == 0) { shell = "/bin/bash"; bash = 1; }
    else if (access("/bin/sh", X_OK) == 0) shell = "/bin/sh";
    else {
        if (err && errcap)
            snprintf(err, errcap, "no shell found at /bin/bash or /bin/sh");
        return -1;
    }
    char cwd[PATH_MAX];
    if (s->initial_cwd[0] == 0) {
        if (kl_platform_cwd(cwd, sizeof cwd) != 0) {
            if (err && errcap) snprintf(err, errcap, "cannot determine cwd");
            return -1;
        }
        snprintf(s->initial_cwd, sizeof s->initial_cwd, "%s", cwd);
    }
    int pin[2], pout[2];
    if (pipe(pin) != 0) {
        if (err && errcap)
            snprintf(err, errcap, "cannot create shell pipe: %s", strerror(errno));
        return -1;
    }
    if (pipe(pout) != 0) {
        int e = errno;
        close(pin[0]); close(pin[1]);
        if (err && errcap)
            snprintf(err, errcap, "cannot create shell pipe: %s", strerror(e));
        return -1;
    }
    make_nonce(s->nonce);
    pid_t pid = fork();
    if (pid < 0) {
        int e = errno;
        close(pin[0]); close(pin[1]); close(pout[0]); close(pout[1]);
        if (err && errcap)
            snprintf(err, errcap, "cannot fork shell: %s", strerror(e));
        return -1;
    }
    if (pid == 0) {
        setsid();
        dup2(pin[0], STDIN_FILENO);
        dup2(pout[1], STDOUT_FILENO);
        dup2(pout[1], STDERR_FILENO);
        close(pin[0]); close(pin[1]); close(pout[0]); close(pout[1]);
        // Hermetic startup: no profile/rc, no startup hooks from the parent.
        unsetenv("BASH_ENV");
        unsetenv("ENV");
        unsetenv("CDPATH");
        unsetenv("PROMPT_COMMAND");
        unsetenv("SHELLOPTS");
        unsetenv("BASHOPTS");
        unsetenv("PS4");
        if (bash) {
            char *const argv[] = { (char *)shell, (char *)"--noprofile",
                                   (char *)"--norc", (char *)"-s", NULL };
            execv(shell, argv);
        } else {
            char *const argv[] = { (char *)shell, (char *)"-s", NULL };
            execv(shell, argv);
        }
        _exit(127);
    }
    close(pin[0]);
    close(pout[1]);
    s->pid = pid;
    s->pid_fd = pin[1];
    s->out_fd = pout[0];
    set_nonblock(s->out_fd);
    set_nonblock(s->pid_fd);
    snprintf(s->cwd, sizeof s->cwd, "%s", s->initial_cwd);
    s->env_hash[0] = 0;
    return 0;
}

static int poll_write(AgentShell *s, const char *data, size_t n,
                      long long deadline, const volatile sig_atomic_t *cancel,
                      int *cancelled, int *timed_out) {
    size_t off = 0;
    while (off < n) {
        if (cancel && *cancel) { *cancelled = 1; return -1; }
        long long left = deadline - now_ms();
        if (left <= 0) { *timed_out = 1; return -1; }
        struct pollfd pfd = { .fd = s->pid_fd, .events = POLLOUT };
        int ms = left > 50 ? 50 : (int)left;
        int pr = poll(&pfd, 1, ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (pr == 0) continue;
        ssize_t w = write(s->pid_fd, data + off, n - off);
        if (w > 0) { off += (size_t)w; continue; }
        if (w < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        return -1;
    }
    return 0;
}

static void info_init(AgentShellInfo *info) {
    memset(info, 0, sizeof *info);
    info->exit_code = 124;
}

int agent_shell_available(void) { return 1; }

int agent_shell_run(const char *command, int timeout_ms, size_t max_output,
                    const volatile sig_atomic_t *cancel,
                    char **out, AgentShellInfo *info,
                    char *err, size_t errcap) {
    if (out) *out = NULL;
    if (err && errcap) err[0] = 0;
    AgentShellInfo local;
    if (!info) info = &local;
    info_init(info);
    if (!out) return -1;
    if (!command) command = "";
    if (timeout_ms <= 0) timeout_ms = 30000;
    if (max_output == 0) max_output = 64 * 1024;

    int restarted = 0;
    if (g_sh.pid <= 0) {
        if (g_sh.spawned_once) restarted = 1;
        if (spawn_shell(&g_sh, err, errcap) != 0) {
            if (err && errcap && err[0]) {
                char msg[256];
                snprintf(msg, sizeof msg, "ERROR: %s", err);
                *out = strdup(msg);
            } else {
                *out = strdup("ERROR: cannot start shell.");
            }
            g_last = *info;
            g_last_valid = 1;
            return -1;
        }
        g_sh.spawned_once = 1;
    }
    info->restarted = restarted;
    info->shell_pid = (int)g_sh.pid;

    KlBuf script = { 0 };
    const char *nonce = g_sh.nonce;
    if (kl_buf_addf(&script,
                    "__kepler_cmd=$(/bin/cat <<'KEPLER_EOF_%s'\n", nonce) ||
        kl_buf_s(&script, command) ||
        (script.n && script.p[script.n - 1] != '\n' && kl_buf_c(&script, '\n')) ||
        kl_buf_addf(&script,
                    "KEPLER_EOF_%s\n)\n"
                    "eval \"$__kepler_cmd\" </dev/null\n"
                    "__kepler_st=$?\n"
                    "command printf '\\036%s:OUT:%%d:%%s\\n' \"$__kepler_st\" \"$PWD\"\n"
                    "command env 2>/dev/null | /bin/cat\n"
                    "command printf '\\036%s:END\\n'\n",
                    nonce, nonce, nonce)) {
        kl_buf_free(&script);
        *out = strdup("ERROR: out of memory");
        return -1;
    }

    long long start = now_ms();
    long long deadline = start + timeout_ms;
    int cancelled = 0, timed_out = 0;
    int write_ok = poll_write(&g_sh, script.p, script.n, deadline, cancel,
                              &cancelled, &timed_out);
    kl_buf_free(&script);

    KlBuf pending = { 0 }, output = { 0 };
    Fnv out_hash, env_hash;
    fnv_init(&out_hash);
    fnv_init(&env_hash);
    size_t total_out = 0;
    int truncated = 0;
    int state = 0; // 0=find OUT, 1=parse OUT line, 2=find END, 3=done
    char tok_out[64], tok_end[64];
    snprintf(tok_out, sizeof tok_out, "\036%s:OUT:", nonce);
    snprintf(tok_end, sizeof tok_end, "\036%s:END", nonce);
    size_t n_out = strlen(tok_out), n_end = strlen(tok_end);
    int shell_exited = 0, wait_status = -1;
    int parse_failed = 0;

    #define APPEND_OUT(ptr, len) do { \
        const char *ap_ = (ptr); size_t al_ = (len); \
        if (al_) { \
            fnv_update(&out_hash, ap_, al_); \
            total_out += al_; \
            if (output.n < max_output) { \
                size_t room = max_output - output.n; \
                size_t take = al_ < room ? al_ : room; \
                if (kl_buf_add(&output, ap_, take)) { parse_failed = 1; break; } \
                if (take < al_) truncated = 1; \
            } else truncated = 1; \
        } \
    } while (0)

    while (write_ok == 0 && state < 3) {
        if (cancel && *cancel) { cancelled = 1; break; }
        long long left = deadline - now_ms();
        if (left <= 0) { timed_out = 1; break; }
        struct pollfd pfd = { .fd = g_sh.out_fd, .events = POLLIN };
        int ms = left > 50 ? 50 : (int)left;
        int pr = poll(&pfd, 1, ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;
        char chunk[8192];
        ssize_t r = read(g_sh.out_fd, chunk, sizeof chunk);
        if (r < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            break;
        }
        if (r == 0) { shell_exited = 1; break; }
        if (kl_buf_add(&pending, chunk, (size_t)r)) { parse_failed = 1; break; }
        for (;;) {
            if (state == 0) {
                char *hit = memmem(pending.p, pending.n, tok_out, n_out);
                if (hit) {
                    size_t k = (size_t)(hit - pending.p);
                    APPEND_OUT(pending.p, k);
                    if (parse_failed) break;
                    size_t used = k + n_out;
                    memmove(pending.p, pending.p + used, pending.n - used);
                    pending.n -= used;
                    if (pending.p) pending.p[pending.n] = 0;
                    state = 1;
                    continue;
                }
                if (pending.n > n_out - 1) {
                    size_t flush = pending.n - (n_out - 1);
                    APPEND_OUT(pending.p, flush);
                    if (parse_failed) break;
                    memmove(pending.p, pending.p + flush, pending.n - flush);
                    pending.n -= flush;
                    pending.p[pending.n] = 0;
                }
                break;
            } else if (state == 1) {
                char *nl = memchr(pending.p, '\n', pending.n);
                if (!nl) break;
                size_t k = (size_t)(nl - pending.p);
                char line[PATH_MAX + 64];
                size_t copy = k < sizeof line - 1 ? k : sizeof line - 1;
                memcpy(line, pending.p, copy);
                line[copy] = 0;
                char *colon = strchr(line, ':');
                int st = 0;
                if (colon) {
                    *colon = 0;
                    char *e = NULL;
                    long v = strtol(line, &e, 10);
                    st = e && e != line ? (int)v : 0;
                    if (colon[1]) {
                        snprintf(g_sh.cwd, sizeof g_sh.cwd, "%s", colon + 1);
                    }
                }
                info->exit_code = st;
                memmove(pending.p, pending.p + k + 1, pending.n - k - 1);
                pending.n -= k + 1;
                pending.p[pending.n] = 0;
                state = 2;
                // If the literal END token was printed with no env output.
                continue;
            } else if (state == 2) {
                char *hit = memmem(pending.p, pending.n, tok_end, n_end);
                if (hit) {
                    size_t k = (size_t)(hit - pending.p);
                    fnv_update(&env_hash, pending.p, k);
                    size_t used = k + n_end;
                    memmove(pending.p, pending.p + used, pending.n - used);
                    pending.n -= used;
                    pending.p[pending.n] = 0;
                    state = 3;
                    break;
                }
                if (pending.n > n_end - 1) {
                    size_t flush = pending.n - (n_end - 1);
                    fnv_update(&env_hash, pending.p, flush);
                    memmove(pending.p, pending.p + flush, pending.n - flush);
                    pending.n -= flush;
                    pending.p[pending.n] = 0;
                }
                break;
            } else break;
        }
    }

    #undef APPEND_OUT

    // Flush pending bytes on abnormal termination so partial output is kept.
    if (state != 3 && pending.n) {
        if (state == 0) {
            fnv_update(&out_hash, pending.p, pending.n);
            total_out += pending.n;
            if (output.n < max_output) {
                size_t room = max_output - output.n;
                size_t take = pending.n < room ? pending.n : room;
                if (kl_buf_add(&output, pending.p, take)) parse_failed = 1;
                if (take < pending.n) truncated = 1;
            } else truncated = 1;
        } else if (state == 2) {
            fnv_update(&env_hash, pending.p, pending.n);
        }
    }

    if (cancelled || timed_out) {
        int ws = kill_shell(&g_sh, cancelled ? 1 : 0);
        if (timed_out && ws < 0) {}
        info->exit_code = cancelled ? 130 : 124;
        info->timed_out = timed_out;
        info->cancelled = cancelled;
        info->shell_exited = 0;
    } else if (state == 3) {
        info->exit_code = info->exit_code;
        info->shell_exited = 0;
    } else if (shell_exited || write_ok != 0) {
        // The shell died (e.g. `exit 3`, syntax error or broken pipe).
        int ws = kill_shell(&g_sh, 0);
        wait_status = ws;
        if (ws > 0) {
            if (WIFEXITED(ws)) info->exit_code = WEXITSTATUS(ws);
            else if (WIFSIGNALED(ws)) info->exit_code = 128 + WTERMSIG(ws);
            else info->exit_code = 127;
        } else {
            info->exit_code = 127;
        }
        info->shell_exited = 1;
        info->timed_out = timed_out;
        info->cancelled = cancelled;
    } else if (parse_failed) {
        kill_shell(&g_sh, 1);
        info->exit_code = 125;
        info->shell_exited = 1;
    } else {
        kill_shell(&g_sh, 1);
        info->shell_exited = 1;
    }
    (void)wait_status;

    fnv_hex(&env_hash, g_sh.env_hash);
    snprintf(info->env_hash, sizeof info->env_hash, "%s", g_sh.env_hash);
    fnv_hex(&out_hash, info->output_hash);
    info->output_bytes = total_out;
    info->truncated = truncated;
    snprintf(info->cwd, sizeof info->cwd, "%s", g_sh.cwd);
    info->duration_ms = now_ms() - start;

    if (parse_failed) {
        if (err && errcap) snprintf(err, errcap, "out of memory");
        kl_buf_free(&pending);
        kl_buf_free(&output);
        *out = strdup("ERROR: out of memory");
        g_last = *info;
        g_last_valid = 1;
        return -1;
    }
    if (truncated && kl_buf_addf(&output,
            "\n[truncated at %zu bytes; total %zu bytes]\n",
            max_output, total_out)) {
        kl_buf_free(&pending);
        kl_buf_free(&output);
        *out = strdup("ERROR: out of memory");
        return -1;
    }
    kl_buf_free(&pending);
    *out = output.p ? output.p : strdup("");
    if (!*out) return -1;
    g_last = *info;
    g_last_valid = 1;
    return 0;
}

int agent_shell_last_info(AgentShellInfo *out) {
    if (!out || !g_last_valid) return -1;
    *out = g_last;
    return 0;
}

void agent_shell_reset(void) {
    if (g_sh.pid > 0 || g_sh.pid_fd >= 0 || g_sh.out_fd >= 0)
        kill_shell(&g_sh, 1);
    memset(&g_sh, 0, sizeof g_sh);
    g_sh.pid = -1;
    g_sh.pid_fd = -1;
    g_sh.out_fd = -1;
    memset(&g_last, 0, sizeof g_last);
    g_last_valid = 0;
}

#endif
