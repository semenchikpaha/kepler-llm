// kl_platform.h — the cold-path platform seam.
//
// Paths, directory roots and the executable location used to be spelled out
// with POSIX assumptions in several cold callers (debug CLI, tuning cache,
// card-profile search, kernel pack lookup). Windows is a first-class target
// even though Linux is the reference build today, so those rules live here
// with one implementation per platform. Nothing in the hot GPU loop calls
// these helpers.
#ifndef KLLM_KL_PLATFORM_H
#define KLLM_KL_PLATFORM_H

#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#define strcasecmp _stricmp
#define strncasecmp _strnicmp
#else
#include <strings.h>
#endif

// "windows", "linux", "macos" or "unknown".
const char *kl_platform_name(void);

// ';' on Windows, ':' elsewhere: separator in KLLM_PROFILES_DIR.
char kl_path_list_sep(void);

// 1 for an absolute path on this platform ("/" on POSIX; "/x", "\\x" or
// "C:\x"/"C:/x" on Windows).
int kl_path_is_abs(const char *p);
// Canonicalize an existing path (absolute, symlinks resolved where the
// platform supports it) into out. Returns 0 or -1.
int kl_path_real(const char *path, char *out, size_t cap);

typedef enum {
    KLLM_APPDIR_DATA = 0,   // user data: ~/.local/share/kepler, %LOCALAPPDATA%\kepler
    KLLM_APPDIR_CACHE,      // autotune/cache: ~/.cache/kepler, %LOCALAPPDATA%\kepler\cache
    KLLM_APPDIR_CONFIG,     // config/overlays: ~/.config/kepler, %APPDATA%\kepler
    KLLM_APPDIR_STATE       // logs/state: ~/.local/state/kepler, %LOCALAPPDATA%\kepler\state
} KllmAppDir;

// <base>/<app> for a per-user directory. `app` must be non-empty. XDG
// overrides win on POSIX; on Windows the platform env vars win. The cache
// falls back to <tmp>/<app>-<uid> when no home is set; other kinds fall back
// to ".". Returns 0 on success, -1 on bad arguments or truncation.
int kl_platform_app_dir(KllmAppDir which, const char *app, char *out,
                        size_t cap);

// User temporary directory (TMPDIR on POSIX, TEMP/TMP on Windows, "/tmp"
// fallback on POSIX; "." on Windows when neither variable is set).
int kl_platform_tmp_dir(char *out, size_t cap);

// Process id of the current process (for scratch/lock names and diagnostics).
long kl_process_id(void);
// User id of the current process (0 when unavailable, e.g. on Windows).
long kl_process_uid(void);
// Number of logical CPUs available (always >= 1) and memory page size in
// bytes (0 when unknown).
int  kl_platform_cpu_count(void);
long kl_platform_page_size(void);

// Thread-safe civil-time conversion. kl_time_local / kl_time_utc mirror
// localtime_r / gmtime_r and return 0 on success, -1 on failure.
// kl_time_local_to_epoch / kl_time_utc_to_epoch mirror mktime / timegm
// (using _mkgmtime on Windows) and return (time_t)-1 on failure.
int    kl_time_local(time_t t, struct tm *out);
int    kl_time_utc(time_t t, struct tm *out);
time_t kl_time_local_to_epoch(struct tm *tm);
time_t kl_time_utc_to_epoch(struct tm *tm);

// Per-user home directory (HOME on POSIX, USERPROFILE/HOMEDRIVE+HOMEPATH on
// Windows). Returns 0, or -1 when no home is set or it does not fit.
int kl_platform_home_dir(char *out, size_t cap);

// Best-effort native system facts used by diagnostics and agent tools.
// Strings are NUL-terminated and empty when unavailable. kl_platform_system
// fails only when the host identity cannot be read at all.
typedef struct {
    char host[256];
    char os[64];
    char machine[64];
    char kernel[64];
} KlPlatformSystem;
int kl_platform_system(KlPlatformSystem *out, char *err, size_t cap);

typedef struct {
    unsigned long long total_bytes;
    unsigned long long available_bytes;
    unsigned long long swap_total_bytes;
    unsigned long long swap_free_bytes;
} KlPlatformMemory;
int kl_platform_memory(KlPlatformMemory *out);
// Best-effort host activity facts. Uptime returns seconds since boot or -1
// when unavailable; load average fills three 1/5/15-minute values and returns
// 0 (or -1 where the host does not expose it); cpu_model fills a NUL-terminated
// description or returns -1.
long kl_platform_uptime_sec(void);
int  kl_platform_load_average(double out[3]);
int  kl_platform_cpu_model(char *out, size_t cap);

