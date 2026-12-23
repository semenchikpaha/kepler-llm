// kl_platform.c — see kl_platform.h.
#include "kl_platform.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#include <limits.h>
#endif

const char *kl_platform_name(void) {
#if defined(_WIN32)
    return "windows";
#elif defined(__linux__)
    return "linux";
#elif defined(__APPLE__)
    return "macos";
#else
    return "unknown";
#endif
}

char kl_path_list_sep(void) {
#if defined(_WIN32)
    return ';';
#else
    return ':';
#endif
}

int kl_path_is_abs(const char *p) {
    if (!p || !*p) return 0;
#if defined(_WIN32)
    return (isalpha((unsigned char)p[0]) && p[1] == ':') ||
           p[0] == '\\' || p[0] == '/';
#else
    return p[0] == '/';
#endif
}

static int join(char *out, size_t cap, const char *base, const char *app,
                const char *tail) {
    if (!out || cap == 0 || !base || !*base || !app || !*app) return -1;
#if defined(_WIN32)
    const char sep = '\\';
#else
    const char sep = '/';
#endif
    int n;
    if (tail && *tail)
        n = snprintf(out, cap, "%s%c%s%c%s", base, sep, app, sep, tail);
    else
        n = snprintf(out, cap, "%s%c%s", base, sep, app);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

static int app_dir_posix(KllmAppDir which, const char *app, char *out,
                         size_t cap) {
    static const char *env_names[] = {
        "XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME"
    };
    static const char *home_tails[] = {
        ".local/share", ".cache", ".config", ".local/state"
    };
    if ((int)which < 0 || which > KLLM_APPDIR_STATE) return -1;
    const char *xdg = getenv(env_names[which]);
    if (xdg && *xdg) return join(out, cap, xdg, app, NULL);
    const char *home = getenv("HOME");
    if (home && *home) {
        char base[2048];
        int n = snprintf(base, sizeof base, "%s/%s", home, home_tails[which]);
        if (n <= 0 || (size_t)n >= sizeof base) return -1;
        return join(out, cap, base, app, NULL);
    }
    if (which == KLLM_APPDIR_CACHE) {
        char base[256];
        snprintf(base, sizeof base, "/tmp/%s-%ld", app, (long)getuid());
        int n = snprintf(out, cap, "%s", base);
        return n > 0 && (size_t)n < cap ? 0 : -1;
    }
    return join(out, cap, ".", app, NULL);
}

static int app_dir_windows(KllmAppDir which, const char *app, char *out,
                           size_t cap) {
    if ((int)which < 0 || which > KLLM_APPDIR_STATE) return -1;
    static const char *env_names[] = {
        "LOCALAPPDATA", "LOCALAPPDATA", "APPDATA", "LOCALAPPDATA"
    };
    static const char *tails[] = {
        NULL, "cache", NULL, "state"
    };
    const char *base = getenv(env_names[which]);
    if (!base || !*base) {
        const char *home = getenv("USERPROFILE");
        if ((which == KLLM_APPDIR_CACHE || which == KLLM_APPDIR_STATE) &&
            home && *home) {
            char local[2048];
            int n = snprintf(local, sizeof local, "%s\\AppData\\Local", home);
            if (n <= 0 || (size_t)n >= sizeof local) return -1;
            return join(out, cap, local, app, tails[which]);
        }
        return -1;
    }
    return join(out, cap, base, app, tails[which]);
}

int kl_platform_app_dir(KllmAppDir which, const char *app, char *out,
                        size_t cap) {
    if (!out || cap == 0 || !app || !*app) return -1;
#if defined(_WIN32)
    return app_dir_windows(which, app, out, cap);
#else
    return app_dir_posix(which, app, out, cap);
#endif
}

int kl_platform_tmp_dir(char *out, size_t cap) {
    if (!out || cap == 0) return -1;
#if defined(_WIN32)
    const char *v = getenv("TEMP");
    if (!v || !*v) v = getenv("TMP");
    if (!v || !*v) v = ".";
#else
    const char *v = getenv("TMPDIR");
    if (!v || !*v) v = "/tmp";
#endif
    int n = snprintf(out, cap, "%s", v);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

int kl_platform_self_exe(char *out, size_t cap) {
    if (!out || cap == 0) return -1;
#if defined(_WIN32)
    DWORD n = GetModuleFileNameA(NULL, out, (DWORD)cap);
    if (n == 0 || (size_t)n >= cap) return -1;
    out[n] = 0;
    return 0;
#else
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n <= 0) {
#if defined(__APPLE__)
        /* macOS has no /proc; callers fall back to argv[0]. */
#endif
        return -1;
    }
    buf[n] = 0;
    int m = snprintf(out, cap, "%s", buf);
    return m > 0 && (size_t)m < cap ? 0 : -1;
#endif
}
