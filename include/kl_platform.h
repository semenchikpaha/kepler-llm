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

#include <stddef.h>

// "windows", "linux", "macos" or "unknown".
const char *kl_platform_name(void);

// ';' on Windows, ':' elsewhere: separator in KLLM_PROFILES_DIR.
char kl_path_list_sep(void);

// 1 for an absolute path on this platform ("/" on POSIX; "/x", "\\x" or
// "C:\x"/"C:/x" on Windows).
int kl_path_is_abs(const char *p);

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

// Absolute path of the running executable, or -1 when it cannot be resolved
// (the caller may fall back to argv[0]). No shell, no PATH search.
int kl_platform_self_exe(char *out, size_t cap);

#endif