// Total and free bytes on the filesystem containing `path`.
int kl_platform_disk(const char *path, unsigned long long *total_bytes,
                     unsigned long long *free_bytes);

// Battery percentage and status when the host exposes a battery. Returns 0
// and fills percent/status, or -1 when no battery information is available.
int kl_platform_battery(int *percent, char *status, size_t cap);

// Fill `out` with `n` cryptographically strong random bytes (nonces/keys for
// WebSocket handshakes, temporary names). Returns 0 on success or -1 when the
// OS random source is unavailable; `out == NULL` with `n > 0` is rejected.
int kl_random_bytes(void *out, size_t n);
// Allocate `size` bytes aligned to `alignment` (power of two, >= sizeof(void*)).
// Must be released with kl_aligned_free; on Windows this is _aligned_malloc.
void *kl_aligned_alloc(size_t alignment, size_t size);
void  kl_aligned_free(void *p);
// Monotonic time from an arbitrary platform epoch (never decreases during the
// process) and Unix-epoch wall-clock milliseconds.
long long kl_platform_mono_ns(void);
long long kl_platform_mono_ms(void);
long long kl_platform_real_ms(void);
// Set an environment variable, or remove it when `value` is NULL. Returns 0 on
// success and -1 on invalid arguments/failure.
int kl_env_set(const char *name, const char *value);
// Write the whole buffer to an OS file descriptor, retrying interrupted
// writes. Returns 0 on success or -1 on error/short write.
int kl_fd_write_all(int fd, const void *buf, size_t n);
// Sleep the calling thread for at least `ms` milliseconds (negative/zero is a
// no-op). Used by cold process supervision; hot GPU loops never call this.
void kl_sleep_ms(int ms);

// Redirect stderr to the null device, returning a restore token (>= 0) or -1.
// kl_stderr_restore restores and closes it; negative tokens are ignored.
int  kl_stderr_silence(void);
void kl_stderr_restore(int token);
// Non-destructive liveness probe for a process id (1 = alive, 0 = gone).
int  kl_process_exists(long pid);
// Ask a process to stop: `hard` 0 requests a graceful termination (SIGTERM on
// POSIX), `hard` 1 forces it (SIGKILL / TerminateProcess). Returns 0 when the
// request was delivered or the process is already gone, -1 on failure.
int  kl_process_terminate(long pid, int hard);
// Stable identifier for one process instance (start time), used to detect a
// recycled pid. Returns a positive opaque value, or 0 when unavailable.
unsigned long long kl_process_start_id(long pid);
// Resident set size of a process in MiB (rounded to the nearest MiB), or 0
// when the process is gone or not inspectable.
long long kl_process_rss_mb(long pid);
// Snapshot of running processes (best effort). On success returns 0 and
// stores a malloc()ed array in *out (free with free()) and its length in
// *count; entries with unreadable metadata may be skipped on POSIX. Returns
// -1 with a concrete reason in err on failure.
typedef struct {
    long pid;
    unsigned long long rss_kb;
    char comm[64];
} KlProcessInfo;
int kl_process_list(KlProcessInfo **out, int *count, char *err, size_t cap);

// Absolute path of the running executable, or -1 when it cannot be resolved
// (the caller may fall back to argv[0]). No shell, no PATH search.
int kl_platform_self_exe(char *out, size_t cap);

// Directory containing the loaded module (executable or shared library) that
// owns `sym`, into `out`. Returns 0 or -1 when unresolved or too long.
int kl_platform_module_dir(const void *sym, char *out, size_t cap);

// Current working directory as an absolute path. Returns 0 on success or -1
// when the directory cannot be resolved or does not fit in `out`.
int kl_platform_cwd(char *out, size_t cap);

// Locate an executable by name. A name with a path separator is checked
// directly; a bare name is searched in PATH (Windows also tries PATHEXT
// extensions). Returns 0 and copies the resolved path when `out` is non-NULL,
// or -1 when no executable file is found.
int kl_path_find_exe(const char *name, char *out, size_t cap);

// Portable dirname/basename for platform paths ("/" on POSIX; both "/" and
// "\\" on Windows). `kl_path_dirname` returns "." when there is no parent
// and keeps the root separator ("/"). Paths that do not fit are truncated.
int kl_path_dirname(const char *path, char *out, size_t cap);
int kl_path_basename(const char *path, char *out, size_t cap);

// Build the path of a helper executable shipped next to the running binary.
// On Windows a missing extension gets ".exe". Returns 0, or -1 when the
// self executable path cannot be resolved or the result does not fit.
int kl_platform_sibling_path(const char *name, char *out, size_t cap);
int kl_platform_exe_sibling(const char *exe, const char *name,
                            char *out, size_t cap);

