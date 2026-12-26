// test_agent_shell — persistent shell protocol: cwd/env continuity, marker
// exit status, timeout/interrupt restart, truncation, hashes and audit info.
#include "agent_shell.h"
#include "kl_platform.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;
static void check(int cond, const char *what) {
    printf("%-62s %s\n", what, cond ? "OK" : "FAIL");
    if (!cond) failures++;
}
static int has(const char *s, const char *sub) {
    return s && strstr(s, sub) != NULL;
}
static char *trim_dup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r')) n--;
    char *r = malloc(n + 1);
    if (r) { memcpy(r, s, n); r[n] = 0; }
    return r;
}

int main(void) {
    if (!agent_shell_available()) {
        printf("agent_shell: skipped on this platform\n");
        return 0;
    }
    agent_shell_reset();
    AgentShellInfo info, prev;
    char err[200] = "";
    char *out = NULL;
    int rc;

    rc = agent_shell_run("pwd", 5000, 65536, NULL, &out, &info, err, sizeof err);
    char *initial = trim_dup(out);
    check(rc == 0 && initial && initial[0] == '/' && info.exit_code == 0 &&
          !info.timed_out && !info.cancelled && !info.shell_exited &&
          info.shell_pid > 0,
          "shell: first command reports cwd and runs to marker");
    check(out && !strchr(out, '\036') && !strstr(out, ":OUT:"),
          "shell: marker is stripped from the output");
    check(strlen(info.env_hash) == 32 && strlen(info.output_hash) == 32 &&
          strspn(info.env_hash, "0123456789abcdef") == 32,
          "shell: env and output fingerprints are 32 hex digits");
    check(!strcmp(info.cwd, initial ? initial : ""),
          "shell: tracked cwd matches pwd output");
    prev = info;
    free(out); out = NULL;

    rc = agent_shell_run("cd /tmp", 5000, 65536, NULL, &out, &info, err, sizeof err);
    check(rc == 0 && !strcmp(info.cwd, "/tmp") && !info.restarted &&
          info.shell_pid == prev.shell_pid, "shell: cd updates tracked cwd in place");
    free(out); out = NULL;
    rc = agent_shell_run("pwd", 5000, 65536, NULL, &out, &info, err, sizeof err);
    check(rc == 0 && has(out, "/tmp") && info.shell_pid == prev.shell_pid,
          "shell: cwd persists to the next command");
    free(out); out = NULL;

    char env_before[AGENT_SHELL_HASH];
    snprintf(env_before, sizeof env_before, "%s", info.env_hash);
    rc = agent_shell_run("export KEPLER_SHELL_TEST=kepler-value",
                         5000, 65536, NULL, &out, &info, err, sizeof err);
    check(rc == 0 && strcmp(env_before, info.env_hash) != 0,
          "shell: exporting a variable changes the env fingerprint");
    free(out); out = NULL;
    rc = agent_shell_run("printf '%s' \"$KEPLER_SHELL_TEST\"", 5000, 65536,
                         NULL, &out, &info, err, sizeof err);
    check(rc == 0 && has(out, "kepler-value"), "shell: env persists to the next command");
    free(out); out = NULL;

    rc = agent_shell_run("x=1\nif [ \"$x\" = 1 ]; then echo multiline-ok; fi",
                         5000, 65536, NULL, &out, &info, err, sizeof err);
    check(rc == 0 && has(out, "multiline-ok") && info.exit_code == 0,
          "shell: multi-line shell code runs via eval");
    free(out); out = NULL;

    rc = agent_shell_run("printf out; printf err >&2", 5000, 65536, NULL,
                         &out, &info, err, sizeof err);
    check(rc == 0 && has(out, "out") && has(out, "err") && info.exit_code == 0,
          "shell: stdout and stderr are captured together");
    free(out); out = NULL;

    rc = agent_shell_run("cat", 5000, 65536, NULL, &out, &info, err, sizeof err);
    check(rc == 0 && !info.timed_out && info.exit_code == 0,
          "shell: command stdin is /dev/null, not the protocol pipe");
    free(out); out = NULL;

    rc = agent_shell_run("(exit 9)", 5000, 65536, NULL, &out, &info, err, sizeof err);
    check(rc == 0 && info.exit_code == 9 && !info.shell_exited &&
          info.shell_pid == prev.shell_pid,
          "shell: non-zero exit keeps the shell and reports the status");
    free(out); out = NULL;

    // `exit` ends the shell; the next call spawns a fresh one in the initial
    // cwd with a new pid.
    rc = agent_shell_run("printf hi; exit 7", 5000, 65536, NULL, &out, &info,
                         err, sizeof err);
    check(rc == 0 && has(out, "hi") && info.shell_exited && info.exit_code == 7,
          "shell: exit ends the shell and reports its status");
    free(out); out = NULL;
    rc = agent_shell_run("pwd", 5000, 65536, NULL, &out, &info, err, sizeof err);
    check(rc == 0 && info.restarted && info.shell_pid != prev.shell_pid &&
          has(out, initial ? initial : "/") && strcmp(info.cwd, "/tmp") != 0,
          "shell: next call after exit restarts in the initial cwd");
    prev = info;
    free(out); out = NULL;

    // Timeout kills the shell/group and the next call restarts it.
    rc = agent_shell_run("printf before; sleep 5", 150, 65536, NULL, &out,
                         &info, err, sizeof err);
    check(rc == 0 && info.timed_out && info.exit_code == 124 &&
          has(out, "before"),
          "shell: timeout reports partial output and kills the command");
    free(out); out = NULL;
    rc = agent_shell_run("pwd", 5000, 65536, NULL, &out, &info, err, sizeof err);
    check(rc == 0 && info.restarted && info.shell_pid != prev.shell_pid &&
          !info.timed_out, "shell: next call after timeout is a fresh shell");
    prev = info;
    free(out); out = NULL;

    volatile sig_atomic_t cancel = 1;
    rc = agent_shell_run("sleep 5", 5000, 65536, &cancel, &out, &info, err,
                         sizeof err);
    check(rc == 0 && info.cancelled && info.exit_code == 130,
          "shell: interrupt cancels the command");
    free(out); out = NULL;
    cancel = 0;
    rc = agent_shell_run("printf after-cancel", 5000, 65536, &cancel, &out,
                         &info, err, sizeof err);
    check(rc == 0 && has(out, "after-cancel") && info.restarted,
          "shell: next call after interrupt is a fresh shell");
    free(out); out = NULL;

    char full_hash[AGENT_SHELL_HASH] = "";
    rc = agent_shell_run("printf abcdefghij; printf klmnopqrst", 5000, 65536,
                         NULL, &out, &info, err, sizeof err);
    check(rc == 0 && !info.truncated && info.output_bytes == 20,
          "shell: output_bytes counts the full stream");
    snprintf(full_hash, sizeof full_hash, "%s", info.output_hash);
    free(out); out = NULL;
    rc = agent_shell_run("printf abcdefghij; printf klmnopqrst", 5000, 10,
                         NULL, &out, &info, err, sizeof err);
    check(rc == 0 && info.truncated && info.output_bytes == 20 &&
          has(out, "abcdefghij") && has(out, "[truncated at 10 bytes") &&
          !strcmp(info.output_hash, full_hash),
          "shell: truncation caps stored output but hashes the whole stream");
    free(out); out = NULL;

    AgentShellInfo li;
    rc = agent_shell_last_info(&li);
    check(rc == 0 && li.output_bytes == 20 && li.truncated,
          "shell: last info exposes the most recent run");
    agent_shell_reset();
    check(agent_shell_last_info(&li) == -1,
          "shell: reset clears the session and last info");

    free(initial);
    printf("agent shell: %s (%d failures)\n", failures ? "FAILED" : "all checks passed",
           failures);
    return failures ? 1 : 0;
}
