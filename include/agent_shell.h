// agent_shell.h — persistent shell session for run_command (POSIX).
//
// One non-interactive shell process is kept between tool calls so `cd` and
// exported environment changes survive. Every command is wrapped in a
// heredoc fed to eval and followed by a unique control-character marker that
// carries the exit status and PWD, plus an env snapshot used for auditing.
// The protocol is a pipe protocol, not a terminal: interactive/full-screen
// programs that require a TTY are not supported. A timeout or interrupt
// kills the whole process group and discards the shell; the next command
// starts a fresh one in the original working directory/environment.
#ifndef KLLM_AGENT_SHELL_H
#define KLLM_AGENT_SHELL_H

#include <signal.h>
#include <stddef.h>

#define AGENT_SHELL_HASH 33

typedef struct {
    int exit_code;          // shell $? (124 timeout, 130 interrupt)
    int timed_out;
    int cancelled;
    int shell_exited;       // command ended the shell (e.g. `exit 3`)
    int restarted;          // a fresh shell was spawned for this call
    int truncated;          // output exceeded max_output
    int shell_pid;
    long long duration_ms;
    size_t output_bytes;    // bytes produced before truncation
    char cwd[1024];         // tracked working directory after the command
    char env_hash[AGENT_SHELL_HASH];    // fingerprint of `env` output
    char output_hash[AGENT_SHELL_HASH]; // fingerprint of full output
} AgentShellInfo;

// 1 when the persistent shell backend is available in this build/OS.
int agent_shell_available(void);

// Run one command. Returns 0 when the command reached its marker or the
// shell ended/timed out/was interrupted (inspect *info and *out), or -1 when
// the shell could not be started at all (err has a concrete reason).
// `out` is always heap-allocated on return 0 or -1 (may be empty). On timeout
// or cancel the shell is discarded; the next call spawns a fresh one.
int agent_shell_run(const char *command, int timeout_ms, size_t max_output,
                    const volatile sig_atomic_t *cancel,
                    char **out, AgentShellInfo *info,
                    char *err, size_t errcap);

// Metadata of the most recent agent_shell_run call (0 or -1 if none).
int agent_shell_last_info(AgentShellInfo *out);

// Kill/discard the current session (next call starts fresh) and clear the
// remembered last info. Safe to call at exit or between tests.
void agent_shell_reset(void);

#endif