// File presence/readability probes and idempotent cleanup for temporary and
// control artifacts. exists/readable return 1 for yes, 0 for no; empty/NULL
// paths are rejected as absent. remove returns 0 when the file/symlink was
// removed or was already missing, -1 with a reason on a real failure.
int  kl_file_exists(const char *path);
int  kl_file_exists_nofollow(const char *path);
int  kl_file_readable(const char *path);
int  kl_file_writable(const char *path);
int  kl_file_directory(const char *path);
int  kl_file_directory_nofollow(const char *path);
int  kl_file_regular(const char *path);
int  kl_file_regular_nofollow(const char *path);
// Best-effort POSIX permission update (mode bits like 0600/0644). It is a
// successful no-op on Windows where POSIX mode bits do not apply.
int  kl_file_chmod(const char *path, int mode);
// Current POSIX permission bits (masked to 07777) of an existing path. On
// Windows *mode is set to 0 and an existing path returns 0. Returns -1 when
// *mode is NULL, the path is empty or metadata cannot be read.
int  kl_file_mode(const char *path, int *mode);
// Size in bytes and modification time (Unix seconds) of an existing file.
int  kl_file_size(const char *path, unsigned long long *out);
int  kl_file_mtime(const char *path, long long *out);
// Set the modification time of an existing file (Unix seconds). Used for
// deterministic ordering in session/artifact tests; returns 0 or -1.
int  kl_file_set_mtime(const char *path, long long mtime_sec);

// File metadata without leaking struct stat/off_t. Following the final symlink
// and no-follow variants are reported separately. Returns 0 if the path exists
// (stat succeeds), -1 otherwise.
typedef struct {
    unsigned long long size;
    long long mtime_sec;
    long long mtime_nsec;
    long long ctime_sec;
    long long ctime_nsec;
    int regular;
    int regular_nofollow;
    int directory;
    int directory_nofollow;
} KlFileInfo;
int  kl_file_info(const char *path, KlFileInfo *out);

// Read a whole regular file into a NUL-terminated heap buffer (rejects files
// larger than max bytes). With nofollow, a final symlink is rejected. Returns
// 0 and sets *out/*len, -2 if the path does not exist, or -1 with a reason in
// err. Free *out with free().
int  kl_file_read_all(const char *path, size_t max, int nofollow,
                      char **out, size_t *len, char *err, size_t cap);
// Read one line from `f` into *line/*cap, growing the buffer as needed and
// including the trailing newline when present. Returns the byte count or -1
// at EOF/error.
long kl_file_getline(char **line, size_t *cap, FILE *f);
// 64-bit stream position and seek without leaking off_t. Return -1 on error.
long long kl_file_tell(FILE *f);
int kl_file_seek(FILE *f, long long offset, int whence);
// Map a regular non-empty file read-only. On success fills `data`/`size`
// and sets `mapped` to 1 for a true mapping or 0 when the seam fell back to
// a heap copy; release with kl_file_unmap. Returns 0 or -1 with a reason.
int  kl_file_map_readonly(const char *path, void **data, size_t *size,
                          int *mapped, char *err, size_t cap);
void kl_file_unmap(void *data, size_t size, int mapped);
// Best-effort request for transparent huge pages on a read-only mapping.
void kl_file_advise_huge(void *data, size_t size);
// Best-effort hint that clean pages in a mapped range can be dropped.
void kl_file_release_pages(const void *data, size_t size);
int  kl_file_remove(const char *path, char *err, size_t cap);
// Rename/replace `from` with `to` on the same filesystem. Returns 0 or -1.
int  kl_file_rename(const char *from, const char *to);
// Create a hard link at `newpath` pointing at the existing file `existing`.
// Returns 0 on success or -1 when the filesystem/API cannot link them.
int  kl_file_hardlink(const char *existing, const char *newpath);
// Create a symbolic link at `linkpath` pointing at `target` (stored verbatim,
// as POSIX symlink does). Returns 0 on success or -1 when unsupported/denied;
// on Windows this needs Developer Mode or the symlink privilege.
int  kl_file_symlink(const char *target, const char *linkpath);
// Open a file for binary append. With `create` nonzero a missing file is
// created using the POSIX `mode` bits (ignored on Windows); otherwise the
// file must already exist. Returns a FILE* or NULL with a reason in err.
FILE *kl_file_open_append(const char *path, int mode, int create,
                          char *err, size_t cap);
// Truncate an existing file to `size` bytes (grow/keep/extend accepted).
int  kl_file_truncate(const char *path, unsigned long long size);
// Create an empty, uniquely named file under the platform temp directory.
// `tag` is the stable basename prefix, `suffix` includes the leading dot.
// Fills `path` on success and returns 0; -1 fails with `err`.
int  kl_temp_file_create(const char *tag, const char *suffix,
                         char *path, size_t path_cap,
                         char *err, size_t err_cap);
// Create a new uniquely named private directory under the platform temp
// directory. `tag` is the stable basename prefix. Fills `path` on success.
int  kl_temp_dir_create(const char *tag, char *path, size_t path_cap,
                        char *err, size_t err_cap);

// Create `path` and any missing parents (mkdir -p). `mode` is the POSIX mode
// (e.g. 0755 or 0700); it is ignored on Windows. Returns 0 on success or -1
// with a concrete reason in err (also when a component exists but is not a
// directory).
int kl_dir_create_p(const char *path, int mode, char *err, size_t cap);
// Remove an empty directory (non-recursive). Returns 0 when removed or
// already missing, -1 with a concrete reason on failure.
int kl_dir_remove(const char *path, char *err, size_t cap);

// ---- directory listing ----------------------------------------------------
// List entry names of `path`, optionally filtered by a required suffix (e.g.
// ".json"; NULL keeps all) and optionally restricted to regular files (symlinks
// and special files are skipped). Names are sorted bytewise so overlay/profile
// and pack-hash iteration is deterministic. Returns 0 on success or -1 with a
// concrete reason in err (including a missing/unreadable directory). Free with
// kl_dir_list_free().
typedef struct {
    char **names;
    size_t count;
} KlDirList;

int  kl_dir_list(const char *path, const char *suffix, int regular_only,
                 KlDirList *out, char *err, size_t cap);
void kl_dir_list_free(KlDirList *list);

// ---- child processes ------------------------------------------------------
// Run an argv program without a shell, capturing merged stdout+stderr.
// `argv` is NULL-terminated (argv[0] required); `env_set` optionally lists
// "KEY=VALUE" overrides applied on top of the inherited environment, and
// `env_unset` lists variable names removed first. timeout_ms <= 0 waits
// without a timeout; max_output == 0 keeps up to 128 KiB (extra bytes are
// drained, not buffered). Returns 0 when the child was started and waited for
// (inspect exit_code/timed_out/cancelled/term_signal), or -1 on infrastructure
// failure with a concrete reason in err. A missing executable exits with code
// 127; a timeout kills the child and reports exit_code 124 and timed_out = 1.
//
// Optional fields: `process_group` starts the child in its own process group
// (POSIX setsid-like child group; Windows CREATE_NEW_PROCESS_GROUP) so a
// timeout or cancel also terminates descendants where the platform supports
// it; `cancel` points to a frontend flag that is polled while waiting (a
// non-zero value kills the child and sets cancelled = 1, exit_code = 130);
// `discard_stderr` sends stderr to the null device instead of merging it into
// `out` (useful when stdout is data and stderr is diagnostics);
// `inherit_stdio` leaves the child attached to the parent's stdio instead of
// capturing it (`out` stays empty), for interactive download/progress tools.
// `stdin_data`/`stdin_len` feed the child's standard input when output is
// captured (ignored with inherit_stdio); writing never blocks on a full pipe
// and never raises SIGPIPE if the child exits early.
typedef struct {
    const char *const *argv;
    const char *const *env_set;
    const char *const *env_unset;
    int timeout_ms;
    size_t max_output;
    int process_group;
    const volatile sig_atomic_t *cancel;
    int discard_stderr;
    int inherit_stdio;
    const void *stdin_data;
    size_t stdin_len;
    // Capture shaping: `tail_output` keeps the last max_output bytes instead
    // of the first; `sanitize_output` maps control bytes to spaces like a
    // terminal capture; `capture_stderr` sends stderr to res->err_out (up to
    // max_stderr, defaulting to max_output) instead of merging it into `out`.
    int tail_output;
    int sanitize_output;
    int capture_stderr;
    size_t max_stderr;
} KlProcessSpec;

typedef struct {
    int exit_code;
    int timed_out;
    char *out;
    size_t out_len;
    int cancelled;      // stopped via spec->cancel
    int term_signal;    // POSIX signal that killed the child, or 0
    int truncated;      // output exceeded max_output and was capped
    char *err_out;      // separate stderr when spec->capture_stderr is set
    size_t err_out_len;
    int err_truncated;
    int exec_errno;     // POSIX errno when exec failed (exit_code 127), else 0
} KlProcessResult;

int  kl_process_run_capture(const KlProcessSpec *spec, KlProcessResult *res,
                            char *err, size_t cap);
void kl_process_result_free(KlProcessResult *res);

// Start a background/detached process (new session on POSIX, no console on
// Windows) and return immediately with its pid. stdin is the null device;
// stdout and stderr go to `log_path` (truncated) or the null device. The
// process is not a waitable child of the caller and is reaped by the system.
typedef struct {
    const char *const *argv;
    const char *const *env_set;
    const char *const *env_unset;
    const char *log_path;
    int log_mode;   // POSIX log file mode; 0 defaults to 0644
    int inherit_fd; // POSIX: extra descriptor kept open across exec, -1 none
} KlSpawnSpec;

int  kl_process_spawn_detached(const KlSpawnSpec *spec, long *pid_out,
                               char *err, size_t cap);

// Replace the current program image with argv (POSIX execv). On Windows,
// where exec does not exist, the child is launched with inherited stdio and
// the caller's process exits with its status. Returns -1 only when the program
// cannot be started, with a message in err.
int  kl_process_exec_replace(const char *const *argv, char *err, size_t cap);

// Start a supervised child that inherits the parent's stdio and exposes its
// pid. Unlike kl_process_spawn_detached the child stays a waitable child of
// the caller. `process_group` puts it in its own group; `close_extra_fds`
// (POSIX) closes descriptors above stderr before exec so server sockets do
// not leak into the child.
typedef struct {
    const char *const *argv;
    const char *const *env_set;
    const char *const *env_unset;
    int process_group;
    int close_extra_fds;
} KlProcSpec;

int  kl_process_start(const KlProcSpec *spec, long *pid_out,
                      char *err, size_t cap);
// Non-blocking probe: 1 when the child exited (and is reaped; *exit_code is
// the status, negative signal on POSIX), 0 while still running, -1 on error.
int  kl_process_try_wait(long pid, int *exit_code);
// Block until the child exits and reap it. Returns 0 on success, -1 on error.
int  kl_process_wait_pid(long pid, int *exit_code);

// ---- streaming child pipes -------------------------------------------------
// One end of a unidirectional byte pipe. On POSIX this is a file descriptor;
// on Windows a pipe HANDLE. KL_PIPE_INVALID marks an unused end.
#if defined(_WIN32)
typedef uintptr_t KlPipe;
#define KL_PIPE_INVALID ((KlPipe)~(uintptr_t)0)
#else
typedef int KlPipe;
#define KL_PIPE_INVALID ((KlPipe)-1)
#endif

typedef struct {
    const char *const *argv;
    const char *const *env_set;
    const char *const *env_unset;
    int process_group;
    int close_extra_fds;   // POSIX: close descriptors above stderr before exec
    int pipe_stdin;        // parent gets a write end for the child's stdin
    int pipe_stdout;       // parent gets a read end for the child's stdout
    int discard_stderr;    // send child stderr to the null device
} KlPipeSpec;

typedef struct {
    long pid;
    KlPipe in;    // KL_PIPE_INVALID unless spec->pipe_stdin
    KlPipe out;   // KL_PIPE_INVALID unless spec->pipe_stdout
} KlPipeChild;

// Start a child with optional stdin/stdout pipes. Use kl_process_try_wait /
// kl_process_wait_pid / kl_process_terminate_group on child.pid, and
// kl_pipe_* on the endpoints. Returns 0 on success, -1 with err on failure.
int  kl_process_spawn_pipes(const KlPipeSpec *spec, KlPipeChild *child,
                            char *err, size_t cap);
// Create a standalone anonymous byte pipe (e.g. a wake pipe for a supervisor
// loop). `nonblocking` requests non-blocking reads/writes where supported;
// polling via kl_pipe_poll remains the portable readiness check. Both ends
// start as KL_PIPE_INVALID on failure.
int  kl_pipe_create(KlPipe *read_end, KlPipe *write_end, int nonblocking,
                    char *err, size_t cap);
// Read up to n bytes: >0 bytes read, 0 on clean EOF, -1 on error. Retries
// EINTR. Write sends all bytes unless the pipe breaks (returns -1, SIGPIPE
// suppressed). Poll waits up to timeout_ms and returns 1 when readable or
// closed, 0 on timeout, -1 on error.
long kl_pipe_read(KlPipe p, void *buf, size_t n);
long kl_pipe_write(KlPipe p, const void *buf, size_t n);
int  kl_pipe_poll(KlPipe p, int timeout_ms);
void kl_pipe_close(KlPipe p);

// Terminate a process started with process_group set, including descendants
// where the platform supports it. `hard` forces immediate termination.
int  kl_process_terminate_group(long pid, int hard);

// ---- stream sockets -------------------------------------------------------
// Local (Unix-domain) stream endpoints for the engine transport. KlSocket is
// a POSIX file descriptor or a Windows SOCKET; KL_SOCKET_INVALID is closed.
// kl_socket_local_connect retries every 20 ms until timeout_ms elapses (a
// freshly spawned worker may not have bound yet); timeout_ms <= 0 makes one
// attempt. kl_socket_local_listen removes a stale path and binds with 0600
// permissions where the platform supports them. read/write retry EINTR and
// return the transferred byte count, 0 for clean EOF on read, or -1 with a
// concrete reason in err.
#if defined(_WIN32)
typedef uintptr_t KlSocket;
#define KL_SOCKET_INVALID ((KlSocket)~(uintptr_t)0)
#else
typedef int KlSocket;
#define KL_SOCKET_INVALID ((KlSocket)-1)
#endif

int  kl_socket_tcp_connect(KlSocket *out, const char *host, int port,
                           int timeout_ms, char *err, size_t cap);
// Bind and listen on a TCP endpoint (`host` like "127.0.0.1" or "0.0.0.0",
// `port` 0 picks an ephemeral port). Returns the listener and, when
// bound_port is non-NULL, the actual port. SO_REUSEADDR is applied.
int  kl_socket_tcp_listen(KlSocket *out, const char *host, int port,
                          int backlog, int *bound_port, char *err, size_t cap);
// Create two connected local stream endpoints (in-process wake/control pair).
int  kl_socket_pair_local(KlSocket out[2], char *err, size_t cap);
// Send one best-effort local datagram to a Unix-domain socket path, with
// "@abstract" names supported on POSIX (used for sd_notify-style state
// messages). Windows has no AF_UNIX datagram path here, so it reports an
// explicit error; callers generally only invoke this when a socket is set.
int  kl_socket_local_dgram_send(const char *path, const void *data, size_t n,
                                char *err, size_t cap);
int  kl_socket_local_connect(KlSocket *out, const char *path, int timeout_ms,
                             char *err, size_t cap);
int  kl_socket_local_listen(KlSocket *out, const char *path, int backlog,
                            char *err, size_t cap);
int  kl_socket_accept(KlSocket listener, KlSocket *out, char *err, size_t cap);
// Wait for readiness on one or more endpoints. Each item sets `events` and
// receives `revents` using KL_SOCKET_POLL_*; timeout_ms < 0 waits forever, 0
// polls immediately. Returns the number of ready items, 0 on timeout, or -1
// with a concrete reason in err. EINTR is retried internally.
#define KL_SOCKET_POLL_READ  (1u << 0)
#define KL_SOCKET_POLL_HUP   (1u << 1)
#define KL_SOCKET_POLL_ERR   (1u << 2)
#define KL_SOCKET_POLL_WRITE (1u << 3)
typedef struct {
    KlSocket sock;
    unsigned events;
    unsigned revents;
} KlSocketPoll;

int  kl_socket_poll(KlSocketPoll *items, int n, int timeout_ms,
                    char *err, size_t cap);
long kl_socket_read(KlSocket s, void *buf, size_t n, char *err, size_t cap);
long kl_socket_write(KlSocket s, const void *buf, size_t n, char *err,
                     size_t cap);
int  kl_socket_shutdown(KlSocket s);
// Half-close the sending direction (POSIX SHUT_WR / Windows SD_SEND) while
// keeping the receive side usable for a final response.
int  kl_socket_shutdown_write(KlSocket s);
// Discard up to max_bytes of immediately readable data without blocking.
// Returns the discarded byte count (0 when nothing is queued or the peer has
// closed) or -1 on a transport error. Used to drain a rejected request before
// close so the peer can still read the response.
long kl_socket_drain(KlSocket s, size_t max_bytes);
// Non-blocking EOF probe: 1 when the peer closed its sending side, 0 while it
// is open or nothing is queued, -1 on a transport error.
int  kl_socket_peer_closed(KlSocket s, char *err, size_t cap);
// Bound blocking reads/writes on a stream endpoint; timeout_ms <= 0 clears
// the bound (wait forever). Returns 0 or -1 with a concrete reason in err.
int  kl_socket_set_timeout(KlSocket s, int timeout_ms, char *err, size_t cap);
// Separate receive/send bounds; <= 0 disables the respective timeout.
int  kl_socket_set_timeouts(KlSocket s, int recv_ms, int send_ms,
                            char *err, size_t cap);
void kl_socket_close(KlSocket s);

// Ignore SIGPIPE on POSIX so a broken child/socket cannot kill the process.
// No-op on Windows, which has no SIGPIPE.
void kl_signal_ignore_pipe(void);
// Install simple handlers for graceful shutdown (SIGINT/SIGTERM) and terminal
// resize (SIGWINCH). Handlers run in signal context and may only set a
// volatile sig_atomic_t flag. Return 0 on success, -1 when unsupported or the
// handler cannot be installed.
int kl_signal_set_stop(void (*handler)(int));
int kl_signal_set_winch(void (*handler)(int));

// ---- terminal / stdio -----------------------------------------------------
// Minimal terminal primitives for the interactive chat UI. The seam hides
// termios/poll on POSIX and console modes on Windows so the frontend does not
// include platform headers. raw_enter fails (0) when stdin/stdout is not a TTY
// or raw mode cannot be set; raw_leave restores the saved mode.
#define KL_STDIO_IN  0
#define KL_STDIO_OUT 1
#define KL_STDIO_ERR 2
int  kl_term_is_tty(int which);
int  kl_term_raw_enter(char *err, size_t cap);
void kl_term_raw_leave(void);
// Query terminal size; fills cols/rows (0 when unknown) and returns 0 on
// success, -1 when no terminal size is available.
int  kl_term_size(int *cols, int *rows);
// Wait for stdin readiness: 1 readable, 0 timeout, -2 interrupted, -1 error.
int  kl_stdin_poll(int timeout_ms);
// Read stdin: >0 bytes, 0 EOF, -1 error (with *interrupted set on EINTR).
long kl_stdin_read(void *buf, size_t n, int *interrupted);
// Write all bytes to stdout; returns total bytes written or -1 on error.
long kl_stdout_write(const void *buf, size_t n);

// ---- network addresses ----------------------------------------------------
// IP literals and hostname resolution without exposing POSIX socket types.
// Families are KL_ADDR_IPV4 / KL_ADDR_IPV6; bytes are network byte order.
#define KL_ADDR_IPV4 4
#define KL_ADDR_IPV6 6
int  kl_ip_parse(const char *text, int *family, unsigned char out[16]);
int  kl_ip_format(int family, const void *bytes, char *out, size_t cap);
typedef struct {
    int           family;
    unsigned char bytes[16];
} KlHostAddr;
// Resolve `host` into up to `max` addresses (IPv4/IPv6, no port filtering).
// Returns 0 and sets *count, or -1 with a concrete reason in err.
int  kl_host_resolve(const char *host, KlHostAddr *out, int max, int *count,
                     char *err, size_t cap);

// Long-lived supervised child connected to the parent by a fresh local stream
// socket pair. `argv` is NULL-terminated; `env_set`/`env_unset` behave like
// KlProcessSpec. The seam appends the child endpoint descriptor to argv as
// `<socket_arg> <value>` when `socket_arg` is non-NULL (on POSIX the value is
// always fd 3; on Windows it is the inherited SOCKET handle in decimal).
// Returns an opaque child handle and fills *parent_sock with the other
// endpoint (owned by the caller), or NULL with a concrete reason in err.
typedef struct KlChild KlChild;

typedef struct {
    const char *const *argv;
    const char *socket_arg;
    const char *const *env_set;
    const char *const *env_unset;
} KlChildSpec;

KlChild *kl_child_spawn_socket(const KlChildSpec *spec, KlSocket *parent_sock,
                               char *err, size_t cap);
long kl_child_pid(const KlChild *child);
// Probe without blocking: 1 when the child has exited (and is reaped), 0 when
// it is still running, -1 on a platform wait error.
int  kl_child_poll(KlChild *child);
// Wait up to timeout_ms (>0) or indefinitely (<=0). Returns 1 on exit,
// 0 on timeout, -1 on a platform wait error. Exit is idempotent.
int  kl_child_wait(KlChild *child, int timeout_ms);
// Request termination: graceful (SIGTERM / TerminateProcess) or forced
// (SIGKILL / TerminateProcess). Best-effort; use kl_child_wait to reap.
void kl_child_terminate(KlChild *child, int hard);
// Release the handle without killing or waiting (use after exit or stop).
void kl_child_free(KlChild *child);

// ---- threads --------------------------------------------------------------
// Joinable worker threads for cold/background work. kl_thread_start launches
// `fn(arg)` and returns an opaque handle (NULL with a concrete reason in err).
// kl_thread_join waits for the worker and returns 0 (idempotent); free the
// handle with kl_thread_free, which joins first when needed.
typedef struct KlThread KlThread;
typedef void *(*KlThreadFn)(void *arg);

KlThread *kl_thread_start(KlThreadFn fn, void *arg, char *err, size_t cap);
int  kl_thread_join(KlThread *t, char *err, size_t cap);
// Release a fire-and-forget worker without waiting. The thread keeps running
// and owns its own resources; the handle is freed immediately.
void kl_thread_detach(KlThread *t);
void kl_thread_free(KlThread *t);

// ---- mutexes and condition variables -------------------------------------
// Opaque synchronization primitives for cold/worker coordination. Timed waits
// use the monotonic clock (same base as kl_mono_ms()); a deadline <= 0 waits
// without a timeout. kl_cond_wait_until returns 1 when woken or 0 on timeout.
// The caller holds the mutex while waiting; the mutex is reacquired on return.
typedef struct KlMutex KlMutex;
typedef struct KlCond KlCond;

KlMutex *kl_mutex_new(void);
// Recursive variant for callers that lock the same mutex through nested
// helpers; ownership still must be released by the locking thread.
KlMutex *kl_mutex_new_recursive(void);
void kl_mutex_free(KlMutex *m);
void kl_mutex_lock(KlMutex *m);
// Non-blocking acquire: returns 1 when acquired and 0 when already held, or
// 0 for a NULL mutex. Release a successful acquire with kl_mutex_unlock.
int  kl_mutex_trylock(KlMutex *m);
void kl_mutex_unlock(KlMutex *m);

KlCond *kl_cond_new(void);
void kl_cond_free(KlCond *c);
void kl_cond_wait(KlCond *c, KlMutex *m);
int  kl_cond_wait_until(KlCond *c, KlMutex *m, long long mono_deadline_ms);
void kl_cond_broadcast(KlCond *c);

// Run `fn` exactly once across all threads. `flag` must point to a static
// zero-initialized int and outlive the callers. Returns 0 on success, -1 for
// invalid arguments.
int kl_once(int *flag, void (*fn)(void));

// ---- dynamic libraries ----------------------------------------------------
// Thin wrappers over dlopen/dlsym/dlclose (POSIX) and
// LoadLibraryA/GetProcAddress/FreeLibrary (Windows). Callers still spell the
// library name for their backend ("libcuda.so.1" / "nvcuda.dll"); these
// helpers only remove the platform API split and report concrete errors.

// Open a shared library with local symbol visibility. Returns NULL on failure
// and writes a short reason into err (when err && cap).
void *kl_dl_open(const char *path, char *err, size_t cap);
// Resolve one symbol, or NULL when absent.
void *kl_dl_sym(void *lib, const char *name);
void kl_dl_close(void *lib);
// Last error text from the platform loader, or "" when none.
const char *kl_dl_error(void);
// Shared-library suffix for this platform: ".so", ".dll" or ".dylib".
const char *kl_dl_suffix(void);

// ---- advisory file locks --------------------------------------------------
// Whole-file advisory lock used by single-writer state (autotune cache,
// schedules, queues, journals). Opens/creates `path` and locks it. Returns an
// opaque token, or NULL on failure with a concrete reason in err.
// `exclusive` selects write vs read lock; `nonblock` fails instead of waiting.
void *kl_file_lock(const char *path, int exclusive, int nonblock,
                   char *err, size_t cap);
void kl_file_unlock(void *lock);
// Underlying descriptor of a held lock (POSIX) or -1 where locks cannot be
// inherited by a child (Windows). `kl_file_lock_adopt` wraps a descriptor
// already inherited with its lock held; unlocking releases and closes it.
// Both are used when a detached worker takes over a journal lock.
int  kl_file_lock_fd(const void *lock);
void *kl_file_lock_adopt(int fd);
// Replace the held lock file's contents with `data` (used for pid files).
// Returns 0 on success, -1 with a reason in err.
int  kl_file_lock_write(void *lock, const void *data, size_t n,
                        char *err, size_t cap);

// ---- atomic file replacement ----------------------------------------------
// Writes a sibling temporary file, flushes/fsyncs it and renames it over
// `path`, so readers never see a partial file. The callback returns 0 on
// success; a non-zero result or any I/O failure removes the temporary file
// and leaves the old `path` untouched. Parent directories are the caller's
// responsibility. Returns 0 on success, -1 on failure (err filled when set).
typedef int (*KlAtomicWriteFn)(FILE *f, void *ctx);
int kl_write_file_atomic(const char *path, KlAtomicWriteFn write, void *ctx,
                         char *err, size_t cap);
// Same atomic replacement, but creates the sibling temp file with `mode`
// POSIX permission bits from the first byte (ignored on Windows).
int kl_write_file_atomic_mode(const char *path, KlAtomicWriteFn write,
                              void *ctx, int mode, char *err, size_t cap);
// Convenience form for an in-memory buffer. Creates a sibling temp file with
// `mode` (POSIX permission bits; ignored on Windows), flushes/syncs it and
// renames it over `path`. Returns 0 or -1 with a reason in err.
int kl_write_file_atomic_bytes(const char *path, const void *data, size_t len,
                               int mode, char *err, size_t cap);

#endif
