// kl_platform.c — see kl_platform.h.
#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   // dladdr() for module_dir
#endif
#include "kl_platform.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
// This file uses the ANSI Win32 entry points explicitly; a UNICODE build
// (e.g. -municode) would otherwise macro-rename GetEnvironmentStrings.
#ifdef UNICODE
#undef UNICODE
#endif
#ifdef _UNICODE
#undef _UNICODE
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <errno.h>
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <malloc.h>
#include <process.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <wchar.h>
#include <sys/stat.h>
#else
#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <limits.h>

static long long platform_mono_ms(void);
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#if defined(_WIN32)
static void win_socket_noinherit(SOCKET s) {
    if (s != INVALID_SOCKET)
        SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, 0);
}
#else
static int fd_set_cloexec(int fd) {
    int fl = fcntl(fd, F_GETFD, 0);
    if (fl < 0) return -1;
    return fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
}

static int pipe_cloexec(int p[2]) {
    if (pipe(p) != 0) return -1;
    if (fd_set_cloexec(p[0]) != 0 || fd_set_cloexec(p[1]) != 0) {
        int e = errno;
        close(p[0]);
        close(p[1]);
        p[0] = p[1] = -1;
        errno = e;
        return -1;
    }
    return 0;
}
#endif

#if defined(_WIN32)
// ---- UTF-8 <-> UTF-16 path/environment seam -------------------------------
// Internal strings are UTF-8; Win32 wide APIs are the only reliable way to
// open paths containing non-ASCII characters (Cyrillic, emoji, non-ASCII
// user names). Invalid UTF-8 falls back to the ANSI code page so legacy
// narrow argv/environment input still works.

static wchar_t *win_utf8_to_wide(const char *s) {
    if (!s) return NULL;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
    DWORD cp = CP_UTF8, flags = MB_ERR_INVALID_CHARS;
    if (n <= 0) {
        cp = CP_ACP;
        flags = 0;
        n = MultiByteToWideChar(cp, flags, s, -1, NULL, 0);
        if (n <= 0) {
            SetLastError(ERROR_NO_UNICODE_TRANSLATION);
            errno = EINVAL;
            return NULL;
        }
    }
    wchar_t *w = malloc((size_t)n * sizeof *w);
    if (!w) return NULL;
    if (MultiByteToWideChar(cp, flags, s, -1, w, n) <= 0) {
        free(w);
        SetLastError(ERROR_NO_UNICODE_TRANSLATION);
        errno = EINVAL;
        return NULL;
    }
    return w;
}

static char *win_wide_to_utf8_alloc(const wchar_t *w) {
    if (!w) return NULL;
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (n <= 0) return NULL;
    char *s = malloc((size_t)n);
    if (!s) return NULL;
    if (WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL) <= 0) {
        free(s);
        return NULL;
    }
    return s;
}

static int win_wide_to_utf8(const wchar_t *w, char *out, size_t cap) {
    if (!w || !out || cap == 0) return -1;
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (n <= 0 || (size_t)n > cap) return -1;
    if (WideCharToMultiByte(CP_UTF8, 0, w, -1, out, n, NULL, NULL) <= 0)
        return -1;
    return 0;
}

static DWORD win_file_attrs(const char *path) {
    wchar_t *w = win_utf8_to_wide(path);
    if (!w) return INVALID_FILE_ATTRIBUTES;
    DWORD a = GetFileAttributesW(w);
    free(w);
    return a;
}

static HANDLE win_create_file(const char *path, DWORD access, DWORD share,
                              LPSECURITY_ATTRIBUTES sa, DWORD disp,
                              DWORD attrs, HANDLE templ) {
    wchar_t *w = win_utf8_to_wide(path);
    if (!w) return INVALID_HANDLE_VALUE;
    HANDLE h = CreateFileW(w, access, share, sa, disp, attrs, templ);
    free(w);
    return h;
}

static BOOL win_delete_file(const char *path) {
    wchar_t *w = win_utf8_to_wide(path);
    if (!w) return FALSE;
    BOOL ok = DeleteFileW(w);
    DWORD e = GetLastError();
    free(w);
    if (!ok) SetLastError(e);
    return ok;
}

static BOOL win_move_file(const char *from, const char *to, DWORD flags) {
    wchar_t *wf = win_utf8_to_wide(from);
    wchar_t *wt = win_utf8_to_wide(to);
    int conv_ok = wf && wt;
    BOOL ok = conv_ok ? MoveFileExW(wf, wt, flags) : FALSE;
    DWORD e = GetLastError();
    free(wf);
    free(wt);
    if (!ok) SetLastError(conv_ok ? e : ERROR_NO_UNICODE_TRANSLATION);
    return ok;
}

// A reader that forgot FILE_SHARE_DELETE makes MoveFileExW fail transiently.
// Retry briefly so atomic replacement survives standard Windows readers too.
static BOOL win_move_file_retry(const char *from, const char *to, DWORD flags) {
    for (int attempt = 0; ; attempt++) {
        if (win_move_file(from, to, flags)) return TRUE;
        DWORD e = GetLastError();
        if (attempt >= 19 ||
            (e != ERROR_ACCESS_DENIED && e != ERROR_SHARING_VIOLATION &&
             e != ERROR_LOCK_VIOLATION)) {
            SetLastError(e);
            return FALSE;
        }
        Sleep(5);
    }
}

static int win_mkdir(const char *path) {
    wchar_t *w = win_utf8_to_wide(path);
    if (!w) return -1;
    int rc = _wmkdir(w);
    free(w);
    return rc;
}

static int win_access(const char *path, int mode) {
    wchar_t *w = win_utf8_to_wide(path);
    if (!w) return -1;
    int rc = _waccess(w, mode);
    free(w);
    return rc;
}

// ---- UTF-8 fopen/remove/rename/getenv wrappers (kl_win_paths.h) -----------
FILE *kl_win_fopen(const char *path, const char *mode) {
    if (!path || !mode) {
        errno = EINVAL;
        return NULL;
    }
    wchar_t *wp = win_utf8_to_wide(path);
    wchar_t *wm = win_utf8_to_wide(mode);
    int conv_ok = wp && wm;
    FILE *f = conv_ok ? _wfopen(wp, wm) : NULL;
    DWORD e = GetLastError();
    free(wp);
    free(wm);
    if (!f && !conv_ok) {
        errno = EINVAL;
        SetLastError(ERROR_NO_UNICODE_TRANSLATION);
    } else if (!f) {
        SetLastError(e);
    }
    return f;
}

int kl_win_remove(const char *path) {
    if (!path) {
        errno = EINVAL;
        return -1;
    }
    wchar_t *w = win_utf8_to_wide(path);
    if (!w) {
        errno = EINVAL;
        return -1;
    }
    BOOL ok = DeleteFileW(w);
    if (!ok) ok = RemoveDirectoryW(w);
    DWORD e = GetLastError();
    free(w);
    if (ok) return 0;
    errno = (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) ? ENOENT
          : (e == ERROR_ACCESS_DENIED) ? EACCES : EIO;
    return -1;
}

int kl_win_rename(const char *from, const char *to) {
    if (!from || !to) {
        errno = EINVAL;
        return -1;
    }
    if (win_move_file(from, to, MOVEFILE_REPLACE_EXISTING)) return 0;
    errno = EIO;
    return -1;
}

typedef struct WinEnvCache {
    char *name;
    char *value;
    struct WinEnvCache *next;
} WinEnvCache;

static WinEnvCache *g_win_env_cache;
static CRITICAL_SECTION g_win_env_cs;
static volatile LONG g_win_env_lock_state;

// Lazy one-time init instead of a GCC constructor: MSVC has no portable
// constructor attribute, and Win32 interlocked state works on MinGW too.
static void win_env_lock(void) {
    if (InterlockedCompareExchange(&g_win_env_lock_state, 1, 0) == 0) {
        InitializeCriticalSection(&g_win_env_cs);
        InterlockedExchange(&g_win_env_lock_state, 2);
    } else {
        while (InterlockedCompareExchange(&g_win_env_lock_state, 2, 2) != 2)
            Sleep(1);
    }
    EnterCriticalSection(&g_win_env_cs);
}

static void win_env_unlock(void) {
    LeaveCriticalSection(&g_win_env_cs);
}

static char *win_query_env(const char *name) {
    wchar_t *wn = win_utf8_to_wide(name);
    if (!wn) return NULL;
    DWORD cap = 256;
    char *result = NULL;
    for (;;) {
        wchar_t *buf = malloc((size_t)cap * sizeof *buf);
        if (!buf) break;
        SetLastError(0);
        DWORD n = GetEnvironmentVariableW(wn, buf, cap);
        if (n == 0) {
            DWORD e = GetLastError();
            free(buf);
            if (e == ERROR_ENVVAR_NOT_FOUND) break;
            result = _strdup("");
            break;
        }
        if (n < cap) {
            result = win_wide_to_utf8_alloc(buf);
            free(buf);
            break;
        }
        free(buf);
        cap = n + 1;
    }
    free(wn);
    return result;
}

static void win_env_cache_forget_locked(const char *name) {
    WinEnvCache **pp = &g_win_env_cache;
    while (*pp) {
        WinEnvCache *e = *pp;
        if (!_stricmp(e->name, name)) {
            *pp = e->next;
            free(e->name);
            free(e->value);
            free(e);
        } else {
            pp = &e->next;
        }
    }
}

char *kl_win_getenv(const char *name) {
    if (!name || !*name) return NULL;
    win_env_lock();
    char *hit = NULL;
    for (WinEnvCache *e = g_win_env_cache; e; e = e->next) {
        if (!_stricmp(e->name, name)) {
            hit = e->value;
            break;
        }
    }
    if (hit) {
        win_env_unlock();
        return hit;
    }
    char *val = win_query_env(name);
    if (val) {
        WinEnvCache *e = malloc(sizeof *e);
        char *nm = _strdup(name);
        if (e && nm) {
            e->name = nm;
            e->value = val;
            e->next = g_win_env_cache;
            g_win_env_cache = e;
        } else {
            free(e);
            free(nm);
        }
    }
    win_env_unlock();
    return val;
}

static int win_env_key_in(const wchar_t *key, size_t klen,
                          const char *const *list) {
    if (!list) return 0;
    for (int i = 0; list[i]; i++) {
        const char *eq = strchr(list[i], '=');
        size_t nl = eq ? (size_t)(eq - list[i]) : strlen(list[i]);
        if (nl != klen) continue;
        wchar_t *wk = win_utf8_to_wide(list[i]);
        int match = wk && !_wcsnicmp(wk, key, klen);
        free(wk);
        if (match) return 1;
    }
    return 0;
}

// Build a UTF-16 environment block for CreateProcessW, preserving non-ASCII
// inherited values and applying UTF-8 KEY=VALUE overrides/deletions.
static wchar_t *build_env_block(const char *const *set,
                                const char *const *unset) {
    size_t cap = 4096, len = 0;
    wchar_t *blk = malloc(cap * sizeof *blk);
    if (!blk) return NULL;
    LPWCH env = GetEnvironmentStringsW();
    if (!env) {
        free(blk);
        return NULL;
    }
    for (LPCWCH p = env; *p; p += wcslen(p) + 1) {
        const wchar_t *eq = wcschr(p, L'=');
        size_t klen = eq ? (size_t)(eq - p) : wcslen(p);
        if (win_env_key_in(p, klen, unset) || win_env_key_in(p, klen, set))
            continue;
        size_t n = wcslen(p) + 1;
        if (len + n + 1 > cap) {
            size_t nc = cap;
            while (len + n + 1 > nc) nc *= 2;
            wchar_t *nb = realloc(blk, nc * sizeof *nb);
            if (!nb) {
                FreeEnvironmentStringsW(env);
                free(blk);
                return NULL;
            }
            blk = nb;
            cap = nc;
        }
        memcpy(blk + len, p, n * sizeof *p);
        len += n;
    }
    FreeEnvironmentStringsW(env);
    if (set) {
        for (int i = 0; set[i]; i++) {
            wchar_t *ws = win_utf8_to_wide(set[i]);
            if (!ws) {
                free(blk);
                return NULL;
            }
            size_t n = wcslen(ws) + 1;
            if (len + n + 1 > cap) {
                size_t nc = cap;
                while (len + n + 1 > nc) nc *= 2;
                wchar_t *nb = realloc(blk, nc * sizeof *nb);
                if (!nb) {
                    free(ws);
                    free(blk);
                    return NULL;
                }
                blk = nb;
                cap = nc;
            }
            memcpy(blk + len, ws, n * sizeof *ws);
            len += n;
            free(ws);
        }
    }
    blk[len++] = 0;
    return blk;
}

static BOOL win_create_process(const char *cmd, wchar_t *envblk, DWORD flags,
                               STARTUPINFOW *si, PROCESS_INFORMATION *pi) {
    wchar_t *wcmd = win_utf8_to_wide(cmd);
    if (!wcmd) {
        SetLastError(ERROR_NO_UNICODE_TRANSLATION);
        return FALSE;
    }
    if (envblk) flags |= CREATE_UNICODE_ENVIRONMENT;
    BOOL ok = CreateProcessW(NULL, wcmd, NULL, NULL, TRUE, flags, envblk,
                             NULL, si, pi);
    DWORD e = GetLastError();
    free(wcmd);
    if (!ok) SetLastError(e);
    return ok;
}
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

long kl_process_id(void) {
#if defined(_WIN32)
    return (long)GetCurrentProcessId();
#else
    return (long)getpid();
#endif
}

long kl_process_uid(void) {
#if defined(_WIN32)
    return 0;
#else
    return (long)getuid();
#endif
}

int kl_platform_cpu_count(void) {
#if defined(_WIN32)
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwNumberOfProcessors > 0 ? (int)si.dwNumberOfProcessors : 1;
#else
#ifdef _SC_NPROCESSORS_ONLN
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
#else
    return 1;
#endif
#endif
}

long kl_platform_page_size(void) {
#if defined(_WIN32)
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return (long)si.dwPageSize;
#else
#ifdef _SC_PAGESIZE
    long n = sysconf(_SC_PAGESIZE);
    return n > 0 ? n : 0;
#else
    return 0;
#endif
#endif
}

int kl_time_local(time_t t, struct tm *out) {
    if (!out) return -1;
#if defined(_WIN32)
    return localtime_s(out, &t) == 0 ? 0 : -1;
#else
    return localtime_r(&t, out) ? 0 : -1;
#endif
}

int kl_time_utc(time_t t, struct tm *out) {
    if (!out) return -1;
#if defined(_WIN32)
    return gmtime_s(out, &t) == 0 ? 0 : -1;
#else
    return gmtime_r(&t, out) ? 0 : -1;
#endif
}

time_t kl_time_local_to_epoch(struct tm *tm) {
    if (!tm) return (time_t)-1;
    return mktime(tm);
}

time_t kl_time_utc_to_epoch(struct tm *tm) {
    if (!tm) return (time_t)-1;
#if defined(_WIN32)
    return _mkgmtime(tm);
#else
    return timegm(tm);
#endif
}

int kl_platform_home_dir(char *out, size_t cap) {
    if (!out || cap == 0) return -1;
#if defined(_WIN32)
    const char *v = getenv("USERPROFILE");
    if (!v || !*v) {
        const char *drive = getenv("HOMEDRIVE");
        const char *path = getenv("HOMEPATH");
        if (drive && *drive && path && *path) {
            int n = snprintf(out, cap, "%s%s", drive, path);
            return n > 0 && (size_t)n < cap ? 0 : -1;
        }
        return -1;
    }
#else
    const char *v = getenv("HOME");
    if (!v || !*v) return -1;
#endif
    int n = snprintf(out, cap, "%s", v);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

int kl_platform_system(KlPlatformSystem *out, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!out) {
        if (err && cap) snprintf(err, cap, "%s", "system info output is NULL");
        return -1;
    }
    memset(out, 0, sizeof *out);
#if defined(_WIN32)
    wchar_t whost[256];
    DWORD hlen = (DWORD)(sizeof whost / sizeof whost[0]);
    if (!GetComputerNameW(whost, &hlen)) {
        if (err && cap)
            snprintf(err, cap, "GetComputerName failed: %lu",
                     (unsigned long)GetLastError());
        return -1;
    }
    if (win_wide_to_utf8(whost, out->host, sizeof out->host) != 0) {
        if (err && cap) snprintf(err, cap, "%s", "host name is too long");
        return -1;
    }
    snprintf(out->os, sizeof out->os, "%s", "Windows");
    OSVERSIONINFOA vi;
    memset(&vi, 0, sizeof vi);
    vi.dwOSVersionInfoSize = sizeof vi;
    if (GetVersionExA(&vi))
        snprintf(out->kernel, sizeof out->kernel, "%lu.%lu.%lu",
                 (unsigned long)vi.dwMajorVersion,
                 (unsigned long)vi.dwMinorVersion,
                 (unsigned long)vi.dwBuildNumber);
    SYSTEM_INFO si;
    GetNativeSystemInfo(&si);
    switch (si.wProcessorArchitecture) {
    case PROCESSOR_ARCHITECTURE_AMD64: snprintf(out->machine, sizeof out->machine, "x86_64"); break;
    case PROCESSOR_ARCHITECTURE_INTEL: snprintf(out->machine, sizeof out->machine, "x86"); break;
    case PROCESSOR_ARCHITECTURE_ARM64: snprintf(out->machine, sizeof out->machine, "arm64"); break;
    case PROCESSOR_ARCHITECTURE_ARM: snprintf(out->machine, sizeof out->machine, "arm"); break;
    default: snprintf(out->machine, sizeof out->machine, "unknown"); break;
    }
    return 0;
#else
    struct utsname u;
    if (uname(&u) != 0) {
        if (err && cap) snprintf(err, cap, "uname failed: %s", strerror(errno));
        return -1;
    }
    snprintf(out->host, sizeof out->host, "%s", u.nodename);
    snprintf(out->os, sizeof out->os, "%s", u.sysname);
    snprintf(out->machine, sizeof out->machine, "%s", u.machine);
    snprintf(out->kernel, sizeof out->kernel, "%s", u.release);
    return 0;
#endif
}

int kl_platform_memory(KlPlatformMemory *out) {
    if (!out) return -1;
    memset(out, 0, sizeof *out);
#if defined(_WIN32)
    MEMORYSTATUSEX ms;
    memset(&ms, 0, sizeof ms);
    ms.dwLength = sizeof ms;
    if (!GlobalMemoryStatusEx(&ms)) return -1;
    out->total_bytes = (unsigned long long)ms.ullTotalPhys;
    out->available_bytes = (unsigned long long)ms.ullAvailPhys;
    return 0;
#else
    char *buf = NULL, rerr[128] = "";
    size_t len = 0;
    if (kl_file_read_all("/proc/meminfo", 1024 * 1024, 0, &buf, &len,
                         rerr, sizeof rerr) != 0)
        return -1;
    unsigned long long mem_total = 0, mem_avail = 0, mem_free = 0;
    unsigned long long swap_total = 0, swap_free = 0;
    char *p = buf, *end = buf + len;
    while (p < end) {
        char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
        char line[256];
        size_t copy = ll < sizeof line - 1 ? ll : sizeof line - 1;
        memcpy(line, p, copy);
        line[copy] = 0;
        char key[64];
        unsigned long long val = 0;
        char unit[16] = "";
        if (sscanf(line, "%63[^:]: %llu %15s", key, &val, unit) >= 2) {
            if (!strcmp(key, "MemTotal")) mem_total = val;
            else if (!strcmp(key, "MemAvailable")) mem_avail = val;
            else if (!strcmp(key, "MemFree")) mem_free = val;
            else if (!strcmp(key, "SwapTotal")) swap_total = val;
            else if (!strcmp(key, "SwapFree")) swap_free = val;
        }
        if (!nl) break;
        p = nl + 1;
    }
    free(buf);
    if (!mem_total) return -1;
    if (!mem_avail) mem_avail = mem_free;
    out->total_bytes = mem_total * 1024ULL;
    out->available_bytes = mem_avail * 1024ULL;
    out->swap_total_bytes = swap_total * 1024ULL;
    out->swap_free_bytes = swap_free * 1024ULL;
    return 0;
#endif
}

long long kl_platform_mono_ns(void) {
#if defined(_WIN32)
    LARGE_INTEGER freq, ctr;
    if (!QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0)
        return (long long)GetTickCount64() * 1000000LL;
    QueryPerformanceCounter(&ctr);
    return (long long)((double)ctr.QuadPart * 1e9 / (double)freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
#endif
}

long long kl_platform_mono_ms(void) {
    return kl_platform_mono_ns() / 1000000LL;
}

int kl_env_set(const char *name, const char *value) {
    if (!name || !*name) return -1;
#if defined(_WIN32)
    wchar_t *wn = win_utf8_to_wide(name);
    wchar_t *wv = value ? win_utf8_to_wide(value) : NULL;
    if (!wn || (value && !wv)) {
        free(wn);
        free(wv);
        return -1;
    }
    BOOL ok = SetEnvironmentVariableW(wn, value ? wv : NULL);
    free(wn);
    free(wv);
    if (!ok) return -1;
    win_env_lock();
    win_env_cache_forget_locked(name);
    win_env_unlock();
    return 0;
#else
    return (value ? setenv(name, value, 1) : unsetenv(name)) == 0 ? 0 : -1;
#endif
}

void *kl_aligned_alloc(size_t alignment, size_t size) {
    if (alignment < sizeof(void *)) alignment = sizeof(void *);
    if ((alignment & (alignment - 1)) != 0) return NULL;
    if (size == 0) size = 1;
#if defined(_WIN32)
    return _aligned_malloc(size, alignment);
#else
    void *p = NULL;
    return posix_memalign(&p, alignment, size) == 0 ? p : NULL;
#endif
}

void kl_aligned_free(void *p) {
    if (!p) return;
#if defined(_WIN32)
    _aligned_free(p);
#else
    free(p);
#endif
}

long long kl_platform_real_ms(void) {
#if defined(_WIN32)
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return (long long)((u.QuadPart - 116444736000000000ULL) / 10000ULL);
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

int kl_fd_write_all(int fd, const void *buf, size_t n) {
    if (!buf && n) return -1;
    const unsigned char *p = buf;
    size_t off = 0;
    while (off < n) {
#if defined(_WIN32)
        unsigned int chunk = n - off > 0x7fffffffu ? 0x7fffffffu : (unsigned int)(n - off);
        int w = _write(fd, p + off, chunk);
#else
        ssize_t w = write(fd, p + off, n - off);
#endif
        if (w < 0) {
#if !defined(_WIN32)
            if (errno == EINTR) continue;
#endif
            return -1;
        }
        if (w == 0) return -1;
        off += (size_t)w;
    }
    return 0;
}

long kl_platform_uptime_sec(void) {
#if defined(_WIN32)
    return (long)(GetTickCount64() / 1000ULL);
#else
    char *buf = NULL, rerr[128] = "";
    size_t len = 0;
    if (kl_file_read_all("/proc/uptime", 4096, 0, &buf, &len, rerr,
                         sizeof rerr) != 0)
        return -1;
    char *end = NULL;
    double v = strtod(buf, &end);
    int ok = end != buf && v >= 0;
    free(buf);
    return ok ? (long)v : -1;
#endif
}

int kl_platform_load_average(double out[3]) {
    if (!out) return -1;
#if defined(_WIN32)
    out[0] = out[1] = out[2] = 0.0;
    return -1;
#else
    char *buf = NULL, rerr[128] = "";
    size_t len = 0;
    if (kl_file_read_all("/proc/loadavg", 4096, 0, &buf, &len, rerr,
                         sizeof rerr) != 0)
        return -1;
    double a = 0, b = 0, c = 0;
    int ok = sscanf(buf, "%lf %lf %lf", &a, &b, &c) == 3;
    free(buf);
    if (!ok) return -1;
    out[0] = a;
    out[1] = b;
    out[2] = c;
    return 0;
#endif
}

int kl_platform_cpu_model(char *out, size_t cap) {
    if (!out || cap == 0) return -1;
    out[0] = 0;
#if defined(_WIN32)
    const char *v = getenv("PROCESSOR_IDENTIFIER");
    if (!v || !*v) return -1;
    int n = snprintf(out, cap, "%s", v);
    if (n <= 0 || (size_t)n >= cap) { out[0] = 0; return -1; }
    return 0;
#else
    char *buf = NULL, rerr[128] = "";
    size_t len = 0;
    if (kl_file_read_all("/proc/cpuinfo", 8 * 1024 * 1024, 0, &buf, &len,
                         rerr, sizeof rerr) != 0)
        return -1;
    static const char *keys[] = { "model name", "Processor", "Hardware" };
    int found = 0;
    char *p = buf, *end = buf + len;
    while (p < end) {
        char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
        char line[512];
        size_t copy = ll < sizeof line - 1 ? ll : sizeof line - 1;
        memcpy(line, p, copy);
        line[copy] = 0;
        for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
            size_t kl = strlen(keys[i]);
            if (strncmp(line, keys[i], kl) == 0) {
                char *colon = strchr(line, ':');
                if (colon) {
                    char *v = colon + 1;
                    while (*v == ' ' || *v == '\t') v++;
                    size_t vn = strlen(v);
                    while (vn && (v[vn - 1] == ' ' || v[vn - 1] == '\t' ||
                                  v[vn - 1] == '\r' || v[vn - 1] == '\n'))
                        v[--vn] = 0;
                    if (*v) {
                        int n = snprintf(out, cap, "%s", v);
                        if (n > 0 && (size_t)n < cap) found = 1;
                    }
                }
                if (found) break;
            }
        }
        if (found || !nl) break;
        p = nl + 1;
    }
    free(buf);
    if (!found) out[0] = 0;
    return found ? 0 : -1;
#endif
}

int kl_platform_disk(const char *path, unsigned long long *total_bytes,
                     unsigned long long *free_bytes) {
    if (!path || !*path) return -1;
#if defined(_WIN32)
    wchar_t *w = win_utf8_to_wide(path);
    if (!w) return -1;
    ULARGE_INTEGER avail, total, freeb;
    BOOL ok = GetDiskFreeSpaceExW(w, &avail, &total, &freeb);
    free(w);
    if (!ok) return -1;
    if (total_bytes) *total_bytes = (unsigned long long)total.QuadPart;
    if (free_bytes) *free_bytes = (unsigned long long)freeb.QuadPart;
    return 0;
#else
    struct statvfs vfs;
    if (statvfs(path, &vfs) != 0) return -1;
    if (total_bytes)
        *total_bytes = (unsigned long long)vfs.f_frsize * vfs.f_blocks;
    if (free_bytes)
        *free_bytes = (unsigned long long)vfs.f_frsize * vfs.f_bavail;
    return 0;
#endif
}

int kl_platform_battery(int *percent, char *status, size_t cap) {
    if (status && cap) status[0] = 0;
    if (percent) *percent = -1;
#if defined(_WIN32)
    SYSTEM_POWER_STATUS ps;
    if (!GetSystemPowerStatus(&ps)) return -1;
    if ((ps.BatteryFlag & 128) || ps.BatteryLifePercent == 255) return -1;
    if (percent) *percent = (int)ps.BatteryLifePercent;
    if (status && cap) {
        const char *st;
        if (ps.ACLineStatus == 1 && ps.BatteryLifePercent == 100) st = "Full";
        else if (ps.BatteryFlag & 8) st = "Charging";
        else if (ps.ACLineStatus == 1) st = "Not charging";
        else st = "Discharging";
        snprintf(status, cap, "%s", st);
    }
    return 0;
#else
    KlDirList list;
    if (kl_dir_list("/sys/class/power_supply", NULL, 0, &list, NULL, 0) != 0)
        return -1;
    int found = -1;
    for (size_t i = 0; i < list.count && found != 0; i++) {
        const char *name = list.names[i];
        if (!name[0] || name[0] == '.') continue;
        char path[PATH_MAX], buf[128];
        snprintf(path, sizeof path, "/sys/class/power_supply/%s/type", name);
        char *raw = NULL, rerr[128] = "";
        size_t len = 0;
        if (kl_file_read_all(path, sizeof buf, 0, &raw, &len, rerr,
                             sizeof rerr) != 0)
            continue;
        size_t copy = len < sizeof buf - 1 ? len : sizeof buf - 1;
        memcpy(buf, raw, copy);
        buf[copy] = 0;
        free(raw);
        char *nl = strpbrk(buf, "\r\n");
        if (nl) *nl = 0;
        if (strcmp(buf, "Battery") != 0) continue;
        snprintf(path, sizeof path, "/sys/class/power_supply/%s/capacity", name);
        raw = NULL; len = 0; rerr[0] = 0;
        if (kl_file_read_all(path, sizeof buf, 0, &raw, &len, rerr,
                             sizeof rerr) != 0)
            continue;
        copy = len < sizeof buf - 1 ? len : sizeof buf - 1;
        memcpy(buf, raw, copy);
        buf[copy] = 0;
        free(raw);
        char *end = NULL;
        long pct = strtol(buf, &end, 10);
        if (end == buf || pct < 0 || pct > 100) continue;
        if (percent) *percent = (int)pct;
        if (status && cap) {
            snprintf(path, sizeof path, "/sys/class/power_supply/%s/status", name);
            raw = NULL; len = 0; rerr[0] = 0;
            if (kl_file_read_all(path, sizeof buf, 0, &raw, &len, rerr,
                                 sizeof rerr) == 0) {
                copy = len < cap - 1 ? len : cap - 1;
                if (copy > sizeof buf - 1) copy = sizeof buf - 1;
                memcpy(status, raw, copy);
                status[copy] = 0;
                free(raw);
                char *e = strpbrk(status, "\r\n");
                if (e) *e = 0;
            }
        }
        found = 0;
    }
    kl_dir_list_free(&list);
    return found;
#endif
}

int kl_random_bytes(void *out, size_t n) {
    if (!out && n) return -1;
    unsigned char *p = out;
    size_t got = 0;
#if defined(_WIN32)
    typedef void *BCRYPT_ALG_HANDLE;
    typedef LONG NTSTATUS;
    typedef NTSTATUS (WINAPI *BCryptGenRandomFn)(BCRYPT_ALG_HANDLE, PUCHAR,
                                                 ULONG, ULONG);
    HMODULE mod = LoadLibraryA("bcrypt.dll");
    if (!mod) return -1;
    BCryptGenRandomFn gen = (BCryptGenRandomFn)(void *)
        GetProcAddress(mod, "BCryptGenRandom");
    int rc = -1;
    while (gen && got < n) {
        ULONG chunk = (n - got) > 0x10000u ? 0x10000u : (ULONG)(n - got);
        if (gen(NULL, p + got, chunk, 0x00000002u) != 0) break;
        got += chunk;
    }
    if (gen && got == n) rc = 0;
    FreeLibrary(mod);
    return rc;
#else
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return -1;
    while (got < n) {
        ssize_t r = read(fd, p + got, n - got);
        if (r > 0) { got += (size_t)r; continue; }
        if (r < 0 && errno == EINTR) continue;
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
#endif
}

void kl_sleep_ms(int ms) {
    if (ms <= 0) return;
#if defined(_WIN32)
    Sleep((DWORD)ms);
#else
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
#endif
}

int kl_stderr_silence(void) {
#if defined(_WIN32)
    int saved = _dup(2);
    if (saved < 0) return -1;
    int nul = _open("NUL", _O_WRONLY);
    if (nul < 0) { _close(saved); return -1; }
    if (_dup2(nul, 2) < 0) { _close(nul); _close(saved); return -1; }
    _close(nul);
    return saved;
#else
    int saved = dup(STDERR_FILENO);
    if (saved < 0) return -1;
    int nul = open("/dev/null", O_WRONLY);
    if (nul < 0) { close(saved); return -1; }
    if (dup2(nul, STDERR_FILENO) < 0) {
        close(nul);
        close(saved);
        return -1;
    }
    if (nul != STDERR_FILENO) close(nul);
    return saved;
#endif
}

void kl_stderr_restore(int token) {
    if (token < 0) return;
#if defined(_WIN32)
    _dup2(token, 2);
    _close(token);
#else
    dup2(token, STDERR_FILENO);
    close(token);
#endif
}

int kl_process_exists(long pid) {
    if (pid <= 0) return 0;
#if defined(_WIN32)
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                           (DWORD)pid);
    if (!h) return 0;
    DWORD code = 0;
    int alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
    CloseHandle(h);
    return alive;
#else
    return kill((pid_t)pid, 0) == 0 || errno == EPERM;
#endif
}

int kl_process_terminate(long pid, int hard) {
    if (pid <= 0) return -1;
#if defined(_WIN32)
    HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, (DWORD)pid);
    if (!h) return GetLastError() == ERROR_INVALID_PARAMETER ? 0 : -1;
    BOOL ok = TerminateProcess(h, hard ? 1u : 15u);
    DWORD e = GetLastError();
    CloseHandle(h);
    if (ok) return 0;
    HANDLE q = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                           (DWORD)pid);
    if (!q) return e == ERROR_INVALID_PARAMETER ? 0 : -1;
    DWORD code = 0;
    int gone = GetExitCodeProcess(q, &code) && code != STILL_ACTIVE;
    CloseHandle(q);
    return gone ? 0 : -1;
#else
    if (kill((pid_t)pid, hard ? SIGKILL : SIGTERM) == 0) return 0;
    return errno == ESRCH ? 0 : -1;
#endif
}

unsigned long long kl_process_start_id(long pid) {
    if (pid <= 0) return 0;
#if defined(_WIN32)
    HANDLE h;
    int self = (DWORD)pid == GetCurrentProcessId();
    if (self)
        h = GetCurrentProcess();
    else
        h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (!h) return 0;
    FILETIME creation, exit_time, kernel_time, user_time;
    BOOL ok = GetProcessTimes(h, &creation, &exit_time, &kernel_time,
                              &user_time);
    if (!self) CloseHandle(h);
    if (!ok) return 0;
    return ((unsigned long long)creation.dwHighDateTime << 32) |
           (unsigned long long)creation.dwLowDateTime;
#else
    char path[64];
    snprintf(path, sizeof path, "/proc/%ld/stat", pid);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char buf[1024];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    char *close_paren = strrchr(buf, ')');
    if (!close_paren) return 0;
    char *p = close_paren + 1;
    // After "comm)" the first token is the state letter; starttime is field
    // 22, i.e. the 19th number after the command name.
    while (*p == ' ') p++;
    while (*p && *p != ' ') p++;
    unsigned long long v = 0;
    for (int field = 4; field <= 22; field++) {
        while (*p == ' ') p++;
        if (!*p) return 0;
        char *end = NULL;
        v = strtoull(p, &end, 10);
        if (end == p) return 0;
        p = end;
        if (field == 22) return v;
    }
    return 0;
#endif
}

long long kl_process_rss_mb(long pid) {
    if (pid <= 0) return 0;
#if defined(_WIN32)
    int self = (DWORD)pid == GetCurrentProcessId();
    HANDLE h;
    if (self)
        h = GetCurrentProcess();
    else
        h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ,
                        FALSE, (DWORD)pid);
    if (!h) return 0;
    PROCESS_MEMORY_COUNTERS pmc;
    memset(&pmc, 0, sizeof pmc);
    BOOL ok = GetProcessMemoryInfo(h, &pmc, sizeof pmc);
    if (!self) CloseHandle(h);
    if (!ok) return 0;
    return (long long)((pmc.WorkingSetSize + (1u << 20) - 1) >> 20);
#else
    char path[64];
    snprintf(path, sizeof path, "/proc/%ld/statm", pid);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    unsigned long size = 0, resident = 0;
    int got = fscanf(f, "%lu %lu", &size, &resident);
    fclose(f);
    if (got != 2) return 0;
    long page = kl_platform_page_size();
    if (page <= 0) return 0;
    return (long long)((double)resident * page / (1024.0 * 1024.0) + 0.5);
#endif
}

#if !defined(_WIN32)
static void proc_clean_comm(const char *in, char *out, size_t cap) {
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)in;
         p && *p && n + 1 < cap; p++) {
        unsigned char c = *p;
        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
        else if (c < 0x20 || c == 0x7f) c = '?';
        out[n++] = (char)c;
    }
    out[n] = 0;
    while (n && (out[n - 1] == ' ' || out[n - 1] == '\t')) out[--n] = 0;
}

static int proc_read_entry(const char *dir, KlProcessInfo *e) {
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "/proc/%s/status", dir) >= (int)sizeof path)
        return -1;
    char *buf = NULL;
    size_t len = 0;
    char rerr[128] = "";
    if (kl_file_read_all(path, 128 * 1024, 0, &buf, &len, rerr,
                         sizeof rerr) != 0)
        return -1;
    char name[64] = "";
    unsigned long long rss = 0;
    char *p = buf;
    char *end = buf + len;
    while (p < end) {
        char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
        char line[512];
        size_t copy = ll < sizeof line - 1 ? ll : sizeof line - 1;
        memcpy(line, p, copy);
        line[copy] = 0;
        if (!strncmp(line, "Name:", 5)) {
            char *v = line + 5;
            while (*v == ' ' || *v == '\t') v++;
            proc_clean_comm(v, name, sizeof name);
        } else if (!strncmp(line, "VmRSS:", 6)) {
            unsigned long long v = 0;
            if (sscanf(line + 6, "%llu", &v) == 1) rss = v;
        }
        if (!nl) break;
        p = nl + 1;
    }
    free(buf);
    memset(e, 0, sizeof *e);
    e->pid = strtol(dir, NULL, 10);
    e->rss_kb = rss;
    if (name[0]) snprintf(e->comm, sizeof e->comm, "%s", name);
    else snprintf(e->comm, sizeof e->comm, "[%ld]", e->pid);
    return 0;
}
#else
static unsigned long long proc_rss_kb_win(DWORD pid) {
    HANDLE h;
    if (pid == GetCurrentProcessId())
        h = GetCurrentProcess();
    else
        h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ,
                        FALSE, pid);
    if (!h) return 0;
    PROCESS_MEMORY_COUNTERS pmc;
    memset(&pmc, 0, sizeof pmc);
    BOOL ok = GetProcessMemoryInfo(h, &pmc, sizeof pmc);
    if (pid != GetCurrentProcessId()) CloseHandle(h);
    return ok ? (unsigned long long)(pmc.WorkingSetSize / 1024u) : 0;
}
#endif

int kl_process_list(KlProcessInfo **out, int *count, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!out || !count) {
        if (err && cap) snprintf(err, cap, "invalid process-list output");
        return -1;
    }
    *out = NULL;
    *count = 0;
#if defined(_WIN32)
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        if (err && cap)
            snprintf(err, cap, "process snapshot failed: %lu",
                     (unsigned long)GetLastError());
        return -1;
    }
    PROCESSENTRY32W pe;
    memset(&pe, 0, sizeof pe);
    pe.dwSize = sizeof pe;
    KlProcessInfo *arr = NULL;
    int n = 0, max = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (pe.th32ProcessID == 0) continue;
            if (n >= max) {
                int nmax = max ? max * 2 : 64;
                KlProcessInfo *na = realloc(arr, (size_t)nmax * sizeof *na);
                if (!na) break;
                arr = na;
                max = nmax;
            }
            KlProcessInfo *e = &arr[n];
            memset(e, 0, sizeof *e);
            e->pid = (long)pe.th32ProcessID;
            char *nm = win_wide_to_utf8_alloc(pe.szExeFile);
            snprintf(e->comm, sizeof e->comm, "%s", nm ? nm : "");
            free(nm);
            e->rss_kb = proc_rss_kb_win(pe.th32ProcessID);
            n++;
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    *out = arr;
    *count = n;
    return 0;
#else
    KlDirList list;
    char derr[256] = "";
    if (kl_dir_list("/proc", NULL, 0, &list, derr, sizeof derr) != 0) {
        if (err && cap)
            snprintf(err, cap, "cannot read /proc: %s",
                     derr[0] ? derr : "I/O error");
        return -1;
    }
    KlProcessInfo *arr = NULL;
    int n = 0, max = 0;
    for (size_t li = 0; li < list.count; li++) {
        const char *name = list.names[li];
        if (!isdigit((unsigned char)name[0])) continue;
        int numeric = 1;
        for (const char *p = name; *p; p++)
            if (!isdigit((unsigned char)*p)) { numeric = 0; break; }
        if (!numeric) continue;
        if (n >= max) {
            int nmax = max ? max * 2 : 64;
            KlProcessInfo *na = realloc(arr, (size_t)nmax * sizeof *na);
            if (!na) break;
            arr = na;
            max = nmax;
        }
        if (proc_read_entry(name, &arr[n]) == 0) n++;
    }
    kl_dir_list_free(&list);
    *out = arr;
    *count = n;
    return 0;
#endif
}

char kl_path_list_sep(void) {
#if defined(_WIN32)
    return ';';
#else
    return ':';
#endif
}

int kl_path_real(const char *path, char *out, size_t cap) {
    if (!path || !*path || !out || cap < 2) return -1;
#if defined(_WIN32)
    wchar_t *wpath = win_utf8_to_wide(path);
    if (!wpath) return -1;
#if defined(_WIN32_WINNT) && _WIN32_WINNT >= 0x0600
    HANDLE h = CreateFileW(wpath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE |
                           FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        free(wpath);
        return -1;
    }
    wchar_t wtmp[4096];
    DWORD n = GetFinalPathNameByHandleW(
        h, wtmp, (DWORD)(sizeof wtmp / sizeof wtmp[0]), FILE_NAME_NORMALIZED);
    CloseHandle(h);
    free(wpath);
    if (n == 0 || n >= sizeof wtmp / sizeof wtmp[0]) return -1;
    char *tmp = win_wide_to_utf8_alloc(wtmp);
    if (!tmp) return -1;
    const char *p = tmp;
    int rc;
    if (!strncmp(p, "\\\\?\\UNC\\", 8))
        rc = snprintf(out, cap, "\\\\%s", p + 8) >= (int)cap ? -1 : 0;
    else {
        if (!strncmp(p, "\\\\?\\", 4)) p += 4;
        rc = snprintf(out, cap, "%s", p) >= (int)cap ? -1 : 0;
    }
    free(tmp);
    return rc;
#else
    wchar_t wfull[4096];
    DWORD n = GetFullPathNameW(wpath, (DWORD)(sizeof wfull / sizeof wfull[0]),
                               wfull, NULL);
    free(wpath);
    if (n == 0 || n >= sizeof wfull / sizeof wfull[0]) return -1;
    if (GetFileAttributesW(wfull) == INVALID_FILE_ATTRIBUTES) return -1;
    return win_wide_to_utf8(wfull, out, cap);
#endif
#else
    char tmp[PATH_MAX];
    if (!realpath(path, tmp)) return -1;
    size_t n = strlen(tmp);
    if (n + 1 > cap) return -1;
    memcpy(out, tmp, n + 1);
    return 0;
#endif
}

int kl_path_is_abs(const char *p) {
    if (!p || !*p) return 0;
#if defined(_WIN32)
    if (isalpha((unsigned char)p[0]) && p[1] == ':' &&
        (p[2] == '\\' || p[2] == '/'))
        return 1;
    return p[0] == '\\' || p[0] == '/';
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

#if !defined(_WIN32)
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
    if (xdg && xdg[0] == '/') return join(out, cap, xdg, app, NULL);
    const char *home = getenv("HOME");
    if (home && *home) {
        char base[2048];
        int n = snprintf(base, sizeof base, "%s/%s", home, home_tails[which]);
        if (n <= 0 || (size_t)n >= sizeof base) return -1;
        return join(out, cap, base, app, NULL);
    }
    if (which == KLLM_APPDIR_CACHE) {
        char base[256];
        snprintf(base, sizeof base, "/tmp/%s-%ld", app, kl_process_uid());
        int n = snprintf(out, cap, "%s", base);
        return n > 0 && (size_t)n < cap ? 0 : -1;
    }
    return join(out, cap, ".", app, NULL);
}
#endif

#if defined(_WIN32)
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
    if (base && *base) return join(out, cap, base, app, tails[which]);
    const char *home = getenv("USERPROFILE");
    if (home && *home) {
        char local[2048];
        const char *sub = which == KLLM_APPDIR_CONFIG
            ? "AppData\\Roaming" : "AppData\\Local";
        int n = snprintf(local, sizeof local, "%s\\%s", home, sub);
        if (n <= 0 || (size_t)n >= sizeof local) return -1;
        return join(out, cap, local, app, tails[which]);
    }
    if (which == KLLM_APPDIR_CACHE) {
        char tmp[512];
        if (kl_platform_tmp_dir(tmp, sizeof tmp) != 0) return -1;
        int n = snprintf(out, cap, "%s\\%s-%ld", tmp, app, kl_process_uid());
        return n > 0 && (size_t)n < cap ? 0 : -1;
    }
    return join(out, cap, ".", app, NULL);
}
#endif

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
    wchar_t wbuf[4096];
    DWORD n = GetModuleFileNameW(NULL, wbuf,
                                 (DWORD)(sizeof wbuf / sizeof wbuf[0]));
    if (n == 0 || n >= sizeof wbuf / sizeof wbuf[0]) return -1;
    return win_wide_to_utf8(wbuf, out, cap);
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

int kl_platform_module_dir(const void *sym, char *out, size_t cap) {
    if (!sym || !out || cap == 0) return -1;
#if defined(_WIN32)
    HMODULE mod = NULL;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)(uintptr_t)sym, &mod) || !mod)
        return -1;
    wchar_t wbuf[4096];
    DWORD n = GetModuleFileNameW(mod, wbuf,
                                 (DWORD)(sizeof wbuf / sizeof wbuf[0]));
    if (n == 0 || n >= sizeof wbuf / sizeof wbuf[0]) return -1;
    char *buf = win_wide_to_utf8_alloc(wbuf);
    if (!buf) return -1;
    char *slash = strrchr(buf, '\\');
    char *fwd = strrchr(buf, '/');
    if (fwd && (!slash || fwd > slash)) slash = fwd;
    if (!slash) {
        free(buf);
        return -1;
    }
    if (slash == buf) slash[1] = 0;
    else *slash = 0;
    char real[4096];
    if (kl_path_real(buf, real, sizeof real) == 0) {
        int m = snprintf(out, cap, "%s", real);
        free(buf);
        return m > 0 && (size_t)m < cap ? 0 : -1;
    }
    int m = snprintf(out, cap, "%s", buf);
    free(buf);
    return m > 0 && (size_t)m < cap ? 0 : -1;
#else
    Dl_info info;
    if (!dladdr(sym, &info) || !info.dli_fname || !info.dli_fname[0]) return -1;
    char buf[4096];
    int n = snprintf(buf, sizeof buf, "%s", info.dli_fname);
    if (n <= 0 || (size_t)n >= sizeof buf) return -1;
    char *slash = strrchr(buf, '/');
    if (!slash) return -1;
    if (slash == buf) slash[1] = 0;
    else *slash = 0;
    char real[4096];
    if (kl_path_real(buf, real, sizeof real) == 0)
        snprintf(buf, sizeof buf, "%s", real);
    int m = snprintf(out, cap, "%s", buf);
    return m > 0 && (size_t)m < cap ? 0 : -1;
#endif
}

int kl_platform_cwd(char *out, size_t cap) {
    if (!out || cap == 0) return -1;
#if defined(_WIN32)
    wchar_t wbuf[4096];
    DWORD n = GetCurrentDirectoryW(
        (DWORD)(sizeof wbuf / sizeof wbuf[0]), wbuf);
    if (n == 0 || n >= sizeof wbuf / sizeof wbuf[0]) return -1;
    return win_wide_to_utf8(wbuf, out, cap);
#else
    if (!getcwd(out, cap)) return -1;
    return 0;
#endif
}

int kl_path_find_exe(const char *name, char *out, size_t cap) {
    if (!name || !*name) return -1;
    if (out && cap) out[0] = 0;
#if defined(_WIN32)
    if (strchr(name, '/') || strchr(name, '\\')) {
        DWORD a = win_file_attrs(name);
        if (a == INVALID_FILE_ATTRIBUTES ||
            (a & FILE_ATTRIBUTE_DIRECTORY)) return -1;
        if (out && cap) {
            int n = snprintf(out, cap, "%s", name);
            if (n < 0 || (size_t)n >= cap) return -1;
        }
        return 0;
    }
    const char *path = getenv("PATH");
    if (!path) return -1;
    const char *pe = getenv("PATHEXT");
    if (!pe || !*pe) pe = ".COM;.EXE;.BAT;.CMD";
    const char *has_ext = strrchr(name, '.');
    for (const char *p = path; ; p = strchr(p, ';') ? strchr(p, ';') + 1 : NULL) {
        const char *semi = p ? strchr(p, ';') : NULL;
        size_t dlen = semi ? (size_t)(semi - p) : (p ? strlen(p) : 0);
        if (dlen == 0) dlen = 1;
        const char *dir = dlen == 1 && (!p || !*p || *p == ';') ? "." : p;
        char base[1024];
        int bn = snprintf(base, sizeof base, "%s\\%s", dir, "");
        if (bn > 0 && (size_t)bn < sizeof base) {
            size_t bl = (size_t)bn;
            size_t nl = strlen(name);
            if (bl + nl + 1 < sizeof base) {
                memcpy(base + bl, name, nl + 1);
                if (has_ext) {
                    DWORD a = win_file_attrs(base);
                    if (a != INVALID_FILE_ATTRIBUTES &&
                        !(a & FILE_ATTRIBUTE_DIRECTORY)) {
                        if (out && cap) {
                            int n = snprintf(out, cap, "%s", base);
                            if (n < 0 || (size_t)n >= cap) return -1;
                        }
                        return 0;
                    }
                } else {
                    for (const char *e = pe; *e; ) {
                        const char *semi2 = strchr(e, ';');
                        size_t el = semi2 ? (size_t)(semi2 - e) : strlen(e);
                        char cand[1200];
                        int cn = snprintf(cand, sizeof cand, "%s%.*s", base,
                                          (int)(el > 16 ? 16 : el), e);
                        if (cn > 0 && (size_t)cn < sizeof cand) {
                            DWORD a = win_file_attrs(cand);
                            if (a != INVALID_FILE_ATTRIBUTES &&
                                !(a & FILE_ATTRIBUTE_DIRECTORY)) {
                                if (out && cap) {
                                    int n = snprintf(out, cap, "%s", cand);
                                    if (n < 0 || (size_t)n >= cap) return -1;
                                }
                                return 0;
                            }
                        }
                        if (!semi2) break;
                        e = semi2 + 1;
                    }
                }
            }
        }
        if (!semi) break;
    }
    return -1;
#else
    if (strchr(name, '/')) {
        if (access(name, X_OK) != 0) return -1;
        if (out && cap) {
            int n = snprintf(out, cap, "%s", name);
            if (n < 0 || (size_t)n >= cap) return -1;
        }
        return 0;
    }
    const char *path = getenv("PATH");
    if (!path) return -1;
    const char sep = kl_path_list_sep();
    const char *p = path;
    while (p) {
        const char *e = strchr(p, sep);
        size_t dlen = e ? (size_t)(e - p) : strlen(p);
        char full[4096];
        int n;
        if (dlen == 0)
            n = snprintf(full, sizeof full, "./%s", name);
        else
            n = snprintf(full, sizeof full, "%.*s/%s", (int)dlen, p, name);
        if (n > 0 && (size_t)n < sizeof full && access(full, X_OK) == 0) {
            if (out && cap) {
                if ((size_t)n >= cap) return -1;
                memcpy(out, full, (size_t)n + 1);
            }
            return 0;
        }
        if (!e) break;
        p = e + 1;
    }
    return -1;
#endif
}

static const char *path_last_sep(const char *path) {
    const char *slash = strrchr(path, '/');
#if defined(_WIN32)
    const char *bslash = strrchr(path, '\\');
    if (bslash && (!slash || bslash > slash)) slash = bslash;
#endif
    return slash;
}

int kl_path_dirname(const char *path, char *out, size_t cap) {
    if (!path || !out || cap == 0) return -1;
    const char *sep = path_last_sep(path);
    if (!sep) { snprintf(out, cap, "."); return 0; }
    size_t n = (size_t)(sep - path);
    if (n == 0) {
        n = 1;                               // "/model" -> "/"
#if defined(_WIN32)
    } else if (n == 2 && path[1] == ':' &&
               isalpha((unsigned char)path[0])) {
        n = 3;                               // "C:\\model" -> "C:\\"
#endif
    }
    if (n >= cap) n = cap - 1;
    memmove(out, path, n);
    out[n] = 0;
    return 0;
}

int kl_path_basename(const char *path, char *out, size_t cap) {
    if (!path || !out || cap == 0) return -1;
    const char *sep = path_last_sep(path);
    snprintf(out, cap, "%s", sep ? sep + 1 : path);
    return 0;
}

int kl_platform_exe_sibling(const char *exe, const char *name,
                            char *out, size_t cap) {
    if (!exe || !*exe || !name || !*name || !out || cap == 0) return -1;
    char dir[4096];
    if (kl_path_dirname(exe, dir, sizeof dir) != 0) return -1;
    char sep = 0;
    size_t dl = strlen(dir);
    if (!(dl && (dir[dl - 1] == '/' || dir[dl - 1] == '\\'))) {
        const char *esep = path_last_sep(exe);
        sep = esep ? *esep : '/';
    }
#if defined(_WIN32)
    char ext[8] = ".exe";
    size_t nl = strlen(name);
    if (nl >= 4 && (name[nl - 4] == '.') &&
        (name[nl - 3] == 'e' || name[nl - 3] == 'E') &&
        (name[nl - 2] == 'x' || name[nl - 2] == 'X') &&
        (name[nl - 1] == 'e' || name[nl - 1] == 'E'))
        ext[0] = 0;
    int n = sep ? snprintf(out, cap, "%s%c%s%s", dir, sep, name, ext)
                : snprintf(out, cap, "%s%s%s", dir, name, ext);
#else
    int n = sep ? snprintf(out, cap, "%s%c%s", dir, sep, name)
                : snprintf(out, cap, "%s%s", dir, name);
#endif
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

int kl_platform_sibling_path(const char *name, char *out, size_t cap) {
    char exe[4096];
    if (kl_platform_self_exe(exe, sizeof exe) != 0) return -1;
    return kl_platform_exe_sibling(exe, name, out, cap);
}

void *kl_dl_open(const char *path, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!path || !*path) {
        if (err && cap) snprintf(err, cap, "%s", "empty library path");
        return NULL;
    }
#if defined(_WIN32)
    wchar_t *wpath = win_utf8_to_wide(path);
    HMODULE h = wpath ? LoadLibraryW(wpath) : NULL;
    DWORD e = GetLastError();
    free(wpath);
    if (!h) {
        SetLastError(e);
        if (err && cap) snprintf(err, cap, "LoadLibrary(%s) failed: %lu",
                                 path, (unsigned long)e);
        return NULL;
    }
    return (void *)h;
#else
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        const char *de = dlerror();
        if (err && cap) snprintf(err, cap, "%s", de ? de : "dlopen failed");
        return NULL;
    }
    return h;
#endif
}

void *kl_dl_sym(void *lib, const char *name) {
    if (!lib || !name || !*name) return NULL;
#if defined(_WIN32)
    return (void *)GetProcAddress((HMODULE)lib, name);
#else
    return dlsym(lib, name);
#endif
}

void kl_dl_close(void *lib) {
    if (!lib) return;
#if defined(_WIN32)
    FreeLibrary((HMODULE)lib);
#else
    dlclose(lib);
#endif
}

const char *kl_dl_error(void) {
#if defined(_WIN32)
    static char buf[64];
    snprintf(buf, sizeof buf, "error %lu", (unsigned long)GetLastError());
    return buf;
#else
    const char *de = dlerror();
    return de ? de : "";
#endif
}

const char *kl_dl_suffix(void) {
#if defined(_WIN32)
    return ".dll";
#elif defined(__APPLE__)
    return ".dylib";
#else
    return ".so";
#endif
}

void *kl_file_lock(const char *path, int exclusive, int nonblock,
                   char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!path || !*path) {
        if (err && cap) snprintf(err, cap, "%s", "empty lock path");
        return NULL;
    }
#if defined(_WIN32)
    HANDLE h = win_create_file(path, GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE,
                               NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        if (err && cap) snprintf(err, cap, "open %s failed: %lu", path,
                                 (unsigned long)GetLastError());
        return NULL;
    }
    // Lock one byte far past any payload instead of the whole file: Windows
    // byte-range locks are mandatory, so locking 0..MAXDWORD would also block
    // ordinary readers and writers that open the file through another handle.
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    ov.Offset = 0xFFFFFFFEu;
    ov.OffsetHigh = 0x7FFFFFFFu;
    DWORD flags = (exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0) |
                  (nonblock ? LOCKFILE_FAIL_IMMEDIATELY : 0);
    if (!LockFileEx(h, flags, 0, 1, 0, &ov)) {
        DWORD e = GetLastError();
        CloseHandle(h);
        if (err && cap) {
            if (nonblock && (e == ERROR_LOCK_VIOLATION ||
                             e == ERROR_SHARING_VIOLATION))
                snprintf(err, cap, "%s is locked by another process", path);
            else
                snprintf(err, cap, "lock %s failed: %lu", path,
                         (unsigned long)e);
        }
        return NULL;
    }
    return (void *)h;
#else
    int fd = open(path, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        if (err && cap) snprintf(err, cap, "open %s: %s", path,
                                 strerror(errno));
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        fchmod(fd, 0600) != 0) {
        close(fd);
        if (err && cap) snprintf(err, cap, "%s is not a regular lock file", path);
        return NULL;
    }
    int op = (exclusive ? LOCK_EX : LOCK_SH) | (nonblock ? LOCK_NB : 0);
    for (;;) {
        if (flock(fd, op) == 0) break;
        if (errno == EINTR) continue;
        int e = errno;
        close(fd);
        if (err && cap) {
            if (nonblock && (e == EWOULDBLOCK || e == EAGAIN))
                snprintf(err, cap, "%s is locked by another process", path);
            else
                snprintf(err, cap, "lock %s: %s", path, strerror(e));
        }
        return NULL;
    }
    int *tok = malloc(sizeof *tok);
    if (!tok) {
        flock(fd, LOCK_UN);
        close(fd);
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return NULL;
    }
    *tok = fd;
    return tok;
#endif
}

void kl_file_unlock(void *lock) {
    if (!lock) return;
#if defined(_WIN32)
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    ov.Offset = 0xFFFFFFFEu;
    ov.OffsetHigh = 0x7FFFFFFFu;
    UnlockFileEx((HANDLE)lock, 0, 1, 0, &ov);
    CloseHandle((HANDLE)lock);
#else
    int *tok = lock;
    // Closing the descriptor releases the flock when this is the last
    // reference to the open file description. Do not call LOCK_UN: a detached
    // worker may have inherited the same descriptor and must keep the lock.
    close(*tok);
    free(tok);
#endif
}

int kl_file_lock_fd(const void *lock) {
#if defined(_WIN32)
    (void)lock;
    return -1;
#else
    if (!lock) return -1;
    const int *tok = lock;
    return *tok;
#endif
}

void *kl_file_lock_adopt(int fd) {
#if defined(_WIN32)
    (void)fd;
    return NULL;
#else
    if (fd < 0 || fcntl(fd, F_GETFD) < 0) return NULL;
    int *tok = malloc(sizeof *tok);
    if (!tok) return NULL;
    *tok = fd;
    return tok;
#endif
}

int kl_file_lock_write(void *lock, const void *data, size_t n,
                       char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!lock || (!data && n)) {
        if (err && cap) snprintf(err, cap, "%s", "invalid lock write");
        return -1;
    }
#if defined(_WIN32)
    HANDLE h = (HANDLE)lock;
    if (SetFilePointer(h, 0, NULL, FILE_BEGIN) == INVALID_SET_FILE_POINTER) {
        if (err && cap) snprintf(err, cap, "seek lock file failed: %lu",
                                 (unsigned long)GetLastError());
        return -1;
    }
    if (!SetEndOfFile(h)) {
        if (err && cap) snprintf(err, cap, "truncate lock file failed: %lu",
                                 (unsigned long)GetLastError());
        return -1;
    }
    const char *p = data;
    size_t off = 0;
    while (off < n) {
        DWORD chunk = n - off > 0xffffffffu ? 0xffffffffu : (DWORD)(n - off);
        DWORD wrote = 0;
        if (!WriteFile(h, p + off, chunk, &wrote, NULL) || !wrote) {
            if (err && cap) snprintf(err, cap, "write lock file failed: %lu",
                                     (unsigned long)GetLastError());
            return -1;
        }
        off += wrote;
    }
    return 0;
#else
    int fd = ((const int *)lock)[0];
    if (ftruncate(fd, 0) != 0 || lseek(fd, 0, SEEK_SET) < 0) {
        if (err && cap) snprintf(err, cap, "truncate lock file failed: %s",
                                 strerror(errno));
        return -1;
    }
    const char *p = data;
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, p + off, n - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            if (err && cap) snprintf(err, cap, "write lock file failed: %s",
                                     strerror(errno));
            return -1;
        }
        if (w == 0) {
            if (err && cap) snprintf(err, cap, "%s", "write lock file stalled");
            return -1;
        }
        off += (size_t)w;
    }
    return 0;
#endif
}

long kl_file_getline(char **line, size_t *cap, FILE *f) {
    if (!f || !line || !cap) return -1;
#if !defined(_WIN32)
    ssize_t n = getline(line, cap, f);
    if (n < 0 || (uint64_t)n > (uint64_t)LONG_MAX) return -1;
    return (long)n;
#else
    if (!*line || *cap == 0) {
        *cap = 128;
        *line = malloc(*cap);
        if (!*line) return -1;
    }
    size_t n = 0;
    for (;;) {
        int c = fgetc(f);
        if (c == EOF) break;
        if (n + 2 > *cap) {
            size_t nc = *cap * 2;
            char *p = realloc(*line, nc);
            if (!p) return -1;
            *line = p;
            *cap = nc;
        }
        (*line)[n++] = (char)c;
        if (c == '\n') break;
    }
    if (n == 0 && ferror(f)) return -1;
    if (n == 0) return -1;
    (*line)[n] = 0;
    return (long)n;
#endif
}

long long kl_file_tell(FILE *f) {
    if (!f) return -1;
#if defined(_WIN32)
    return (long long)_ftelli64(f);
#else
    off_t at = ftello(f);
    return at < 0 ? -1 : (long long)at;
#endif
}

int kl_file_seek(FILE *f, long long offset, int whence) {
    if (!f) return -1;
#if defined(_WIN32)
    return _fseeki64(f, offset, whence) == 0 ? 0 : -1;
#else
    return fseeko(f, (off_t)offset, whence) == 0 ? 0 : -1;
#endif
}

int kl_file_map_readonly(const char *path, void **data, size_t *size,
                         int *mapped, char *err, size_t cap) {
    if (data) *data = NULL;
    if (size) *size = 0;
    if (mapped) *mapped = 0;
    if (err && cap) err[0] = 0;
    if (!path || !*path || !data || !size || !mapped) {
        if (err && cap) snprintf(err, cap, "%s", "invalid map argument");
        return -1;
    }
#if defined(_WIN32)
    HANDLE h = win_create_file(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        if (err && cap) snprintf(err, cap, "open %s failed: %lu", path,
                                 (unsigned long)GetLastError());
        return -1;
    }
    LARGE_INTEGER li;
    memset(&li, 0, sizeof li);
    if (!GetFileSizeEx(h, &li) || li.QuadPart <= 0) {
        CloseHandle(h);
        if (err && cap) snprintf(err, cap, "%s",
                                 li.QuadPart == 0 ? "file is empty"
                                                  : "cannot read file size");
        return -1;
    }
    if ((uint64_t)li.QuadPart > (uint64_t)SIZE_MAX) {
        CloseHandle(h);
        if (err && cap) snprintf(err, cap, "%s", "file too large");
        return -1;
    }
    size_t sz = (size_t)li.QuadPart;
    HANDLE hm = CreateFileMappingW(h, NULL, PAGE_READONLY, 0, 0, NULL);
    void *p = hm ? MapViewOfFile(hm, FILE_MAP_READ, 0, 0, 0) : NULL;
    if (hm) CloseHandle(hm);
    if (p) {
        CloseHandle(h);
        *data = p;
        *size = sz;
        *mapped = 1;
        return 0;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        CloseHandle(h);
        if (err && cap) snprintf(err, cap, "open %s: %s", path,
                                 strerror(errno));
        return -1;
    }
    uint8_t *buf = malloc(sz);
    if (!buf) {
        fclose(f);
        CloseHandle(h);
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
    size_t got = fread(buf, 1, sz, f);
    fclose(f);
    CloseHandle(h);
    if (got != sz) {
        free(buf);
        if (err && cap) snprintf(err, cap, "short read on %s", path);
        return -1;
    }
    *data = buf;
    *size = sz;
    *mapped = 0;
    return 0;
#else
    int flags = O_RDONLY;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    int fd = open(path, flags);
    if (fd < 0) {
        if (err && cap) snprintf(err, cap, "open %s: %s", path,
                                 strerror(errno));
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        if (err && cap) snprintf(err, cap, "stat %s: %s", path,
                                 strerror(errno));
        close(fd);
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        if (err && cap) snprintf(err, cap, "%s", "not a regular file");
        close(fd);
        return -1;
    }
    if (st.st_size <= 0) {
        if (err && cap) snprintf(err, cap, "%s", "file is empty");
        close(fd);
        return -1;
    }
    if ((uint64_t)st.st_size > (uint64_t)SIZE_MAX) {
        if (err && cap) snprintf(err, cap, "%s", "file too large");
        close(fd);
        return -1;
    }
    size_t sz = (size_t)st.st_size;
    void *p = mmap(NULL, sz, PROT_READ, MAP_PRIVATE, fd, 0);
    if (p != MAP_FAILED) {
        close(fd);
        *data = p;
        *size = sz;
        *mapped = 1;
        return 0;
    }
    uint8_t *buf = malloc(sz);
    if (!buf) {
        close(fd);
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
    size_t got = 0;
    while (got < sz) {
        ssize_t n = read(fd, buf + got, sz - got);
        if (n > 0) got += (size_t)n;
        else if (n == 0) break;
        else if (errno != EINTR) break;
    }
    int saved = errno;
    close(fd);
    if (got != sz) {
        free(buf);
        if (err && cap) snprintf(err, cap, "short read on %s: %s", path,
                                 strerror(saved));
        return -1;
    }
    *data = buf;
    *size = sz;
    *mapped = 0;
    return 0;
#endif
}

void kl_file_unmap(void *data, size_t size, int mapped) {
    if (!data) return;
#if defined(_WIN32)
    if (mapped) UnmapViewOfFile(data);
    else free(data);
#else
    if (mapped) munmap(data, size);
    else free(data);
#endif
}

void kl_file_advise_huge(void *data, size_t size) {
#if !defined(_WIN32) && defined(MADV_HUGEPAGE)
    if (data && size) madvise(data, size, MADV_HUGEPAGE);
#else
    (void)data;
    (void)size;
#endif
}

void kl_file_release_pages(const void *data, size_t size) {
#if !defined(_WIN32) && defined(MADV_DONTNEED)
    if (data && size) madvise((void *)data, size, MADV_DONTNEED);
#else
    (void)data;
    (void)size;
#endif
}

static unsigned atomic_next_seq(void) {
#if defined(_WIN32)
    static volatile LONG counter;
    return (unsigned)InterlockedIncrement(&counter);
#else
    static unsigned counter;
    return __atomic_add_fetch(&counter, 1, __ATOMIC_RELAXED);
#endif
}

static void sync_parent_dir(const char *path) {
#if defined(_WIN32)
    (void)path;
#else
    char dir[4096];
    if (kl_path_dirname(path, dir, sizeof dir) != 0) return;
#if defined(O_DIRECTORY)
    int dfd = open(dir, O_RDONLY | O_DIRECTORY);
#else
    int dfd = open(dir, O_RDONLY);
#endif
    if (dfd >= 0) { (void)fsync(dfd); close(dfd); }
#endif
}

static int atomic_write_impl(const char *path, KlAtomicWriteFn write,
                             void *ctx, int mode, int use_mode,
                             char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!path || !*path || !write) {
        if (err && cap) snprintf(err, cap, "%s", "invalid atomic-write argument");
        return -1;
    }
    unsigned long pid = (unsigned long)kl_process_id();
    size_t plen = strlen(path);
    if (plen > SIZE_MAX - 48) {
        if (err && cap) snprintf(err, cap, "%s", "path too long");
        return -1;
    }
    size_t tcap = plen + 48;
    char *tmp = malloc(tcap);
    if (!tmp) {
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
    int fd = -1;
    for (int tries = 0; tries < 128 && fd < 0; tries++) {
        snprintf(tmp, tcap, "%s.tmp.%lu.%u", path, pid, atomic_next_seq());
#if defined(_WIN32)
        wchar_t *wtmp = win_utf8_to_wide(tmp);
        fd = wtmp ? _wopen(wtmp, _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY,
                           _S_IREAD | _S_IWRITE) : -1;
        free(wtmp);
#else
        fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL,
                  use_mode ? (mode_t)mode : (mode_t)0666);
#endif
        if (fd < 0 && errno != EEXIST) break;
    }
#if defined(_WIN32)
    FILE *f = fd >= 0 ? _fdopen(fd, "wb") : NULL;
#else
    FILE *f = fd >= 0 ? fdopen(fd, "wb") : NULL;
#endif
    if (!f) {
        if (fd >= 0) {
#if defined(_WIN32)
            _close(fd);
            win_delete_file(tmp);
#else
            close(fd);
            unlink(tmp);
#endif
        }
        if (err && cap) snprintf(err, cap, "open %s: %s", tmp,
                                 strerror(errno));
        free(tmp);
        return -1;
    }
    int bad = write(f, ctx) != 0;
    if (fflush(f) != 0 || ferror(f)) bad = 1;
#if defined(_WIN32)
    if (!bad && _commit(_fileno(f)) != 0) bad = 1;
#else
    if (!bad && fsync(fileno(f)) != 0) bad = 1;
#endif
    if (fclose(f) != 0) bad = 1;
    if (bad) {
        if (err && cap) snprintf(err, cap, "write %s failed", tmp);
#if defined(_WIN32)
        win_delete_file(tmp);
#else
        unlink(tmp);
#endif
        free(tmp);
        return -1;
    }
#if defined(_WIN32)
    if (!win_move_file_retry(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        if (err && cap) snprintf(err, cap, "replace %s failed: %lu", path,
                                 (unsigned long)GetLastError());
        win_delete_file(tmp);
        free(tmp);
        return -1;
    }
#else
    if (rename(tmp, path) != 0) {
        if (err && cap) snprintf(err, cap, "replace %s: %s", path,
                                 strerror(errno));
        unlink(tmp);
        free(tmp);
        return -1;
    }
    sync_parent_dir(path);
#endif
    free(tmp);
    return 0;
}

int kl_write_file_atomic(const char *path, KlAtomicWriteFn write, void *ctx,
                         char *err, size_t cap) {
    return atomic_write_impl(path, write, ctx, 0, 0, err, cap);
}

int kl_write_file_atomic_mode(const char *path, KlAtomicWriteFn write,
                              void *ctx, int mode, char *err, size_t cap) {
    return atomic_write_impl(path, write, ctx, mode, 1, err, cap);
}

int kl_write_file_atomic_bytes(const char *path, const void *data, size_t len,
                               int mode, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!path || !*path || (len && !data) || len > (size_t)0x7fffffff) {
        if (err && cap) snprintf(err, cap, "%s", "invalid atomic-write argument");
        return -1;
    }
    size_t plen = strlen(path);
    if (plen > SIZE_MAX - 64) {
        if (err && cap) snprintf(err, cap, "%s", "path too long");
        return -1;
    }
    size_t tcap = plen + 64;
    char *tmp = malloc(tcap);
    if (!tmp) {
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
    int fd = -1;
    for (int tries = 0; tries < 128 && fd < 0; tries++) {
        snprintf(tmp, tcap, "%s.tmp.%ld.%u", path, kl_process_id(),
                 atomic_next_seq());
#if defined(_WIN32)
        wchar_t *wtmp = win_utf8_to_wide(tmp);
        fd = wtmp ? _wopen(wtmp, _O_BINARY | _O_WRONLY | _O_CREAT | _O_EXCL,
                           _S_IREAD | _S_IWRITE) : -1;
        free(wtmp);
#else
        fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL, (mode_t)mode);
#endif
        if (fd < 0) {
            if (errno != EEXIST) break;
            continue;
        }
    }
    if (fd < 0) {
        if (err && cap) snprintf(err, cap, "open %s: %s", tmp, strerror(errno));
        free(tmp);
        return -1;
    }
    int bad = 0;
    const char *p = data;
    size_t off = 0;
    while (off < len) {
#if defined(_WIN32)
        int w = _write(fd, p + off, (unsigned int)(len - off));
#else
        ssize_t w = write(fd, p + off, len - off);
#endif
        if (w < 0) {
            if (errno == EINTR) continue;
            bad = 1;
            break;
        }
        if (w == 0) {
            bad = 1;
            errno = EIO;
            break;
        }
        off += (size_t)w;
    }
    if (!bad) {
#if defined(_WIN32)
        if (_commit(fd) != 0) bad = 1;
#else
        if (fsync(fd) != 0) bad = 1;
#endif
    }
    int close_rc;
#if defined(_WIN32)
    close_rc = _close(fd);
#else
    close_rc = close(fd);
#endif
    if (close_rc != 0 && !bad) bad = 1;
    if (bad) {
        if (err && cap) snprintf(err, cap, "write %s: %s", tmp, strerror(errno));
        kl_file_remove(tmp, NULL, 0);
        free(tmp);
        return -1;
    }
    if (kl_file_rename(tmp, path) != 0) {
        if (err && cap) snprintf(err, cap, "replace %s: %s", path, strerror(errno));
        kl_file_remove(tmp, NULL, 0);
        free(tmp);
        return -1;
    }
    sync_parent_dir(path);
    free(tmp);
    return 0;
}

static int dir_is_directory(const char *path) {
#if defined(_WIN32)
    DWORD a = win_file_attrs(path);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

int kl_file_exists(const char *path) {
    if (!path || !*path) return 0;
#if defined(_WIN32)
    return win_file_attrs(path) != INVALID_FILE_ATTRIBUTES;
#else
    return access(path, F_OK) == 0;
#endif
}

int kl_file_exists_nofollow(const char *path) {
    if (!path || !*path) return 0;
#if defined(_WIN32)
    return win_file_attrs(path) != INVALID_FILE_ATTRIBUTES;
#else
    struct stat st;
    return lstat(path, &st) == 0;
#endif
}

int kl_file_readable(const char *path) {
    if (!path || !*path) return 0;
#if defined(_WIN32)
    return win_access(path, 4) == 0;
#else
    return access(path, R_OK) == 0;
#endif
}

int kl_file_writable(const char *path) {
    if (!path || !*path) return 0;
#if defined(_WIN32)
    return win_access(path, 2) == 0;
#else
    return access(path, W_OK) == 0;
#endif
}

int kl_file_directory(const char *path) {
    if (!path || !*path) return 0;
#if defined(_WIN32)
    DWORD a = win_file_attrs(path);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

int kl_file_directory_nofollow(const char *path) {
    if (!path || !*path) return 0;
#if defined(_WIN32)
    DWORD a = win_file_attrs(path);
    return a != INVALID_FILE_ATTRIBUTES &&
           (a & FILE_ATTRIBUTE_DIRECTORY) &&
           !(a & FILE_ATTRIBUTE_REPARSE_POINT);
#else
    struct stat st;
    return lstat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

int kl_file_regular(const char *path) {
    if (!path || !*path) return 0;
#if defined(_WIN32)
    DWORD a = win_file_attrs(path);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
#endif
}

int kl_file_chmod(const char *path, int mode) {
    if (!path || !*path) return -1;
#if defined(_WIN32)
    (void)mode;
    return 0;
#else
    return chmod(path, (mode_t)mode);
#endif
}

int kl_file_mode(const char *path, int *mode) {
    if (mode) *mode = 0;
    if (!path || !*path || !mode) return -1;
#if defined(_WIN32)
    return kl_file_exists(path) ? 0 : -1;
#else
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    *mode = (int)(st.st_mode & 07777);
    return 0;
#endif
}

int kl_file_regular_nofollow(const char *path) {
    if (!path || !*path) return 0;
#if defined(_WIN32)
    DWORD a = win_file_attrs(path);
    return a != INVALID_FILE_ATTRIBUTES &&
           !(a & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
#else
    struct stat st;
    return lstat(path, &st) == 0 && S_ISREG(st.st_mode);
#endif
}

int kl_file_size(const char *path, unsigned long long *out) {
    if (out) *out = 0;
    if (!path || !*path || !out) return -1;
#if defined(_WIN32)
    wchar_t *w = win_utf8_to_wide(path);
    WIN32_FILE_ATTRIBUTE_DATA d;
    BOOL ok = w && GetFileAttributesExW(w, GetFileExInfoStandard, &d);
    free(w);
    if (!ok) return -1;
    *out = ((unsigned long long)d.nFileSizeHigh << 32) | d.nFileSizeLow;
    return 0;
#else
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    *out = (unsigned long long)st.st_size;
    return 0;
#endif
}

int kl_file_info(const char *path, KlFileInfo *out) {
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    if (!path || !*path) return -1;
#if defined(_WIN32)
    wchar_t *w = win_utf8_to_wide(path);
    WIN32_FILE_ATTRIBUTE_DATA d;
    BOOL ok = w && GetFileAttributesExW(w, GetFileExInfoStandard, &d);
    free(w);
    if (!ok) return -1;
    out->size = ((unsigned long long)d.nFileSizeHigh << 32) | d.nFileSizeLow;
    ULONGLONG ft = ((ULONGLONG)d.ftLastWriteTime.dwHighDateTime << 32) |
                   d.ftLastWriteTime.dwLowDateTime;
    long long total_sec = (long long)(ft / 10000000ULL) - 11644473600LL;
    out->mtime_sec = total_sec;
    out->mtime_nsec = (long long)(ft % 10000000ULL) * 100LL;
    ULONGLONG cft = ((ULONGLONG)d.ftCreationTime.dwHighDateTime << 32) |
                    d.ftCreationTime.dwLowDateTime;
    out->ctime_sec = (long long)(cft / 10000000ULL) - 11644473600LL;
    out->ctime_nsec = (long long)(cft % 10000000ULL) * 100LL;
    int is_dir = (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    int is_link = (d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    out->regular = !is_dir;
    out->regular_nofollow = !is_dir && !is_link;
    out->directory = is_dir;
    out->directory_nofollow = is_dir && !is_link;
    return 0;
#else
    struct stat st, lst;
    if (stat(path, &st) != 0) return -1;
    if (lstat(path, &lst) != 0) lst = st;
    out->size = (unsigned long long)st.st_size;
    out->mtime_sec = (long long)st.st_mtime;
    out->ctime_sec = (long long)st.st_ctime;
#if defined(__APPLE__)
    out->mtime_nsec = (long long)st.st_mtimespec.tv_nsec;
    out->ctime_nsec = (long long)st.st_ctimespec.tv_nsec;
#else
    out->mtime_nsec = (long long)st.st_mtim.tv_nsec;
    out->ctime_nsec = (long long)st.st_ctim.tv_nsec;
#endif
    out->regular = S_ISREG(st.st_mode);
    out->regular_nofollow = S_ISREG(lst.st_mode);
    out->directory = S_ISDIR(st.st_mode);
    out->directory_nofollow = S_ISDIR(lst.st_mode);
    return 0;
#endif
}

int kl_file_read_all(const char *path, size_t max, int nofollow,
                     char **out, size_t *len, char *err, size_t cap) {
    if (out) *out = NULL;
    if (len) *len = 0;
    if (err && cap) err[0] = 0;
    if (!path || !*path || !out || !len) {
        if (err && cap) snprintf(err, cap, "%s", "invalid read argument");
        return -1;
    }
#if defined(_WIN32)
    wchar_t *wpath = win_utf8_to_wide(path);
    if (!wpath) {
        if (err && cap) snprintf(err, cap, "open %s: invalid path", path);
        return -1;
    }
    DWORD flags = FILE_ATTRIBUTE_NORMAL;
    if (nofollow) flags |= FILE_FLAG_OPEN_REPARSE_POINT;
    // Readers must share delete access: the atomic writers replace files with
    // MoveFileExW, which fails if another handle opened the target without
    // FILE_SHARE_DELETE (the CRT fopen default). Concurrent presence reads and
    // snapshots therefore raced on Windows before this handle carried it.
    HANDLE h = CreateFileW(wpath, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE |
                           FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, flags, NULL);
    DWORD open_err = GetLastError();
    free(wpath);
    if (h == INVALID_HANDLE_VALUE) {
        if (open_err == ERROR_FILE_NOT_FOUND ||
            open_err == ERROR_PATH_NOT_FOUND)
            return -2;
        if (err && cap)
            snprintf(err, cap, "open %s: error %lu", path,
                     (unsigned long)open_err);
        return -1;
    }
    if (GetFileType(h) != FILE_TYPE_DISK) {
        if (err && cap) snprintf(err, cap, "%s", "not a regular file");
        CloseHandle(h);
        return -1;
    }
    BY_HANDLE_FILE_INFORMATION fi;
    if (!GetFileInformationByHandle(h, &fi)) {
        if (err && cap)
            snprintf(err, cap, "stat %s: error %lu", path,
                     (unsigned long)GetLastError());
        CloseHandle(h);
        return -1;
    }
    if ((fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (nofollow && (fi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))) {
        if (err && cap) snprintf(err, cap, "%s", "not a regular file");
        CloseHandle(h);
        return -1;
    }
    LARGE_INTEGER fsize;
    if (!GetFileSizeEx(h, &fsize) || fsize.QuadPart < 0 ||
        (unsigned long long)fsize.QuadPart > (unsigned long long)max) {
        if (err && cap) snprintf(err, cap, "%s", "file too large");
        CloseHandle(h);
        return -1;
    }
    size_t cap_alloc = fsize.QuadPart > 0
        ? (size_t)fsize.QuadPart
        : (max < 4096 ? max : 4096);
    char *buf = malloc(cap_alloc + 1);
    if (!buf) {
        CloseHandle(h);
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
    size_t got = 0;
    for (;;) {
        if (got == cap_alloc) {
            if (got >= max) {
                char extra = 0;
                DWORD nread = 0;
                if (!ReadFile(h, &extra, 1, &nread, NULL)) {
                    if (err && cap)
                        snprintf(err, cap, "read %s: error %lu", path,
                                 (unsigned long)GetLastError());
                    free(buf);
                    CloseHandle(h);
                    return -1;
                }
                if (nread == 0) break;
                free(buf);
                CloseHandle(h);
                if (err && cap) snprintf(err, cap, "%s", "file too large");
                return -1;
            }
            size_t ncap = cap_alloc ? cap_alloc * 2 : 4096;
            if (ncap < cap_alloc || ncap > max) ncap = max;
            char *nb = realloc(buf, ncap + 1);
            if (!nb) {
                free(buf);
                CloseHandle(h);
                if (err && cap) snprintf(err, cap, "%s", "out of memory");
                return -1;
            }
            buf = nb;
            cap_alloc = ncap;
        }
        size_t room = cap_alloc - got;
        if (room > 0x40000000u) room = 0x40000000u;
        DWORD nread = 0;
        if (!ReadFile(h, buf + got, (DWORD)room, &nread, NULL)) {
            if (err && cap)
                snprintf(err, cap, "read %s: error %lu", path,
                         (unsigned long)GetLastError());
            free(buf);
            CloseHandle(h);
            return -1;
        }
        if (nread == 0) break;
        got += nread;
    }
    CloseHandle(h);
    buf[got] = 0;
    *out = buf;
    *len = got;
    return 0;
#else
    int flags = O_RDONLY;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    if (nofollow) flags |= O_NOFOLLOW;
#else
    (void)nofollow;
#endif
    int fd = open(path, flags);
    if (fd < 0) {
        if (errno == ENOENT) return -2;
        if (err && cap) snprintf(err, cap, "open %s: %s", path, strerror(errno));
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        if (err && cap) snprintf(err, cap, "stat %s: %s", path, strerror(errno));
        close(fd);
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        if (err && cap) snprintf(err, cap, "%s", "not a regular file");
        close(fd);
        return -1;
    }
    if (st.st_size < 0 || (unsigned long long)st.st_size > max ||
        (unsigned long long)st.st_size > (unsigned long long)SIZE_MAX - 1) {
        if (err && cap) snprintf(err, cap, "%s", "file too large");
        close(fd);
        return -1;
    }
    size_t cap_alloc;
    if (st.st_size > 0) {
        cap_alloc = (size_t)st.st_size;
        if (cap_alloc > max) cap_alloc = max;
    } else {
        cap_alloc = max < 4096 ? max : 4096;
    }
    char *buf = malloc(cap_alloc + 1);
    if (!buf) {
        close(fd);
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
    size_t got = 0;
    for (;;) {
        if (got == cap_alloc) {
            if (got >= max) {
                char extra;
                ssize_t r;
                do r = read(fd, &extra, 1);
                while (r < 0 && errno == EINTR);
                if (r == 0) break;
                if (r > 0) {
                    free(buf);
                    close(fd);
                    if (err && cap) snprintf(err, cap, "%s", "file too large");
                    return -1;
                }
                free(buf);
                close(fd);
                if (err && cap) snprintf(err, cap, "%s", "short read");
                return -1;
            }
            size_t ncap = cap_alloc ? cap_alloc * 2 : 4096;
            if (ncap < cap_alloc || ncap > max) ncap = max;
            char *nb = realloc(buf, ncap + 1);
            if (!nb) {
                free(buf);
                close(fd);
                if (err && cap) snprintf(err, cap, "%s", "out of memory");
                return -1;
            }
            buf = nb;
            cap_alloc = ncap;
        }
        size_t room = cap_alloc - got;
        ssize_t r = read(fd, buf + got, room);
        if (r > 0) got += (size_t)r;
        else if (r == 0) break;
        else if (errno == EINTR) continue;
        else {
            free(buf);
            close(fd);
            if (err && cap) snprintf(err, cap, "read %s: %s", path,
                                     strerror(errno));
            return -1;
        }
    }
    close(fd);
    buf[got] = 0;
    *out = buf;
    *len = got;
    return 0;
#endif
}

int kl_file_mtime(const char *path, long long *out) {
    if (out) *out = 0;
    if (!path || !*path || !out) return -1;
#if defined(_WIN32)
    wchar_t *w = win_utf8_to_wide(path);
    WIN32_FILE_ATTRIBUTE_DATA d;
    BOOL ok = w && GetFileAttributesExW(w, GetFileExInfoStandard, &d);
    free(w);
    if (!ok) return -1;
    ULONGLONG ft = ((ULONGLONG)d.ftLastWriteTime.dwHighDateTime << 32) |
                   d.ftLastWriteTime.dwLowDateTime;
    *out = (long long)(ft / 10000000ULL) - 11644473600LL;
    return 0;
#else
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    *out = (long long)st.st_mtime;
    return 0;
#endif
}

int kl_file_symlink(const char *target, const char *linkpath) {
    if (!target || !*target || !linkpath || !*linkpath) return -1;
#if defined(_WIN32)
    wchar_t *wt = win_utf8_to_wide(target);
    wchar_t *wl = win_utf8_to_wide(linkpath);
    if (!wt || !wl) {
        free(wt);
        free(wl);
        return -1;
    }
    DWORD flags = 0;
    DWORD attr = GetFileAttributesW(wt);
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
        flags |= SYMBOLIC_LINK_FLAG_DIRECTORY;
    // Flag 0x2 = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE (Win10+).
    int rc = 0;
    if (!CreateSymbolicLinkW(wl, wt, flags | 0x2u))
        rc = CreateSymbolicLinkW(wl, wt, flags) ? 0 : -1;
    free(wt);
    free(wl);
    return rc;
#else
    return symlink(target, linkpath) == 0 ? 0 : -1;
#endif
}

int kl_file_set_mtime(const char *path, long long mtime_sec) {
    if (!path || !*path) return -1;
#if defined(_WIN32)
    HANDLE h = win_create_file(path, FILE_WRITE_ATTRIBUTES,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    ULONGLONG ticks = ((ULONGLONG)mtime_sec + 11644473600ULL) * 10000000ULL;
    FILETIME ft;
    ft.dwLowDateTime = (DWORD)(ticks & 0xffffffffu);
    ft.dwHighDateTime = (DWORD)(ticks >> 32);
    int rc = SetFileTime(h, NULL, NULL, &ft) ? 0 : -1;
    CloseHandle(h);
    return rc;
#else
    struct timespec ts[2];
    ts[0].tv_sec = (time_t)mtime_sec;
    ts[0].tv_nsec = 0;
    ts[1] = ts[0];
    return utimensat(AT_FDCWD, path, ts, 0) == 0 ? 0 : -1;
#endif
}

int kl_temp_file_create(const char *tag, const char *suffix,
                        char *path, size_t path_cap,
                        char *err, size_t err_cap) {
    if (err && err_cap) err[0] = 0;
    if (!tag || !*tag || !path || path_cap < 2) {
        if (err && err_cap) snprintf(err, err_cap, "%s", "invalid temp-file argument");
        return -1;
    }
    if (!suffix) suffix = "";
    char dir[PATH_MAX];
    if (kl_platform_tmp_dir(dir, sizeof dir) != 0) {
        if (err && err_cap) snprintf(err, err_cap, "%s", "no temp directory");
        return -1;
    }
    for (int attempt = 0; attempt < 64; attempt++) {
        unsigned char rnd[12];
        if (kl_random_bytes(rnd, sizeof rnd) != 0) {
            if (err && err_cap) snprintf(err, err_cap, "%s", "random bytes failed");
            return -1;
        }
        static const char hex[] = "0123456789abcdef";
        char token[sizeof rnd * 2 + 1];
        for (size_t i = 0; i < sizeof rnd; i++) {
            token[i * 2] = hex[rnd[i] >> 4];
            token[i * 2 + 1] = hex[rnd[i] & 15];
        }
        token[sizeof rnd * 2] = 0;
        int n = snprintf(path, path_cap, "%s/%s-%s%s", dir, tag, token, suffix);
        if (n < 0 || (size_t)n >= path_cap) {
            if (err && err_cap) snprintf(err, err_cap, "%s", "temp path too long");
            return -1;
        }
#if defined(_WIN32)
        HANDLE h = win_create_file(path, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                                   CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
            return 0;
        }
        DWORD e = GetLastError();
        if (e != ERROR_FILE_EXISTS && e != ERROR_ALREADY_EXISTS) {
            if (err && err_cap) snprintf(err, err_cap, "create %s failed: %lu",
                                         path, (unsigned long)e);
            return -1;
        }
#else
        int fd = open(path, O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
        if (fd >= 0) {
            close(fd);
            return 0;
        }
        if (errno != EEXIST) {
            if (err && err_cap) snprintf(err, err_cap, "create %s failed: %s",
                                         path, strerror(errno));
            return -1;
        }
#endif
    }
    if (err && err_cap) snprintf(err, err_cap, "%s", "temp file name collision");
    return -1;
}

int kl_temp_dir_create(const char *tag, char *path, size_t path_cap,
                       char *err, size_t err_cap) {
    if (err && err_cap) err[0] = 0;
    if (!tag || !*tag || !path || path_cap < 2) {
        if (err && err_cap) snprintf(err, err_cap, "%s", "invalid temp-dir argument");
        return -1;
    }
    char dir[PATH_MAX];
    if (kl_platform_tmp_dir(dir, sizeof dir) != 0) {
        if (err && err_cap) snprintf(err, err_cap, "%s", "no temp directory");
        return -1;
    }
    for (int attempt = 0; attempt < 64; attempt++) {
        unsigned char rnd[12];
        if (kl_random_bytes(rnd, sizeof rnd) != 0) {
            if (err && err_cap) snprintf(err, err_cap, "%s", "random bytes failed");
            return -1;
        }
        static const char hex[] = "0123456789abcdef";
        char token[sizeof rnd * 2 + 1];
        for (size_t i = 0; i < sizeof rnd; i++) {
            token[i * 2] = hex[rnd[i] >> 4];
            token[i * 2 + 1] = hex[rnd[i] & 15];
        }
        token[sizeof rnd * 2] = 0;
        int n = snprintf(path, path_cap, "%s/%s-%s", dir, tag, token);
        if (n < 0 || (size_t)n >= path_cap) {
            if (err && err_cap) snprintf(err, err_cap, "%s", "temp path too long");
            return -1;
        }
#if defined(_WIN32)
        wchar_t *wpath = win_utf8_to_wide(path);
        BOOL ok = wpath && CreateDirectoryW(wpath, NULL);
        DWORD e = GetLastError();
        free(wpath);
        if (ok) return 0;
        if (e != ERROR_ALREADY_EXISTS) {
            if (err && err_cap) snprintf(err, err_cap, "mkdir %s failed: %lu",
                                         path, (unsigned long)e);
            return -1;
        }
#else
        if (mkdir(path, 0700) == 0) return 0;
        if (errno != EEXIST) {
            if (err && err_cap) snprintf(err, err_cap, "mkdir %s failed: %s",
                                         path, strerror(errno));
            return -1;
        }
#endif
    }
    if (err && err_cap) snprintf(err, err_cap, "%s", "temp directory name collision");
    return -1;
}

FILE *kl_file_open_append(const char *path, int mode, int create,
                          char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!path || !*path) {
        if (err && cap) snprintf(err, cap, "%s", "empty file path");
        return NULL;
    }
#if defined(_WIN32)
    int flags = _O_WRONLY | _O_APPEND | _O_BINARY | _O_NOINHERIT;
    if (create) flags |= _O_CREAT;
    wchar_t *wpath = win_utf8_to_wide(path);
    int fd = wpath ? _wopen(wpath, flags, _S_IREAD | _S_IWRITE) : -1;
    free(wpath);
    if (fd < 0) {
        if (err && cap) snprintf(err, cap, "open %s: %s", path, strerror(errno));
        return NULL;
    }
    FILE *f = _fdopen(fd, "ab");
    if (!f) {
        if (err && cap) snprintf(err, cap, "fdopen %s: %s", path, strerror(errno));
        _close(fd);
    }
    return f;
#else
    int flags = O_WRONLY | O_APPEND;
    if (create) flags |= O_CREAT;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    int fd = open(path, flags, (mode_t)mode);
    if (fd < 0) {
        if (err && cap) snprintf(err, cap, "open %s: %s", path, strerror(errno));
        return NULL;
    }
    if (fd_set_cloexec(fd) != 0) {
        int e = errno;
        close(fd);
        if (err && cap) snprintf(err, cap, "open %s: %s", path, strerror(e));
        return NULL;
    }
    FILE *f = fdopen(fd, "a");
    if (!f) {
        if (err && cap) snprintf(err, cap, "fdopen %s: %s", path, strerror(errno));
        close(fd);
    }
    return f;
#endif
}

int kl_file_truncate(const char *path, unsigned long long size) {
    if (!path || !*path) return -1;
#if defined(_WIN32)
    HANDLE h = win_create_file(path, GENERIC_WRITE, FILE_SHARE_READ |
                               FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)size;
    BOOL ok = SetFilePointerEx(h, li, NULL, FILE_BEGIN) &&
              SetEndOfFile(h);
    CloseHandle(h);
    return ok ? 0 : -1;
#else
    return truncate(path, (off_t)size) == 0 ? 0 : -1;
#endif
}

int kl_file_rename(const char *from, const char *to) {
    if (!from || !*from || !to || !*to) return -1;
#if defined(_WIN32)
    return win_move_file_retry(from, to, MOVEFILE_REPLACE_EXISTING) ? 0 : -1;
#else
    return rename(from, to) == 0 ? 0 : -1;
#endif
}

int kl_file_hardlink(const char *existing, const char *newpath) {
    if (!existing || !*existing || !newpath || !*newpath) return -1;
#if defined(_WIN32)
    wchar_t *wn = win_utf8_to_wide(newpath);
    wchar_t *we = win_utf8_to_wide(existing);
    BOOL ok = wn && we && CreateHardLinkW(wn, we, NULL);
    free(wn);
    free(we);
    if (!ok) {
        errno = EEXIST;
        return -1;
    }
    return 0;
#else
    return link(existing, newpath);
#endif
}

int kl_file_remove(const char *path, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!path || !*path) {
        if (err && cap) snprintf(err, cap, "%s", "empty file path");
        return -1;
    }
#if defined(_WIN32)
    if (win_delete_file(path)) return 0;
    DWORD e = GetLastError();
    if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return 0;
    if (err && cap) snprintf(err, cap, "remove %s failed: %lu", path,
                             (unsigned long)e);
    return -1;
#else
    if (unlink(path) == 0) return 0;
    if (errno == ENOENT) return 0;
    if (err && cap) snprintf(err, cap, "remove %s failed: %s", path,
                             strerror(errno));
    return -1;
#endif
}

int kl_dir_create_p(const char *path, int mode, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!path || !*path) {
        if (err && cap) snprintf(err, cap, "%s", "empty directory path");
        return -1;
    }
    char *tmp = strdup(path);
    if (!tmp) {
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
    size_t len = strlen(tmp);
    while (len > 1 && (tmp[len - 1] == '/' || tmp[len - 1] == '\\'))
        tmp[--len] = 0;
    size_t start = 0;
#if defined(_WIN32)
    if (len >= 2 && tmp[1] == ':') start = 2;
    if (len >= 3 && (tmp[2] == '/' || tmp[2] == '\\')) start = 3;
#endif
    for (char *p = tmp + start; ; p++) {
        int sep = *p == '/' || *p == '\\';
        if (*p && !sep) continue;
        char saved = *p;
        *p = 0;
        if (tmp[0] && !dir_is_directory(tmp)) {
#if defined(_WIN32)
            int rc = win_mkdir(tmp);
#else
            int rc = mkdir(tmp, (mode_t)mode);
#endif
            if (rc != 0 && errno != EEXIST) {
                int e = errno;
                if (err && cap) snprintf(err, cap, "create %s: %s", tmp,
                                         strerror(e));
                free(tmp);
                return -1;
            }
            if (!dir_is_directory(tmp)) {
                if (err && cap) snprintf(err, cap, "%s exists and is not a directory", tmp);
                free(tmp);
                return -1;
            }
        }
        *p = saved;
        if (saved == 0) break;
    }
    free(tmp);
    return 0;
}

// ---- stream sockets -------------------------------------------------------
#if defined(_WIN32)
static int socket_ensure_init(char *err, size_t cap) {
    static LONG state = 0; // 0 = not started, 1 = ready, -1 = failed
    LONG cur = InterlockedCompareExchange(&state, 0, 0);
    if (cur == 1) return 0;
    if (cur == -1) {
        if (err && cap) snprintf(err, cap, "Winsock initialization failed");
        return -1;
    }
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        InterlockedExchange(&state, -1);
        if (err && cap) snprintf(err, cap, "WSAStartup failed");
        return -1;
    }
    InterlockedExchange(&state, 1);
    return 0;
}

static void socket_set_err(char *err, size_t cap, const char *what) {
    if (err && cap)
        snprintf(err, cap, "%s failed: %lu", what,
                 (unsigned long)WSAGetLastError());
}

int kl_socket_tcp_connect(KlSocket *out, const char *host, int port,
                          int timeout_ms, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!out || !host || !*host || port <= 0 || port > 65535) {
        if (err && cap) snprintf(err, cap, "%s", "invalid connect arguments");
        return -1;
    }
    *out = KL_SOCKET_INVALID;
    if (socket_ensure_init(err, cap)) return -1;
    char portstr[16];
    snprintf(portstr, sizeof portstr, "%d", port);
    struct addrinfo hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = NULL;
    int gai = getaddrinfo(host, portstr, &hints, &res);
    if (gai != 0) {
        if (err && cap)
            snprintf(err, cap, "resolve %s: %s", host, gai_strerrorA(gai));
        return -1;
    }
    unsigned long long start = GetTickCount64();
    int last_err = 0;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        SOCKET s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == INVALID_SOCKET) {
            last_err = WSAGetLastError();
            continue;
        }
        win_socket_noinherit(s);
        u_long nonblock = 1;
        ioctlsocket(s, FIONBIO, &nonblock);
        int rc = connect(s, ai->ai_addr, (int)ai->ai_addrlen);
        int ce = rc == 0 ? 0 : WSAGetLastError();
        if (rc != 0 && (ce == WSAEWOULDBLOCK || ce == WSAEINPROGRESS ||
                        ce == WSAEINTR)) {
            unsigned long long elapsed = GetTickCount64() - start;
            if (timeout_ms <= 0 || elapsed >= (unsigned long long)timeout_ms) {
                ce = WSAETIMEDOUT;
            } else {
                unsigned long long remain = (unsigned long long)timeout_ms - elapsed;
                fd_set wfds;
                FD_ZERO(&wfds);
                FD_SET(s, &wfds);
                struct timeval tv;
                tv.tv_sec = (long)(remain / 1000);
                tv.tv_usec = (long)((remain % 1000) * 1000);
                int sel = select(0, NULL, &wfds, NULL, &tv);
                if (sel > 0 && FD_ISSET(s, &wfds)) {
                    int soerr = 0;
                    int slen = (int)sizeof soerr;
                    if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&soerr,
                                   &slen) == 0 && soerr == 0)
                        ce = 0;
                    else
                        ce = soerr ? soerr : WSAGetLastError();
                } else if (sel == 0) {
                    ce = WSAETIMEDOUT;
                } else {
                    ce = WSAGetLastError();
                }
            }
        }
        if (ce == 0) {
            nonblock = 0;
            ioctlsocket(s, FIONBIO, &nonblock);
            *out = (KlSocket)s;
            freeaddrinfo(res);
            return 0;
        }
        last_err = ce;
        closesocket(s);
        if (timeout_ms > 0 &&
            GetTickCount64() - start >= (unsigned long long)timeout_ms)
            break;
    }
    freeaddrinfo(res);
    if (err && cap)
        snprintf(err, cap, "connect %s:%d failed: %d", host, port, last_err);
    return -1;
}

int kl_socket_tcp_listen(KlSocket *out, const char *host, int port,
                         int backlog, int *bound_port, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (bound_port) *bound_port = 0;
    if (!out || !host || !host[0] || port < 0 || port > 65535) {
        if (err && cap) snprintf(err, cap, "%s", "invalid listen arguments");
        return -1;
    }
    *out = KL_SOCKET_INVALID;
    if (socket_ensure_init(err, cap)) return -1;
    char portstr[16];
    snprintf(portstr, sizeof portstr, "%d", port);
    struct addrinfo hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    struct addrinfo *res = NULL;
    int gai = getaddrinfo(host, portstr, &hints, &res);
    if (gai != 0) {
        if (err && cap)
            snprintf(err, cap, "resolve %s: %s", host, gai_strerrorA(gai));
        return -1;
    }
    int last_err = 0;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        SOCKET s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == INVALID_SOCKET) {
            last_err = WSAGetLastError();
            continue;
        }
        win_socket_noinherit(s);
        int one = 1;
#ifdef SO_EXCLUSIVEADDRUSE
        setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                   (const char *)&one, sizeof one);
#else
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&one,
                   sizeof one);
#endif
        if (bind(s, ai->ai_addr, (int)ai->ai_addrlen) != 0 ||
            listen(s, backlog > 0 ? backlog : 16) != 0) {
            last_err = WSAGetLastError();
            closesocket(s);
            continue;
        }
        if (bound_port) {
            struct sockaddr_storage ss;
            int slen = (int)sizeof ss;
            memset(&ss, 0, sizeof ss);
            if (getsockname(s, (struct sockaddr *)&ss, &slen) == 0) {
                if (ss.ss_family == AF_INET)
                    *bound_port = ntohs(((struct sockaddr_in *)&ss)->sin_port);
                else if (ss.ss_family == AF_INET6)
                    *bound_port = ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
            }
        }
        freeaddrinfo(res);
        *out = (KlSocket)s;
        return 0;
    }
    freeaddrinfo(res);
    if (err && cap)
        snprintf(err, cap, "listen %s:%d failed: %d", host, port, last_err);
    return -1;
}

// Local stream endpoints on Windows use loopback TCP. The path file carries
// the port assigned to the listener, so the connect/listen/accept/poll API
// keeps working above the platform seam without exposing sockets to callers.
// AF_UNIX is not used: older MinGW-w64 headers and older Windows builds do
// not provide it, and the fallback is enough for a single-user local
// transport.
#define WIN_LOCAL_TCP_TAG "KPLOCAL1 "

static int win_local_write_port(const char *path, int port) {
    char body[64];
    int n = snprintf(body, sizeof body, "%s%d\n", WIN_LOCAL_TCP_TAG, port);
    if (n <= 0 || n >= (int)sizeof body) return -1;
    win_delete_file(path);
    HANDLE h = win_create_file(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    DWORD written = 0;
    BOOL ok = WriteFile(h, body, (DWORD)n, &written, NULL);
    CloseHandle(h);
    return ok && written == (DWORD)n ? 0 : -1;
}

static int win_local_read_port(const char *path, int *port) {
    HANDLE h = win_create_file(path, GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    char buf[64];
    DWORD got = 0;
    BOOL ok = ReadFile(h, buf, (DWORD)(sizeof buf - 1), &got, NULL);
    CloseHandle(h);
    if (!ok || got == 0 || got >= sizeof buf) return -1;
    buf[got] = 0;
    if (strncmp(buf, WIN_LOCAL_TCP_TAG, strlen(WIN_LOCAL_TCP_TAG)) != 0)
        return -1;
    int p = atoi(buf + strlen(WIN_LOCAL_TCP_TAG));
    if (p <= 0 || p > 65535) return -1;
    if (port) *port = p;
    return 0;
}

int kl_socket_local_connect(KlSocket *out, const char *path, int timeout_ms,
                            char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!out || !path || !*path) {
        if (err && cap) snprintf(err, cap, "%s", "invalid connect arguments");
        return -1;
    }
    *out = KL_SOCKET_INVALID;
    if (socket_ensure_init(err, cap)) return -1;
    unsigned long long start = GetTickCount64();
    int last_err = 0;
    for (;;) {
        int port = 0;
        if (win_local_read_port(path, &port) == 0) {
            KlSocket ts = KL_SOCKET_INVALID;
            char terr[160] = "";
            if (kl_socket_tcp_connect(&ts, "127.0.0.1", port, 500,
                                      terr, sizeof terr) == 0) {
                *out = ts;
                return 0;
            }
            last_err = (int)WSAECONNREFUSED;
        } else {
            last_err = 0;
        }
        unsigned long long elapsed = GetTickCount64() - start;
        if (timeout_ms <= 0 || elapsed >= (unsigned long long)timeout_ms) {
            if (err && cap)
                snprintf(err, cap, "connect %s failed: %s", path,
                         last_err ? "connection refused" : "no listener");
            return -1;
        }
        Sleep(20);
    }
}

int kl_socket_local_dgram_send(const char *path, const void *data, size_t n,
                               char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!path || !*path || (!data && n)) {
        if (err && cap) snprintf(err, cap, "%s", "invalid datagram arguments");
        return -1;
    }
    if (err && cap)
        snprintf(err, cap, "%s", "local datagram sockets are unavailable");
    return -1;
}

int kl_socket_local_listen(KlSocket *out, const char *path, int backlog,
                           char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!out || !path || !*path) {
        if (err && cap) snprintf(err, cap, "%s", "invalid listen arguments");
        return -1;
    }
    *out = KL_SOCKET_INVALID;
    if (socket_ensure_init(err, cap)) return -1;
    win_delete_file(path);
    KlSocket ls = KL_SOCKET_INVALID;
    int port = 0;
    char terr[160] = "";
    if (kl_socket_tcp_listen(&ls, "127.0.0.1", 0, backlog > 0 ? backlog : 16,
                             &port, terr, sizeof terr) != 0 ||
        port <= 0) {
        if (err && cap)
            snprintf(err, cap, "local socket listen %s failed: %s", path,
                     terr[0] ? terr : "cannot allocate a port");
        kl_socket_close(ls);
        return -1;
    }
    if (win_local_write_port(path, port) != 0) {
        kl_socket_close(ls);
        if (err && cap)
            snprintf(err, cap, "cannot create local socket path: %s", path);
        return -1;
    }
    *out = ls;
    return 0;
}

int kl_socket_accept(KlSocket listener, KlSocket *out, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!out || listener == KL_SOCKET_INVALID) {
        if (err && cap) snprintf(err, cap, "%s", "invalid accept arguments");
        return -1;
    }
    *out = KL_SOCKET_INVALID;
    for (;;) {
        SOCKET s = accept((SOCKET)listener, NULL, NULL);
        if (s != INVALID_SOCKET) {
            win_socket_noinherit(s);
            *out = (KlSocket)s;
            return 0;
        }
        if (WSAGetLastError() == WSAEINTR) continue;
        socket_set_err(err, cap, "accept");
        return -1;
    }
}

int kl_socket_poll(KlSocketPoll *items, int n, int timeout_ms,
                   char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!items || n < 0) {
        if (err && cap) snprintf(err, cap, "%s", "invalid poll arguments");
        return -1;
    }
    if (n == 0) return 0;
    WSAPOLLFD *pf = calloc((size_t)n, sizeof *pf);
    if (!pf) {
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
    for (int i = 0; i < n; i++) {
        pf[i].fd = (SOCKET)items[i].sock;
        pf[i].events = 0;
        if (items[i].events & KL_SOCKET_POLL_READ) pf[i].events |= POLLRDNORM;
        if (items[i].events & KL_SOCKET_POLL_WRITE) pf[i].events |= POLLWRNORM;
        items[i].revents = 0;
    }
    int rc;
    for (;;) {
        rc = WSAPoll(pf, (ULONG)n, timeout_ms);
        if (rc >= 0) break;
        if (WSAGetLastError() == WSAEINTR) continue;
        socket_set_err(err, cap, "WSAPoll");
        free(pf);
        return -1;
    }
    if (rc > 0) {
        for (int i = 0; i < n; i++) {
            if (pf[i].revents & (POLLRDNORM | POLLIN))
                items[i].revents |= KL_SOCKET_POLL_READ;
            if (pf[i].revents & (POLLWRNORM | POLLOUT))
                items[i].revents |= KL_SOCKET_POLL_WRITE;
            if (pf[i].revents & POLLHUP)
                items[i].revents |= KL_SOCKET_POLL_HUP;
            if (pf[i].revents & (POLLERR | POLLNVAL))
                items[i].revents |= KL_SOCKET_POLL_ERR;
        }
    }
    free(pf);
    return rc;
}

long kl_socket_read(KlSocket s, void *buf, size_t n, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (s == KL_SOCKET_INVALID || (!buf && n)) {
        if (err && cap) snprintf(err, cap, "%s", "invalid socket read arguments");
        return -1;
    }
    if (n == 0) return 0;
    if (n > (size_t)INT_MAX) n = (size_t)INT_MAX;
    for (;;) {
        int r = recv((SOCKET)s, (char *)buf, (int)n, 0);
        if (r > 0) return (long)r;
        if (r == 0) return 0;
        int e = WSAGetLastError();
        if (e == WSAEINTR) continue;
        if (err && cap) snprintf(err, cap, "socket read failed: %d", e);
        return -1;
    }
}

long kl_socket_write(KlSocket s, const void *buf, size_t n, char *err,
                     size_t cap) {
    if (err && cap) err[0] = 0;
    if (s == KL_SOCKET_INVALID || (!buf && n)) {
        if (err && cap) snprintf(err, cap, "%s", "invalid socket write arguments");
        return -1;
    }
    if (n == 0) return 0;
    if (n > (size_t)INT_MAX) n = (size_t)INT_MAX;
    for (;;) {
        int r = send((SOCKET)s, (const char *)buf, (int)n, 0);
        if (r > 0) return (long)r;
        if (r == 0) {
            if (err && cap) snprintf(err, cap, "%s", "socket write returned zero");
            return -1;
        }
        int e = WSAGetLastError();
        if (e == WSAEINTR) continue;
        if (err && cap) snprintf(err, cap, "socket write failed: %d", e);
        return -1;
    }
}

int kl_socket_shutdown(KlSocket s) {
    if (s == KL_SOCKET_INVALID) return -1;
    return shutdown((SOCKET)s, SD_BOTH) == 0 ? 0 : -1;
}

int kl_socket_shutdown_write(KlSocket s) {
    if (s == KL_SOCKET_INVALID) return -1;
    return shutdown((SOCKET)s, SD_SEND) == 0 ? 0 : -1;
}

long kl_socket_drain(KlSocket s, size_t max_bytes) {
    if (s == KL_SOCKET_INVALID) return -1;
    char tmp[512];
    size_t total = 0;
    while (total < max_bytes) {
        u_long avail = 0;
        if (ioctlsocket((SOCKET)s, FIONREAD, &avail) != 0) return -1;
        if (!avail) break;
        size_t want = max_bytes - total;
        if (want > sizeof tmp) want = sizeof tmp;
        if (want > avail) want = avail;
        int r = recv((SOCKET)s, tmp, (int)want, 0);
        if (r > 0) { total += (size_t)r; continue; }
        if (r == 0) break;
        int e = WSAGetLastError();
        if (e == WSAEINTR) continue;
        if (e == WSAEWOULDBLOCK) break;
        return -1;
    }
    return (long)total;
}

int kl_socket_peer_closed(KlSocket s, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (s == KL_SOCKET_INVALID) {
        if (err && cap) snprintf(err, cap, "%s", "invalid socket endpoint");
        return -1;
    }
    for (;;) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET((SOCKET)s, &rfds);
        struct timeval tv = { 0, 0 };
        int sel = select(0, &rfds, NULL, NULL, &tv);
        if (sel < 0) {
            int e = WSAGetLastError();
            if (e == WSAEINTR) continue;
            if (err && cap) snprintf(err, cap, "socket peek select failed: %d", e);
            return -1;
        }
        if (sel == 0) return 0;
        char c = 0;
        int r = recv((SOCKET)s, &c, 1, MSG_PEEK);
        if (r > 0) return 0;
        if (r == 0) return 1;
        int e = WSAGetLastError();
        if (e == WSAEINTR) continue;
        if (e == WSAEWOULDBLOCK) return 0;
        if (err && cap) snprintf(err, cap, "socket peek failed: %d", e);
        return -1;
    }
}

int kl_socket_set_timeouts(KlSocket s, int recv_ms, int send_ms,
                           char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (s == KL_SOCKET_INVALID) {
        if (err && cap) snprintf(err, cap, "%s", "invalid socket endpoint");
        return -1;
    }
    DWORD rv = recv_ms > 0 ? (DWORD)recv_ms : 0;
    DWORD sv = send_ms > 0 ? (DWORD)send_ms : 0;
    if (setsockopt((SOCKET)s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&rv,
                   sizeof rv) != 0 ||
        setsockopt((SOCKET)s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&sv,
                   sizeof sv) != 0) {
        if (err && cap) snprintf(err, cap, "socket timeout failed: %d",
                                 WSAGetLastError());
        return -1;
    }
    return 0;
}

int kl_socket_set_timeout(KlSocket s, int timeout_ms, char *err, size_t cap) {
    return kl_socket_set_timeouts(s, timeout_ms, timeout_ms, err, cap);
}

void kl_socket_close(KlSocket s) {
    if (s != KL_SOCKET_INVALID) closesocket((SOCKET)s);
}
#else
int kl_socket_tcp_connect(KlSocket *out, const char *host, int port,
                          int timeout_ms, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!out || !host || !*host || port <= 0 || port > 65535) {
        if (err && cap) snprintf(err, cap, "%s", "invalid connect arguments");
        return -1;
    }
    *out = KL_SOCKET_INVALID;
    char portstr[16];
    snprintf(portstr, sizeof portstr, "%d", port);
    struct addrinfo hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = NULL;
    int gai = getaddrinfo(host, portstr, &hints, &res);
    if (gai != 0) {
        if (err && cap)
            snprintf(err, cap, "resolve %s: %s", host, gai_strerror(gai));
        return -1;
    }
    long long start = platform_mono_ms();
    int last_err = 0;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            last_err = errno;
            continue;
        }
        if (fd_set_cloexec(fd) != 0) {
            last_err = errno;
            close(fd);
            continue;
        }
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags >= 0) (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        int rc;
        do {
            rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
        } while (rc < 0 && errno == EINTR);
        int ce = rc == 0 ? 0 : errno;
        if (rc != 0 && (ce == EINPROGRESS || ce == EINTR)) {
            long long elapsed = platform_mono_ms() - start;
            if (timeout_ms <= 0 || elapsed >= timeout_ms) {
                ce = ETIMEDOUT;
            } else {
                long long remain = timeout_ms - elapsed;
                struct pollfd pf = { .fd = fd, .events = POLLOUT };
                int pr;
                do {
                    pr = poll(&pf, 1, remain > INT_MAX ? INT_MAX : (int)remain);
                } while (pr < 0 && errno == EINTR);
                if (pr > 0) {
                    int soerr = 0;
                    socklen_t slen = sizeof soerr;
                    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &slen) == 0 &&
                        soerr == 0)
                        ce = 0;
                    else
                        ce = soerr ? soerr : errno;
                } else if (pr == 0) {
                    ce = ETIMEDOUT;
                } else {
                    ce = errno;
                }
            }
        }
        if (ce == 0) {
            if (flags >= 0) (void)fcntl(fd, F_SETFL, flags);
            *out = (KlSocket)fd;
            freeaddrinfo(res);
            return 0;
        }
        last_err = ce;
        close(fd);
        if (timeout_ms > 0 && platform_mono_ms() - start >= timeout_ms)
            break;
    }
    freeaddrinfo(res);
    if (err && cap)
        snprintf(err, cap, "connect %s:%d: %s", host, port,
                 strerror(last_err ? last_err : ECONNREFUSED));
    return -1;
}

int kl_socket_tcp_listen(KlSocket *out, const char *host, int port,
                         int backlog, int *bound_port, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (bound_port) *bound_port = 0;
    if (!out || !host || !host[0] || port < 0 || port > 65535) {
        if (err && cap) snprintf(err, cap, "%s", "invalid listen arguments");
        return -1;
    }
    *out = KL_SOCKET_INVALID;
    char portstr[16];
    snprintf(portstr, sizeof portstr, "%d", port);
    struct addrinfo hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    struct addrinfo *res = NULL;
    int gai = getaddrinfo(host, portstr, &hints, &res);
    if (gai != 0) {
        if (err && cap)
            snprintf(err, cap, "resolve %s: %s", host, gai_strerror(gai));
        return -1;
    }
    int last_err = 0;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            last_err = errno;
            continue;
        }
        if (fd_set_cloexec(fd) != 0) {
            last_err = errno;
            close(fd);
            continue;
        }
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (bind(fd, ai->ai_addr, ai->ai_addrlen) != 0 ||
            listen(fd, backlog > 0 ? backlog : 16) != 0) {
            last_err = errno;
            close(fd);
            continue;
        }
        if (bound_port) {
            struct sockaddr_storage ss;
            socklen_t slen = sizeof ss;
            memset(&ss, 0, sizeof ss);
            if (getsockname(fd, (struct sockaddr *)&ss, &slen) == 0) {
                if (ss.ss_family == AF_INET)
                    *bound_port = ntohs(((struct sockaddr_in *)&ss)->sin_port);
                else if (ss.ss_family == AF_INET6)
                    *bound_port = ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
            }
        }
        freeaddrinfo(res);
        *out = (KlSocket)fd;
        return 0;
    }
    freeaddrinfo(res);
    if (err && cap)
        snprintf(err, cap, "listen %s:%d: %s", host, port,
                 strerror(last_err ? last_err : EADDRINUSE));
    return -1;
}

int kl_socket_local_connect(KlSocket *out, const char *path, int timeout_ms,
                            char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!out || !path || !*path) {
        if (err && cap) snprintf(err, cap, "%s", "invalid connect arguments");
        return -1;
    }
    *out = KL_SOCKET_INVALID;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof sa.sun_path) {
        if (err && cap) snprintf(err, cap, "socket path too long: %s", path);
        return -1;
    }
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", path);
    long long start = platform_mono_ms();
    for (;;) {
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) {
            if (err && cap) snprintf(err, cap, "socket failed: %s",
                                     strerror(errno));
            return -1;
        }
        if (fd_set_cloexec(fd) != 0) {
            int e = errno;
            close(fd);
            if (err && cap) snprintf(err, cap, "socket failed: %s",
                                     strerror(e));
            return -1;
        }
        if (connect(fd, (struct sockaddr *)&sa, sizeof sa) == 0) {
            *out = (KlSocket)fd;
            return 0;
        }
        int e = errno;
        close(fd);
        long long elapsed = platform_mono_ms() - start;
        if (timeout_ms <= 0 || elapsed >= timeout_ms) {
            if (err && cap)
                snprintf(err, cap, "connect %s: %s", path, strerror(e));
            return -1;
        }
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 20 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
}

int kl_socket_pair_local(KlSocket out[2], char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!out) {
        if (err && cap) snprintf(err, cap, "%s", "invalid socket pair arguments");
        return -1;
    }
    out[0] = out[1] = KL_SOCKET_INVALID;
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        if (err && cap) snprintf(err, cap, "socketpair failed: %s",
                                 strerror(errno));
        return -1;
    }
    for (int i = 0; i < 2; i++) {
        if (fd_set_cloexec(sv[i]) != 0) {
            int e = errno;
            if (i == 1) close(sv[1]);
            close(sv[0]);
            if (err && cap) snprintf(err, cap, "socketpair failed: %s",
                                     strerror(e));
            return -1;
        }
        out[i] = (KlSocket)sv[i];
    }
    return 0;
}

int kl_socket_local_dgram_send(const char *path, const void *data, size_t n,
                               char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!path || !*path || (!data && n)) {
        if (err && cap) snprintf(err, cap, "%s", "invalid datagram arguments");
        return -1;
    }
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    size_t len = strlen(path);
    socklen_t alen;
    if (path[0] == '@') {
        if (len > sizeof sa.sun_path) {
            if (err && cap) snprintf(err, cap, "%s", "socket path too long");
            return -1;
        }
        sa.sun_path[0] = '\0';
        memcpy(sa.sun_path + 1, path + 1, len - 1);
        alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + len);
    } else {
        if (len >= sizeof sa.sun_path) {
            if (err && cap) snprintf(err, cap, "%s", "socket path too long");
            return -1;
        }
        memcpy(sa.sun_path, path, len + 1);
        alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + len + 1);
    }
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) {
        if (err && cap) snprintf(err, cap, "socket failed: %s",
                                 strerror(errno));
        return -1;
    }
    if (fd_set_cloexec(fd) != 0) {
        int e = errno;
        close(fd);
        if (err && cap) snprintf(err, cap, "socket failed: %s", strerror(e));
        return -1;
    }
    ssize_t sent;
    do {
        sent = sendto(fd, data, n, MSG_NOSIGNAL, (struct sockaddr *)&sa, alen);
    } while (sent < 0 && errno == EINTR);
    int e = errno;
    close(fd);
    if (sent < 0) {
        if (err && cap) snprintf(err, cap, "sendto %s: %s", path, strerror(e));
        return -1;
    }
    return 0;
}

int kl_socket_local_listen(KlSocket *out, const char *path, int backlog,
                           char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!out || !path || !*path) {
        if (err && cap) snprintf(err, cap, "%s", "invalid listen arguments");
        return -1;
    }
    *out = KL_SOCKET_INVALID;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof sa.sun_path) {
        if (err && cap) snprintf(err, cap, "socket path too long: %s", path);
        return -1;
    }
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", path);
    unlink(path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        if (err && cap) snprintf(err, cap, "socket failed: %s", strerror(errno));
        return -1;
    }
    if (fd_set_cloexec(fd) != 0) {
        int e = errno;
        close(fd);
        if (err && cap) snprintf(err, cap, "socket failed: %s", strerror(e));
        return -1;
    }
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) != 0 ||
        listen(fd, backlog > 0 ? backlog : 16) != 0) {
        int e = errno;
        close(fd);
        unlink(path);
        if (err && cap) snprintf(err, cap, "bind %s: %s", path, strerror(e));
        return -1;
    }
    (void)chmod(path, 0600);
    *out = (KlSocket)fd;
    return 0;
}

int kl_socket_accept(KlSocket listener, KlSocket *out, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!out || listener == KL_SOCKET_INVALID) {
        if (err && cap) snprintf(err, cap, "%s", "invalid accept arguments");
        return -1;
    }
    *out = KL_SOCKET_INVALID;
    for (;;) {
        int fd = accept((int)listener, NULL, NULL);
        if (fd >= 0) {
            if (fd_set_cloexec(fd) != 0) {
                int e = errno;
                close(fd);
                if (err && cap)
                    snprintf(err, cap, "accept failed: %s", strerror(e));
                return -1;
            }
            *out = (KlSocket)fd;
            return 0;
        }
        if (errno == EINTR) continue;
        if (err && cap) snprintf(err, cap, "accept failed: %s", strerror(errno));
        return -1;
    }
}

int kl_socket_poll(KlSocketPoll *items, int n, int timeout_ms,
                   char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!items || n < 0) {
        if (err && cap) snprintf(err, cap, "%s", "invalid poll arguments");
        return -1;
    }
    if (n == 0) return 0;
    struct pollfd *pf = calloc((size_t)n, sizeof *pf);
    if (!pf) {
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
    for (int i = 0; i < n; i++) {
        pf[i].fd = (int)items[i].sock;
        pf[i].events = 0;
        if (items[i].events & KL_SOCKET_POLL_READ) pf[i].events |= POLLIN;
        if (items[i].events & KL_SOCKET_POLL_WRITE) pf[i].events |= POLLOUT;
        items[i].revents = 0;
    }
    int rc;
    for (;;) {
        rc = poll(pf, (nfds_t)n, timeout_ms);
        if (rc >= 0) break;
        if (errno == EINTR) continue;
        if (err && cap) snprintf(err, cap, "poll failed: %s", strerror(errno));
        free(pf);
        return -1;
    }
    if (rc > 0) {
        for (int i = 0; i < n; i++) {
            if (pf[i].revents & POLLIN)
                items[i].revents |= KL_SOCKET_POLL_READ;
            if (pf[i].revents & POLLOUT)
                items[i].revents |= KL_SOCKET_POLL_WRITE;
            if (pf[i].revents & POLLHUP)
                items[i].revents |= KL_SOCKET_POLL_HUP;
            if (pf[i].revents & (POLLERR | POLLNVAL))
                items[i].revents |= KL_SOCKET_POLL_ERR;
        }
    }
    free(pf);
    return rc;
}

long kl_socket_read(KlSocket s, void *buf, size_t n, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (s == KL_SOCKET_INVALID || (!buf && n)) {
        if (err && cap) snprintf(err, cap, "%s", "invalid socket read arguments");
        return -1;
    }
    if (n == 0) return 0;
    for (;;) {
        ssize_t r = read((int)s, buf, n);
        if (r >= 0) return (long)r;
        if (errno == EINTR) continue;
        if (err && cap) snprintf(err, cap, "socket read failed: %s",
                                 strerror(errno));
        return -1;
    }
}

long kl_socket_write(KlSocket s, const void *buf, size_t n, char *err,
                     size_t cap) {
    if (err && cap) err[0] = 0;
    if (s == KL_SOCKET_INVALID || (!buf && n)) {
        if (err && cap) snprintf(err, cap, "%s", "invalid socket write arguments");
        return -1;
    }
    if (n == 0) return 0;
    for (;;) {
        ssize_t r = send((int)s, buf, n, MSG_NOSIGNAL);
        if (r >= 0) return (long)r;
        if (errno == EINTR) continue;
        if (err && cap) snprintf(err, cap, "socket write failed: %s",
                                 strerror(errno));
        return -1;
    }
}

int kl_socket_shutdown(KlSocket s) {
    if (s == KL_SOCKET_INVALID) return -1;
    return shutdown((int)s, SHUT_RDWR) == 0 ? 0 : -1;
}

int kl_socket_shutdown_write(KlSocket s) {
    if (s == KL_SOCKET_INVALID) return -1;
    return shutdown((int)s, SHUT_WR) == 0 ? 0 : -1;
}

long kl_socket_drain(KlSocket s, size_t max_bytes) {
    if (s == KL_SOCKET_INVALID) return -1;
    char tmp[512];
    size_t total = 0;
    while (total < max_bytes) {
        size_t want = max_bytes - total;
        if (want > sizeof tmp) want = sizeof tmp;
        ssize_t r = recv((int)s, tmp, want, MSG_DONTWAIT);
        if (r > 0) { total += (size_t)r; continue; }
        if (r == 0) break;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        return -1;
    }
    return (long)total;
}

int kl_socket_peer_closed(KlSocket s, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (s == KL_SOCKET_INVALID) {
        if (err && cap) snprintf(err, cap, "%s", "invalid socket endpoint");
        return -1;
    }
    for (;;) {
        char c = 0;
        ssize_t r = recv((int)s, &c, 1, MSG_PEEK | MSG_DONTWAIT);
        if (r > 0) return 0;
        if (r == 0) return 1;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
        if (err && cap) snprintf(err, cap, "socket peek failed: %s",
                                 strerror(errno));
        return -1;
    }
}

int kl_socket_set_timeouts(KlSocket s, int recv_ms, int send_ms,
                           char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (s == KL_SOCKET_INVALID) {
        if (err && cap) snprintf(err, cap, "%s", "invalid socket endpoint");
        return -1;
    }
    struct timeval rv, sv;
    rv.tv_sec = recv_ms > 0 ? recv_ms / 1000 : 0;
    rv.tv_usec = recv_ms > 0 ? (recv_ms % 1000) * 1000 : 0;
    sv.tv_sec = send_ms > 0 ? send_ms / 1000 : 0;
    sv.tv_usec = send_ms > 0 ? (send_ms % 1000) * 1000 : 0;
    if (setsockopt((int)s, SOL_SOCKET, SO_RCVTIMEO, &rv, sizeof rv) != 0 ||
        setsockopt((int)s, SOL_SOCKET, SO_SNDTIMEO, &sv, sizeof sv) != 0) {
        if (err && cap) snprintf(err, cap, "socket timeout failed: %s",
                                 strerror(errno));
        return -1;
    }
    return 0;
}

int kl_socket_set_timeout(KlSocket s, int timeout_ms, char *err, size_t cap) {
    return kl_socket_set_timeouts(s, timeout_ms, timeout_ms, err, cap);
}

void kl_socket_close(KlSocket s) {
    if (s != KL_SOCKET_INVALID) close((int)s);
}
#endif

void kl_signal_ignore_pipe(void) {
#if !defined(_WIN32) && defined(SIGPIPE)
    signal(SIGPIPE, SIG_IGN);
#endif
}

int kl_signal_set_stop(void (*handler)(int)) {
    if (!handler) return -1;
    if (signal(SIGINT, handler) == SIG_ERR) return -1;
#ifdef SIGTERM
    if (signal(SIGTERM, handler) == SIG_ERR) return -1;
#endif
    return 0;
}

int kl_signal_set_winch(void (*handler)(int)) {
    if (!handler) return -1;
#if defined(SIGWINCH)
    return signal(SIGWINCH, handler) == SIG_ERR ? -1 : 0;
#else
    return -1;
#endif
}

// ---- terminal / stdio -----------------------------------------------------
#if defined(_WIN32)
static DWORD g_term_saved_mode;
static int g_term_saved_valid;
#else
static struct termios g_term_saved;
static int g_term_saved_valid;
#endif

int kl_term_is_tty(int which) {
    int fd = which == KL_STDIO_IN ? 0 : (which == KL_STDIO_ERR ? 2 : 1);
#if defined(_WIN32)
    return _isatty(fd) ? 1 : 0;
#else
    return isatty(fd == 0 ? STDIN_FILENO : (fd == 2 ? STDERR_FILENO : STDOUT_FILENO)) ? 1 : 0;
#endif
}

int kl_term_raw_enter(char *err, size_t cap) {
    if (err && cap) err[0] = 0;
#if defined(_WIN32)
    if (!kl_term_is_tty(KL_STDIO_IN) || !kl_term_is_tty(KL_STDIO_OUT)) return 0;
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    if (h == INVALID_HANDLE_VALUE || !GetConsoleMode(h, &g_term_saved_mode)) {
        if (err && cap) snprintf(err, cap, "%s", "cannot read console mode");
        return 0;
    }
    DWORD mode = g_term_saved_mode & ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT);
    if (!SetConsoleMode(h, mode)) {
        if (err && cap) snprintf(err, cap, "cannot set console mode: %lu",
                                 (unsigned long)GetLastError());
        return 0;
    }
    g_term_saved_valid = 1;
    return 1;
#else
    if (!kl_term_is_tty(KL_STDIO_IN) || !kl_term_is_tty(KL_STDIO_OUT)) return 0;
    if (tcgetattr(STDIN_FILENO, &g_term_saved) < 0) {
        if (err && cap) snprintf(err, cap, "tcgetattr failed: %s", strerror(errno));
        return 0;
    }
    struct termios t = g_term_saved;
    t.c_lflag &= ~(ICANON | ECHO | IEXTEN);
    t.c_iflag &= ~(IXON | ICRNL);
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &t) < 0) {
        if (err && cap) snprintf(err, cap, "tcsetattr failed: %s", strerror(errno));
        return 0;
    }
    g_term_saved_valid = 1;
    return 1;
#endif
}

void kl_term_raw_leave(void) {
    if (!g_term_saved_valid) return;
#if defined(_WIN32)
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    if (h != INVALID_HANDLE_VALUE) SetConsoleMode(h, g_term_saved_mode);
#else
    tcsetattr(STDIN_FILENO, TCSANOW, &g_term_saved);
#endif
    g_term_saved_valid = 0;
}

int kl_term_size(int *cols, int *rows) {
    if (cols) *cols = 0;
    if (rows) *rows = 0;
#if defined(_WIN32)
    CONSOLE_SCREEN_BUFFER_INFO info;
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h == INVALID_HANDLE_VALUE || !GetConsoleScreenBufferInfo(h, &info))
        return -1;
    if (cols) *cols = info.srWindow.Right - info.srWindow.Left + 1;
    if (rows) *rows = info.srWindow.Bottom - info.srWindow.Top + 1;
    return 0;
#else
    struct winsize ws;
    memset(&ws, 0, sizeof ws);
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0) return -1;
    if (cols) *cols = ws.ws_col;
    if (rows) *rows = ws.ws_row;
    return 0;
#endif
}

int kl_stdin_poll(int timeout_ms) {
#if defined(_WIN32)
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    if (h == INVALID_HANDLE_VALUE) return -1;
    if (!kl_term_is_tty(KL_STDIO_IN)) {
        DWORD avail = 0;
        if (!PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL)) return -1;
        if (avail > 0) return 1;
        if (timeout_ms <= 0) return 0;
        unsigned long long start = GetTickCount64();
        while ((unsigned long long)timeout_ms > GetTickCount64() - start) {
            Sleep(10);
            if (!PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL)) return -1;
            if (avail > 0) return 1;
        }
        return 0;
    }
    DWORD ms = timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms;
    DWORD w = WaitForSingleObject(h, ms);
    if (w == WAIT_OBJECT_0) return 1;
    if (w == WAIT_TIMEOUT) return 0;
    return -1;
#else
    struct pollfd p = { STDIN_FILENO, POLLIN, 0 };
    int pr = poll(&p, 1, timeout_ms);
    if (pr < 0) return errno == EINTR ? -2 : -1;
    if (pr == 0) return 0;
    return 1;
#endif
}

long kl_stdin_read(void *buf, size_t n, int *interrupted) {
    if (interrupted) *interrupted = 0;
    if (!buf && n) return -1;
#if defined(_WIN32)
    unsigned int chunk = n > 0x7fffffffu ? 0x7fffffffu : (unsigned int)n;
    int r = _read(0, buf, chunk);
    if (r < 0) {
        if (interrupted && errno == EINTR) *interrupted = 1;
        return -1;
    }
    return (long)r;
#else
    for (;;) {
        ssize_t r = read(STDIN_FILENO, buf, n);
        if (r < 0 && errno == EINTR) {
            if (interrupted) *interrupted = 1;
            return -1;
        }
        return (long)r;
    }
#endif
}

long kl_stdout_write(const void *buf, size_t n) {
    if (!buf && n) return -1;
    const unsigned char *p = buf;
    size_t off = 0;
    while (off < n) {
#if defined(_WIN32)
        size_t chunk = n - off > 0x7fffffffu ? 0x7fffffffu : n - off;
        int w = _write(1, p + off, (unsigned int)chunk);
#else
        ssize_t w = write(STDOUT_FILENO, p + off, n - off);
#endif
        if (w < 0) {
#if !defined(_WIN32)
            if (errno == EINTR) continue;
#endif
            return -1;
        }
        if (w == 0) return -1;
        off += (size_t)w;
    }
    return (long)off;
}

// ---- network addresses ----------------------------------------------------

int kl_ip_parse(const char *text, int *family, unsigned char out[16]) {
    if (!text || !*text || !out) return -1;
    unsigned char tmp[16];
#if defined(_WIN32)
    if (socket_ensure_init(NULL, 0)) return -1;
    if (InetPtonA(AF_INET, text, tmp) == 1) {
        if (family) *family = KL_ADDR_IPV4;
        memcpy(out, tmp, 4);
        return 0;
    }
    if (InetPtonA(AF_INET6, text, tmp) == 1) {
        if (family) *family = KL_ADDR_IPV6;
        memcpy(out, tmp, 16);
        return 0;
    }
#else
    if (inet_pton(AF_INET, text, tmp) == 1) {
        if (family) *family = KL_ADDR_IPV4;
        memcpy(out, tmp, 4);
        return 0;
    }
    if (inet_pton(AF_INET6, text, tmp) == 1) {
        if (family) *family = KL_ADDR_IPV6;
        memcpy(out, tmp, 16);
        return 0;
    }
#endif
    return -1;
}

int kl_ip_format(int family, const void *bytes, char *out, size_t cap) {
    if (!bytes || !out || cap < 2) return -1;
#if defined(_WIN32)
    if (socket_ensure_init(NULL, 0)) return -1;
    if (family == KL_ADDR_IPV4)
        return InetNtopA(AF_INET, (PVOID)bytes, out, (DWORD)cap) ? 0 : -1;
    if (family == KL_ADDR_IPV6)
        return InetNtopA(AF_INET6, (PVOID)bytes, out, (DWORD)cap) ? 0 : -1;
#else
    if (family == KL_ADDR_IPV4)
        return inet_ntop(AF_INET, bytes, out, (socklen_t)cap) ? 0 : -1;
    if (family == KL_ADDR_IPV6)
        return inet_ntop(AF_INET6, bytes, out, (socklen_t)cap) ? 0 : -1;
#endif
    return -1;
}

int kl_host_resolve(const char *host, KlHostAddr *out, int max, int *count,
                    char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!host || !*host || !out || max <= 0 || !count) {
        if (err && cap) snprintf(err, cap, "%s", "invalid resolve arguments");
        return -1;
    }
    *count = 0;
#if defined(_WIN32)
    if (socket_ensure_init(err, cap)) return -1;
#endif
    struct addrinfo hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = NULL;
    int gai = getaddrinfo(host, NULL, &hints, &res);
    if (gai != 0) {
        if (err && cap)
#if defined(_WIN32)
            snprintf(err, cap, "resolve %s failed: %s", host, gai_strerrorA(gai));
#else
            snprintf(err, cap, "resolve %s failed: %s", host, gai_strerror(gai));
#endif
        return -1;
    }
    int n = 0;
    for (struct addrinfo *ai = res; ai && n < max; ai = ai->ai_next) {
        if (ai->ai_family == AF_INET &&
            ai->ai_addrlen >= sizeof(struct sockaddr_in)) {
            const struct sockaddr_in *sin = (const struct sockaddr_in *)ai->ai_addr;
            out[n].family = KL_ADDR_IPV4;
            memset(out[n].bytes, 0, sizeof out[n].bytes);
            memcpy(out[n].bytes, &sin->sin_addr, 4);
            n++;
        } else if (ai->ai_family == AF_INET6 &&
                   ai->ai_addrlen >= sizeof(struct sockaddr_in6)) {
            const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)ai->ai_addr;
            out[n].family = KL_ADDR_IPV6;
            memcpy(out[n].bytes, &sin6->sin6_addr, 16);
            n++;
        }
    }
    freeaddrinfo(res);
    *count = n;
    if (n == 0) {
        if (err && cap) snprintf(err, cap, "resolve %s: no addresses", host);
        return -1;
    }
    return 0;
}



// ---- threads --------------------------------------------------------------
#if defined(_WIN32)
struct KlThread {
    HANDLE handle;
    int joined;
};

typedef struct {
    KlThreadFn fn;
    void *arg;
} PlatformThreadStart;

static DWORD WINAPI platform_thread_entry(LPVOID p) {
    PlatformThreadStart *st = (PlatformThreadStart *)p;
    KlThreadFn fn = st->fn;
    void *arg = st->arg;
    free(st);
    fn(arg);
    return 0;
}

KlThread *kl_thread_start(KlThreadFn fn, void *arg, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!fn) {
        if (err && cap) snprintf(err, cap, "%s", "thread function is NULL");
        return NULL;
    }
    KlThread *t = calloc(1, sizeof *t);
    PlatformThreadStart *st = malloc(sizeof *st);
    if (!t || !st) {
        free(t);
        free(st);
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return NULL;
    }
    st->fn = fn;
    st->arg = arg;
    t->handle = CreateThread(NULL, 0, platform_thread_entry, st, 0, NULL);
    if (!t->handle) {
        if (err && cap) snprintf(err, cap, "CreateThread failed: %lu",
                                 (unsigned long)GetLastError());
        free(st);
        free(t);
        return NULL;
    }
    return t;
}

int kl_thread_join(KlThread *t, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!t) {
        if (err && cap) snprintf(err, cap, "%s", "thread handle is NULL");
        return -1;
    }
    if (t->joined) return 0;
    DWORD rc = WaitForSingleObject(t->handle, INFINITE);
    if (rc != WAIT_OBJECT_0) {
        if (err && cap) snprintf(err, cap, "WaitForSingleObject failed: %lu",
                                 (unsigned long)GetLastError());
        return -1;
    }
    CloseHandle(t->handle);
    t->handle = NULL;
    t->joined = 1;
    return 0;
}

void kl_thread_detach(KlThread *t) {
    if (!t) return;
    if (!t->joined && t->handle) CloseHandle(t->handle);
    t->handle = NULL;
    t->joined = 1;
    free(t);
}

void kl_thread_free(KlThread *t) {
    if (!t) return;
    if (!t->joined) (void)kl_thread_join(t, NULL, 0);
    if (t->handle) CloseHandle(t->handle);
    free(t);
}
#else
struct KlThread {
    pthread_t tid;
    int joined;
};

KlThread *kl_thread_start(KlThreadFn fn, void *arg, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!fn) {
        if (err && cap) snprintf(err, cap, "%s", "thread function is NULL");
        return NULL;
    }
    KlThread *t = calloc(1, sizeof *t);
    if (!t) {
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return NULL;
    }
    int rc = pthread_create(&t->tid, NULL, fn, arg);
    if (rc != 0) {
        if (err && cap) snprintf(err, cap, "pthread_create failed: %s",
                                 strerror(rc));
        free(t);
        return NULL;
    }
    return t;
}

int kl_thread_join(KlThread *t, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!t) {
        if (err && cap) snprintf(err, cap, "%s", "thread handle is NULL");
        return -1;
    }
    if (t->joined) return 0;
    int rc = pthread_join(t->tid, NULL);
    if (rc != 0) {
        if (err && cap) snprintf(err, cap, "pthread_join failed: %s",
                                 strerror(rc));
        return -1;
    }
    t->joined = 1;
    return 0;
}

void kl_thread_detach(KlThread *t) {
    if (!t) return;
    if (!t->joined) (void)pthread_detach(t->tid);
    t->joined = 1;
    free(t);
}

void kl_thread_free(KlThread *t) {
    if (!t) return;
    if (!t->joined) (void)kl_thread_join(t, NULL, 0);
    free(t);
}
#endif

#if defined(_WIN32)
// Non-recursive mutexes use an SRW lock so a second trylock from the owner
// reports busy, matching the POSIX contract. The recursive variant keeps a
// critical section, which is reentrant by definition and still pairs with
// conditions through SleepConditionVariableCS.
struct KlMutex {
    int recursive;
    union {
        SRWLOCK srw;
        CRITICAL_SECTION cs;
    } u;
};
struct KlCond { CONDITION_VARIABLE cv; };

KlMutex *kl_mutex_new(void) {
    KlMutex *m = malloc(sizeof *m);
    if (!m) return NULL;
    m->recursive = 0;
    InitializeSRWLock(&m->u.srw);
    return m;
}
KlMutex *kl_mutex_new_recursive(void) {
    KlMutex *m = malloc(sizeof *m);
    if (!m) return NULL;
    m->recursive = 1;
    InitializeCriticalSection(&m->u.cs);
    return m;
}
void kl_mutex_free(KlMutex *m) {
    if (!m) return;
    if (m->recursive) DeleteCriticalSection(&m->u.cs);
    free(m);
}
void kl_mutex_lock(KlMutex *m) {
    if (!m) return;
    if (m->recursive) EnterCriticalSection(&m->u.cs);
    else AcquireSRWLockExclusive(&m->u.srw);
}
int kl_mutex_trylock(KlMutex *m) {
    if (!m) return 0;
    if (m->recursive) return TryEnterCriticalSection(&m->u.cs) ? 1 : 0;
    return TryAcquireSRWLockExclusive(&m->u.srw) ? 1 : 0;
}
void kl_mutex_unlock(KlMutex *m) {
    if (!m) return;
    if (m->recursive) LeaveCriticalSection(&m->u.cs);
    else ReleaseSRWLockExclusive(&m->u.srw);
}
KlCond *kl_cond_new(void) {
    KlCond *c = malloc(sizeof *c);
    if (!c) return NULL;
    InitializeConditionVariable(&c->cv);
    return c;
}
void kl_cond_free(KlCond *c) { free(c); }
void kl_cond_wait(KlCond *c, KlMutex *m) {
    if (!c || !m) return;
    if (m->recursive) SleepConditionVariableCS(&c->cv, &m->u.cs, INFINITE);
    else SleepConditionVariableSRW(&c->cv, &m->u.srw, INFINITE, 0);
}
int kl_cond_wait_until(KlCond *c, KlMutex *m, long long mono_deadline_ms) {
    if (!c || !m) return 0;
    DWORD ms = INFINITE;
    if (mono_deadline_ms > 0) {
        // The deadline shares kl_platform_mono_ms()'s clock (QPC on Windows).
        long long now = kl_platform_mono_ms();
        long long d = mono_deadline_ms - now;
        if (d <= 0) ms = 0;
        else ms = d > 0x7fffffffLL ? 0x7fffffffUL : (DWORD)d;
    }
    BOOL ok = m->recursive
        ? SleepConditionVariableCS(&c->cv, &m->u.cs, ms)
        : SleepConditionVariableSRW(&c->cv, &m->u.srw, ms, 0);
    return ok ? 1 : 0;
}
void kl_cond_broadcast(KlCond *c) {
    if (c) WakeAllConditionVariable(&c->cv);
}
#else
struct KlMutex { pthread_mutex_t mu; };
struct KlCond { pthread_cond_t cv; };

static long long platform_mono_ms(void) {
    return kl_platform_mono_ms();
}

KlMutex *kl_mutex_new(void) {
    KlMutex *m = malloc(sizeof *m);
    if (!m) return NULL;
    if (pthread_mutex_init(&m->mu, NULL) != 0) { free(m); return NULL; }
    return m;
}
KlMutex *kl_mutex_new_recursive(void) {
    KlMutex *m = malloc(sizeof *m);
    if (!m) return NULL;
    pthread_mutexattr_t attr;
    if (pthread_mutexattr_init(&attr) != 0) { free(m); return NULL; }
    if (pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE) != 0 ||
        pthread_mutex_init(&m->mu, &attr) != 0) {
        pthread_mutexattr_destroy(&attr);
        free(m);
        return NULL;
    }
    pthread_mutexattr_destroy(&attr);
    return m;
}
void kl_mutex_free(KlMutex *m) {
    if (!m) return;
    pthread_mutex_destroy(&m->mu);
    free(m);
}
void kl_mutex_lock(KlMutex *m) {
    if (m) pthread_mutex_lock(&m->mu);
}
int kl_mutex_trylock(KlMutex *m) {
    return m && pthread_mutex_trylock(&m->mu) == 0 ? 1 : 0;
}
void kl_mutex_unlock(KlMutex *m) {
    if (m) pthread_mutex_unlock(&m->mu);
}
KlCond *kl_cond_new(void) {
    KlCond *c = malloc(sizeof *c);
    if (!c) return NULL;
    pthread_condattr_t ca;
    if (pthread_condattr_init(&ca) != 0) { free(c); return NULL; }
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    if (pthread_cond_init(&c->cv, &ca) != 0) {
        pthread_condattr_destroy(&ca);
        free(c);
        return NULL;
    }
    pthread_condattr_destroy(&ca);
    return c;
}
void kl_cond_free(KlCond *c) {
    if (!c) return;
    pthread_cond_destroy(&c->cv);
    free(c);
}
void kl_cond_wait(KlCond *c, KlMutex *m) {
    if (c && m) pthread_cond_wait(&c->cv, &m->mu);
}
int kl_cond_wait_until(KlCond *c, KlMutex *m, long long mono_deadline_ms) {
    if (!c || !m) return 0;
    if (mono_deadline_ms <= 0) {
        pthread_cond_wait(&c->cv, &m->mu);
        return 1;
    }
    if (mono_deadline_ms <= platform_mono_ms()) return 0;
    struct timespec ts;
    ts.tv_sec = (time_t)(mono_deadline_ms / 1000);
    ts.tv_nsec = (long)(mono_deadline_ms % 1000) * 1000000L;
    int rc = pthread_cond_timedwait(&c->cv, &m->mu, &ts);
    return rc == ETIMEDOUT ? 0 : 1;
}
void kl_cond_broadcast(KlCond *c) {
    if (c) pthread_cond_broadcast(&c->cv);
}
#endif

int kl_once(int *flag, void (*fn)(void)) {
    if (!flag || !fn) return -1;
#if defined(_WIN32)
    if (InterlockedCompareExchange((volatile LONG *)flag, 1, 0) == 0) {
        fn();
        InterlockedExchange((volatile LONG *)flag, 2);
        return 0;
    }
    while (InterlockedCompareExchange((volatile LONG *)flag, 2, 2) != 2)
        Sleep(1);
    return 0;
#else
    int expected = 0;
    if (__atomic_compare_exchange_n(flag, &expected, 1, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        fn();
        __atomic_store_n(flag, 2, __ATOMIC_RELEASE);
        return 0;
    }
    while (__atomic_load_n(flag, __ATOMIC_ACQUIRE) != 2)
        kl_sleep_ms(1);
    return 0;
#endif
}

typedef struct {
    char *buf;
    size_t len, cap, head;
    int truncated, tail, sanitize;
} KlCapBuf;

static int cap_buf_init(KlCapBuf *c, size_t cap, int tail, int sanitize) {
    memset(c, 0, sizeof *c);
    if (cap == SIZE_MAX) return -1;
    c->buf = malloc(cap + 1);
    if (!c->buf) return -1;
    c->buf[0] = 0;
    c->cap = cap;
    c->tail = tail;
    c->sanitize = sanitize;
    return 0;
}

static void cap_buf_free(KlCapBuf *c) {
    free(c->buf);
    memset(c, 0, sizeof *c);
}

static unsigned char cap_clean(unsigned char ch) {
    if (ch == '\r' || ch < 0x20) {
        if (ch != '\n' && ch != '\t') ch = ' ';
    } else if (ch == 0x7f) {
        ch = ' ';
    }
    return ch;
}

static void cap_buf_push_raw(KlCapBuf *c, const char *data, size_t n) {
    if (!c->buf) return;
    if (!c->tail) {
        if (c->len >= c->cap) {
            if (n) c->truncated = 1;
            return;
        }
        size_t take = c->cap - c->len < n ? c->cap - c->len : n;
        memcpy(c->buf + c->len, data, take);
        c->len += take;
        if (take < n) c->truncated = 1;
        return;
    }
    if (c->cap == 0) {
        if (n) c->truncated = 1;
        return;
    }
    if (c->len < c->cap) {
        size_t room = c->cap - c->len;
        size_t take = room < n ? room : n;
        memcpy(c->buf + c->head + c->len, data, take);
        c->len += take;
        data += take;
        n -= take;
        if (n == 0) return;
        c->truncated = 1;
    }
    if (n >= c->cap) {
        memcpy(c->buf, data + (n - c->cap), c->cap);
        c->head = 0;
        c->len = c->cap;
        c->truncated = 1;
        return;
    }
    if (n) {
        size_t first = c->cap - c->head < n ? c->cap - c->head : n;
        memcpy(c->buf + c->head, data, first);
        if (n > first) memcpy(c->buf, data + first, n - first);
        c->head = (c->head + n) % c->cap;
        c->truncated = 1;
    }
}

static void cap_buf_push(KlCapBuf *c, const char *data, size_t n) {
    if (!c->sanitize) {
        cap_buf_push_raw(c, data, n);
        return;
    }
    char tmp[4096];
    while (n) {
        size_t chunk = n < sizeof tmp ? n : sizeof tmp;
        for (size_t i = 0; i < chunk; i++)
            tmp[i] = (char)cap_clean((unsigned char)data[i]);
        cap_buf_push_raw(c, tmp, chunk);
        data += chunk;
        n -= chunk;
    }
}

static char *cap_buf_take(KlCapBuf *c, size_t *len_out, int *trunc_out) {
    if (len_out) *len_out = c->len;
    if (trunc_out) *trunc_out = c->truncated;
    if (c->tail && c->head && c->len == c->cap) {
        char *lin = malloc(c->cap + 1);
        if (!lin) return NULL;
        size_t first = c->cap - c->head;
        memcpy(lin, c->buf + c->head, first);
        memcpy(lin + first, c->buf, c->head);
        free(c->buf);
        c->buf = lin;
        c->head = 0;
    }
    c->buf[c->len] = 0;
    char *out = c->buf;
    c->buf = NULL;
    c->len = c->cap = c->head = 0;
    return out;
}

#if defined(_WIN32)
static int proc_cmdline_append(char **buf, size_t *len, size_t *cap,
                               const char *arg) {
    size_t need = strlen(arg) * 2 + 4;
    if (*len + need > *cap) {
        size_t nc = *cap ? *cap * 2 : 256;
        while (nc < *len + need) nc *= 2;
        char *nb = realloc(*buf, nc);
        if (!nb) return -1;
        *buf = nb; *cap = nc;
    }
    if (*len) (*buf)[(*len)++] = ' ';
    (*buf)[(*len)++] = '"';
    size_t bs = 0;
    for (const char *p = arg; ; p++) {
        if (*p == '\\') { bs++; continue; }
        if (*p == '"') {
            for (size_t i = 0; i < bs * 2; i++) (*buf)[(*len)++] = '\\';
            bs = 0;
            (*buf)[(*len)++] = '\\';
            (*buf)[(*len)++] = '"';
            continue;
        }
        if (*p == 0) {
            for (size_t i = 0; i < bs * 2; i++) (*buf)[(*len)++] = '\\';
            (*buf)[(*len)++] = '"';
            break;
        }
        for (size_t i = 0; i < bs; i++) (*buf)[(*len)++] = '\\';
        bs = 0;
        (*buf)[(*len)++] = *p;
    }
    (*buf)[*len] = 0;
    return 0;
}

static int proc_buf_reserve(char **buf, size_t *len, size_t *cap,
                            size_t extra) {
    if (*len + extra + 1 > *cap) {
        size_t nc = *cap ? *cap * 2 : 256;
        while (nc < *len + extra + 1) nc *= 2;
        char *nb = realloc(*buf, nc);
        if (!nb) return -1;
        *buf = nb;
        *cap = nc;
    }
    return 0;
}

static int proc_cmdline_append_raw(char **buf, size_t *len, size_t *cap,
                                   const char *arg) {
    size_t n = strlen(arg);
    if (proc_buf_reserve(buf, len, cap, n + 1) != 0) return -1;
    if (*len) (*buf)[(*len)++] = ' ';
    memcpy(*buf + *len, arg, n);
    *len += n;
    (*buf)[*len] = 0;
    return 0;
}

static int proc_arg_is_cmd_shell(const char *arg) {
    if (!arg || !*arg) return 0;
    const char *base = arg;
    for (const char *p = arg; *p; p++)
        if (*p == '\\' || *p == '/') base = p + 1;
    return _stricmp(base, "cmd.exe") == 0 || _stricmp(base, "cmd") == 0;
}

static int proc_arg_is_cmd_switch(const char *arg) {
    return arg && arg[0] == '/' && arg[2] == 0 &&
           (arg[1] == 'c' || arg[1] == 'C' ||
            arg[1] == 'k' || arg[1] == 'K');
}

// cmd.exe /c takes the rest of the command line as raw shell text, not as
// individually quoted argv entries. Quoting the command string makes cmd
// look for a program whose name starts with a quote (notably under Wine).
static int proc_cmdline_build(const char *const *argv, char **buf,
                              size_t *len, size_t *cap) {
    if (argv && argv[0] && argv[1] && argv[2] &&
        proc_arg_is_cmd_shell(argv[0]) && proc_arg_is_cmd_switch(argv[1])) {
        if (proc_cmdline_append(buf, len, cap, argv[0]) != 0 ||
            proc_cmdline_append_raw(buf, len, cap, argv[1]) != 0 ||
            proc_cmdline_append_raw(buf, len, cap, argv[2]) != 0)
            return -1;
        for (int i = 3; argv[i]; i++)
            if (proc_cmdline_append(buf, len, cap, argv[i]) != 0) return -1;
        return 0;
    }
    for (int i = 0; argv && argv[i]; i++)
        if (proc_cmdline_append(buf, len, cap, argv[i]) != 0) return -1;
    return 0;
}

static int win_drain_cap(HANDLE rd, KlCapBuf *cap) {
    int got_any = 0;
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(rd, NULL, 0, NULL, &avail, NULL) || !avail) break;
        char buf[4096];
        DWORD want = avail < sizeof buf ? avail : (DWORD)sizeof buf;
        DWORD got = 0;
        if (!ReadFile(rd, buf, want, &got, NULL) || !got) break;
        cap_buf_push(cap, buf, got);
        got_any = 1;
    }
    return got_any;
}

static HANDLE proc_stdin_temp(const KlProcessSpec *spec) {
    if (!spec->stdin_data || spec->stdin_len == 0) return INVALID_HANDLE_VALUE;
    wchar_t tmp[MAX_PATH], path[MAX_PATH];
    DWORD tn = GetTempPathW((DWORD)(sizeof tmp / sizeof tmp[0]), tmp);
    if (tn == 0 || tn >= sizeof tmp / sizeof tmp[0])
        return INVALID_HANDLE_VALUE;
    if (!GetTempFileNameW(tmp, L"klp", 0, path))
        return INVALID_HANDLE_VALUE;
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof sa);
    sa.nLength = sizeof sa;
    sa.bInheritHandle = TRUE;
    HANDLE h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE |
                               FILE_SHARE_DELETE,
                           &sa, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
                           NULL);
    DeleteFileW(path);
    if (h == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
    const char *p = (const char *)spec->stdin_data;
    size_t off = 0;
    while (off < spec->stdin_len) {
        DWORD chunk = spec->stdin_len - off > 0x40000000u
            ? 0x40000000u : (DWORD)(spec->stdin_len - off);
        DWORD wrote = 0;
        if (!WriteFile(h, p + off, chunk, &wrote, NULL) || wrote == 0) {
            CloseHandle(h);
            return INVALID_HANDLE_VALUE;
        }
        off += wrote;
    }
    if (SetFilePointer(h, 0, NULL, FILE_BEGIN) == INVALID_SET_FILE_POINTER) {
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    return h;
}

static int win_missing_exe(DWORD ce) {
    return ce == ERROR_FILE_NOT_FOUND || ce == ERROR_PATH_NOT_FOUND;
}

int kl_process_run_capture(const KlProcessSpec *spec, KlProcessResult *res,
                           char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!spec || !res || !spec->argv || !spec->argv[0] || !*spec->argv[0]) {
        if (err && cap) snprintf(err, cap, "%s", "invalid process specification");
        return -1;
    }
    memset(res, 0, sizeof *res);
    res->exit_code = -1;
    size_t maxout = spec->max_output ? spec->max_output : 128 * 1024;
    if (spec->inherit_stdio) {
        char *cmd = NULL;
        size_t cmdlen = 0, cmdcap = 0;
        if (proc_cmdline_build(spec->argv, &cmd, &cmdlen, &cmdcap) != 0) {
            free(cmd);
            if (err && cap) snprintf(err, cap, "%s", "out of memory");
            return -1;
        }
        wchar_t *envblk = (spec->env_set || spec->env_unset)
            ? build_env_block(spec->env_set, spec->env_unset) : NULL;
        STARTUPINFOW si;
        PROCESS_INFORMATION pi;
        memset(&si, 0, sizeof si);
        memset(&pi, 0, sizeof pi);
        si.cb = sizeof si;
        DWORD flags = CREATE_NO_WINDOW |
            (spec->process_group ? CREATE_NEW_PROCESS_GROUP : 0);
        BOOL ok = win_create_process(cmd, envblk, flags, &si, &pi);
        DWORD ce = ok ? 0 : GetLastError();
        free(cmd);
        free(envblk);
        if (!ok) {
            if (win_missing_exe(ce)) {
                res->exec_errno = ENOENT;
                res->exit_code = 127;
                res->out = strdup("");
                return res->out ? 0 : -1;
            }
            if (err && cap) snprintf(err, cap, "CreateProcess failed: %lu",
                                     (unsigned long)ce);
            return -1;
        }
        ULONGLONG start = GetTickCount64();
        for (;;) {
            if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) break;
            if (spec->cancel && *spec->cancel) { res->cancelled = 1; break; }
            if (spec->timeout_ms > 0 &&
                GetTickCount64() - start >= (ULONGLONG)spec->timeout_ms) {
                res->timed_out = 1;
                break;
            }
            Sleep(5);
        }
        if (res->timed_out || res->cancelled) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 1000);
        }
        DWORD ec = 0;
        GetExitCodeProcess(pi.hProcess, &ec);
        if (res->cancelled) res->exit_code = 130;
        else if (res->timed_out) res->exit_code = 124;
        else res->exit_code = (int)ec;
        res->out = strdup("");
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return res->out ? 0 : -1;
    }
    int split = spec->capture_stderr;
    size_t maxerr = spec->max_stderr ? spec->max_stderr : maxout;
    KlCapBuf outcap = { 0 }, errcap = { 0 };
    if (cap_buf_init(&outcap, maxout, spec->tail_output,
                     spec->sanitize_output) != 0) {
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
    if (split && cap_buf_init(&errcap, maxerr, spec->tail_output,
                              spec->sanitize_output) != 0) {
        cap_buf_free(&outcap);
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
    char *cmd = NULL;
    size_t cmdlen = 0, cmdcap = 0;
    if (proc_cmdline_build(spec->argv, &cmd, &cmdlen, &cmdcap) != 0) {
        free(cmd);
        cap_buf_free(&outcap);
        if (split) cap_buf_free(&errcap);
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
    wchar_t *envblk = (spec->env_set || spec->env_unset)
        ? build_env_block(spec->env_set, spec->env_unset) : NULL;
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof sa);
    sa.nLength = sizeof sa;
    sa.bInheritHandle = TRUE;
    HANDLE rd = NULL, wr = NULL, erd = NULL, erw = NULL;
    if (!CreatePipe(&rd, &wr, &sa, 0) ||
        (split && !CreatePipe(&erd, &erw, &sa, 0))) {
        DWORD ce = GetLastError();
        if (err && cap) snprintf(err, cap, "CreatePipe failed: %lu",
                                 (unsigned long)ce);
        if (rd) CloseHandle(rd);
        if (wr) CloseHandle(wr);
        if (erd) CloseHandle(erd);
        if (erw) CloseHandle(erw);
        free(cmd); free(envblk);
        cap_buf_free(&outcap);
        if (split) cap_buf_free(&errcap);
        return -1;
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    if (split) SetHandleInformation(erd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    HANDLE stdinh = proc_stdin_temp(spec);
    if (spec->stdin_data && spec->stdin_len &&
        stdinh == INVALID_HANDLE_VALUE) {
        if (err && cap) snprintf(err, cap, "%s",
                                 "cannot create stdin temp file");
        if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
        CloseHandle(rd); CloseHandle(wr);
        if (split) { CloseHandle(erd); CloseHandle(erw); }
        free(cmd); free(envblk);
        cap_buf_free(&outcap);
        if (split) cap_buf_free(&errcap);
        return -1;
    }
    HANDLE errnul = INVALID_HANDLE_VALUE;
    if (!split && spec->discard_stderr)
        errnul = CreateFileW(L"NUL", GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = stdinh != INVALID_HANDLE_VALUE ? stdinh : nul;
    si.hStdOutput = wr;
    si.hStdError = split ? erw
                         : (errnul != INVALID_HANDLE_VALUE ? errnul : wr);
    DWORD flags = CREATE_NO_WINDOW |
        (spec->process_group ? CREATE_NEW_PROCESS_GROUP : 0);
    BOOL ok = win_create_process(cmd, envblk, flags, &si, &pi);
    DWORD ce = ok ? 0 : GetLastError();
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (stdinh != INVALID_HANDLE_VALUE) CloseHandle(stdinh);
    if (errnul != INVALID_HANDLE_VALUE) CloseHandle(errnul);
    CloseHandle(wr);
    if (split) CloseHandle(erw);
    free(cmd); free(envblk);
    if (!ok) {
        CloseHandle(rd);
        if (split) CloseHandle(erd);
        cap_buf_free(&outcap);
        if (split) cap_buf_free(&errcap);
        if (win_missing_exe(ce)) {
            res->exec_errno = ENOENT;
            res->exit_code = 127;
            res->out = strdup("");
            if (split) res->err_out = strdup("");
            if (res->out && (!split || res->err_out)) return 0;
            free(res->out); res->out = NULL;
            free(res->err_out); res->err_out = NULL;
            return -1;
        }
        if (err && cap) snprintf(err, cap, "CreateProcess failed: %lu",
                                 (unsigned long)ce);
        return -1;
    }
    ULONGLONG start = GetTickCount64();
    for (;;) {
        win_drain_cap(rd, &outcap);
        if (split) win_drain_cap(erd, &errcap);
        if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) break;
        if (spec->cancel && *spec->cancel) { res->cancelled = 1; break; }
        if (spec->timeout_ms > 0 &&
            GetTickCount64() - start >= (ULONGLONG)spec->timeout_ms) {
            res->timed_out = 1;
            break;
        }
        Sleep(5);
    }
    if (res->timed_out || res->cancelled) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 1000);
    }
    for (;;) {
        if (!win_drain_cap(rd, &outcap)) break;
    }
    if (split) {
        for (;;) {
            if (!win_drain_cap(erd, &errcap)) break;
        }
    }
    DWORD ec = 0;
    GetExitCodeProcess(pi.hProcess, &ec);
    if (res->cancelled) res->exit_code = 130;
    else if (res->timed_out) res->exit_code = 124;
    else res->exit_code = (int)ec;
    CloseHandle(rd);
    if (split) CloseHandle(erd);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    res->out = cap_buf_take(&outcap, &res->out_len, &res->truncated);
    if (split)
        res->err_out = cap_buf_take(&errcap, &res->err_out_len,
                                    &res->err_truncated);
    cap_buf_free(&outcap);
    if (split) cap_buf_free(&errcap);
    if (!res->out || (split && !res->err_out)) {
        free(res->out); res->out = NULL;
        free(res->err_out); res->err_out = NULL;
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
    return 0;
}

int kl_process_spawn_detached(const KlSpawnSpec *spec, long *pid_out,
                               char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (pid_out) *pid_out = 0;
    if (!spec || !spec->argv || !spec->argv[0] || !*spec->argv[0]) {
        if (err && cap) snprintf(err, cap, "%s", "invalid spawn specification");
        return -1;
    }
    char *cmd = NULL;
    size_t cmdlen = 0, cmdcap = 0;
    if (proc_cmdline_build(spec->argv, &cmd, &cmdlen, &cmdcap) != 0) {
        free(cmd);
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
    wchar_t *envblk = (spec->env_set || spec->env_unset)
        ? build_env_block(spec->env_set, spec->env_unset) : NULL;
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof sa);
    sa.nLength = sizeof sa;
    sa.bInheritHandle = TRUE;
    HANDLE in = CreateFileW(L"NUL", GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    HANDLE out = INVALID_HANDLE_VALUE;
    if (spec->log_path && *spec->log_path)
        out = win_create_file(spec->log_path, GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    else
        out = CreateFileW(L"NUL", GENERIC_WRITE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in;
    si.hStdOutput = out;
    si.hStdError = out;
    DWORD flags = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP;
    BOOL ok = in != INVALID_HANDLE_VALUE && out != INVALID_HANDLE_VALUE &&
        win_create_process(cmd, envblk, flags, &si, &pi);
    DWORD ce = ok ? 0 : GetLastError();
    if (in != INVALID_HANDLE_VALUE) CloseHandle(in);
    if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
    free(cmd);
    free(envblk);
    if (!ok) {
        if (err && cap) snprintf(err, cap, "CreateProcess failed: %lu",
                                 (unsigned long)ce);
        return -1;
    }
    if (pid_out) *pid_out = (long)pi.dwProcessId;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
}

int kl_process_exec_replace(const char *const *argv, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!argv || !argv[0] || !*argv[0]) {
        if (err && cap) snprintf(err, cap, "%s", "invalid exec specification");
        return -1;
    }
    char *cmd = NULL;
    size_t cmdlen = 0, cmdcap = 0;
    if (proc_cmdline_build(argv, &cmd, &cmdlen, &cmdcap) != 0) {
        free(cmd);
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    BOOL ok = win_create_process(cmd, NULL, 0, &si, &pi);
    DWORD ce = ok ? 0 : GetLastError();
    free(cmd);
    if (!ok) {
        if (err && cap)
            snprintf(err, cap, "%s: CreateProcess failed: %lu",
                     argv[0], (unsigned long)ce);
        return -1;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    ExitProcess(code);
}

int kl_process_start(const KlProcSpec *spec, long *pid_out,
                     char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (pid_out) *pid_out = 0;
    if (!spec || !spec->argv || !spec->argv[0] || !*spec->argv[0]) {
        if (err && cap) snprintf(err, cap, "%s", "invalid process specification");
        return -1;
    }
    char *cmd = NULL;
    size_t cmdlen = 0, cmdcap = 0;
    if (proc_cmdline_build(spec->argv, &cmd, &cmdlen, &cmdcap) != 0) {
        free(cmd);
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
    wchar_t *envblk = (spec->env_set || spec->env_unset)
        ? build_env_block(spec->env_set, spec->env_unset) : NULL;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    DWORD flags = spec->process_group ? CREATE_NEW_PROCESS_GROUP : 0;
    BOOL ok = win_create_process(cmd, envblk, flags, &si, &pi);
    DWORD ce = ok ? 0 : GetLastError();
    free(cmd);
    free(envblk);
    if (!ok) {
        if (err && cap) snprintf(err, cap, "CreateProcess failed: %lu",
                                 (unsigned long)ce);
        return -1;
    }
    if (pid_out) *pid_out = (long)pi.dwProcessId;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
}

int kl_process_try_wait(long pid, int *exit_code) {
    if (exit_code) *exit_code = 0;
    if (pid <= 0) return -1;
    HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                           FALSE, (DWORD)pid);
    if (!h) return GetLastError() == ERROR_INVALID_PARAMETER ? 1 : -1;
    DWORD w = WaitForSingleObject(h, 0);
    if (w == WAIT_OBJECT_0) {
        DWORD ec = 0;
        GetExitCodeProcess(h, &ec);
        if (exit_code) *exit_code = (int)ec;
        CloseHandle(h);
        return 1;
    }
    CloseHandle(h);
    return w == WAIT_TIMEOUT ? 0 : -1;
}

int kl_process_wait_pid(long pid, int *exit_code) {
    if (exit_code) *exit_code = 0;
    if (pid <= 0) return -1;
    HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                           FALSE, (DWORD)pid);
    if (!h) return GetLastError() == ERROR_INVALID_PARAMETER ? 0 : -1;
    DWORD w = WaitForSingleObject(h, INFINITE);
    if (exit_code) {
        DWORD ec = 0;
        if (w == WAIT_OBJECT_0 && GetExitCodeProcess(h, &ec))
            *exit_code = (int)ec;
    }
    CloseHandle(h);
    return w == WAIT_OBJECT_0 ? 0 : -1;
}

int kl_process_terminate_group(long pid, int hard) {
    // Windows has no process-group kill for CREATE_NEW_PROCESS_GROUP from a
    // non-console parent; terminate the direct child. POSIX kills the group.
    return kl_process_terminate(pid, hard);
}

int kl_process_spawn_pipes(const KlPipeSpec *spec, KlPipeChild *child,
                           char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (child) { child->pid = 0; child->in = KL_PIPE_INVALID;
                 child->out = KL_PIPE_INVALID; }
    if (!spec || !child || !spec->argv || !spec->argv[0] || !*spec->argv[0]) {
        if (err && cap) snprintf(err, cap, "%s", "invalid pipe process specification");
        return -1;
    }
    char *cmd = NULL;
    size_t cmdlen = 0, cmdcap = 0;
    if (proc_cmdline_build(spec->argv, &cmd, &cmdlen, &cmdcap) != 0) {
        free(cmd);
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
    wchar_t *envblk = (spec->env_set || spec->env_unset)
        ? build_env_block(spec->env_set, spec->env_unset) : NULL;
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof sa);
    sa.nLength = sizeof sa;
    sa.bInheritHandle = TRUE;
    HANDLE pin_r = NULL, pin_w = NULL, pout_r = NULL, pout_w = NULL;
    DWORD ce = 0;
    if (spec->pipe_stdin && !CreatePipe(&pin_r, &pin_w, &sa, 0)) {
        ce = GetLastError();
        if (err && cap) snprintf(err, cap, "CreatePipe failed: %lu", (unsigned long)ce);
        free(cmd); free(envblk);
        return -1;
    }
    if (spec->pipe_stdout && !CreatePipe(&pout_r, &pout_w, &sa, 0)) {
        ce = GetLastError();
        if (err && cap) snprintf(err, cap, "CreatePipe failed: %lu", (unsigned long)ce);
        if (pin_r) CloseHandle(pin_r);
        if (pin_w) CloseHandle(pin_w);
        free(cmd); free(envblk);
        return -1;
    }
    if (pin_w) SetHandleInformation(pin_w, HANDLE_FLAG_INHERIT, 0);
    if (pout_r) SetHandleInformation(pout_r, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = INVALID_HANDLE_VALUE;
    if (spec->discard_stderr) {
        nul = CreateFileW(L"NUL", GENERIC_WRITE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    }
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = pin_r ? pin_r : GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = pout_w ? pout_w : GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = nul != INVALID_HANDLE_VALUE ? nul : GetStdHandle(STD_ERROR_HANDLE);
    DWORD flags = spec->process_group ? CREATE_NEW_PROCESS_GROUP : 0;
    BOOL ok = win_create_process(cmd, envblk, flags, &si, &pi);
    ce = ok ? 0 : GetLastError();
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (pin_r) CloseHandle(pin_r);
    if (pout_w) CloseHandle(pout_w);
    free(cmd);
    free(envblk);
    if (!ok) {
        if (pin_w) CloseHandle(pin_w);
        if (pout_r) CloseHandle(pout_r);
        if (err && cap) snprintf(err, cap, "CreateProcess failed: %lu",
                                 (unsigned long)ce);
        return -1;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    child->pid = (long)pi.dwProcessId;
    child->in = pin_w ? (KlPipe)(uintptr_t)pin_w : KL_PIPE_INVALID;
    child->out = pout_r ? (KlPipe)(uintptr_t)pout_r : KL_PIPE_INVALID;
    return 0;
}

int kl_pipe_create(KlPipe *read_end, KlPipe *write_end, int nonblocking,
                   char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (read_end) *read_end = KL_PIPE_INVALID;
    if (write_end) *write_end = KL_PIPE_INVALID;
    if (!read_end || !write_end) {
        if (err && cap) snprintf(err, cap, "%s", "invalid pipe arguments");
        return -1;
    }
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof sa);
    sa.nLength = sizeof sa;
    HANDLE r = NULL, w = NULL;
    if (!CreatePipe(&r, &w, &sa, 0)) {
        if (err && cap) snprintf(err, cap, "CreatePipe failed: %lu",
                                 (unsigned long)GetLastError());
        return -1;
    }
    (void)nonblocking;   // kl_pipe_poll uses PeekNamedPipe, not FIONBIO
    *read_end = (KlPipe)(uintptr_t)r;
    *write_end = (KlPipe)(uintptr_t)w;
    return 0;
}

long kl_pipe_read(KlPipe p, void *buf, size_t n) {
    if (p == KL_PIPE_INVALID || !buf) return -1;
    if (n == 0) return 0;
    DWORD want = n > 0x7fffffff ? 0x7fffffff : (DWORD)n;
    DWORD got = 0;
    if (ReadFile((HANDLE)(uintptr_t)p, buf, want, &got, NULL)) return (long)got;
    DWORD e = GetLastError();
    if (e == ERROR_BROKEN_PIPE || e == ERROR_HANDLE_EOF) return 0;
    return -1;
}

long kl_pipe_write(KlPipe p, const void *buf, size_t n) {
    if (p == KL_PIPE_INVALID || (!buf && n)) return -1;
    const char *q = buf;
    size_t off = 0;
    while (off < n) {
        DWORD want = (n - off) > 0x7fffffff ? 0x7fffffff : (DWORD)(n - off);
        DWORD wrote = 0;
        if (!WriteFile((HANDLE)(uintptr_t)p, q + off, want, &wrote, NULL))
            return -1;
        if (!wrote) return -1;
        off += wrote;
    }
    return (long)n;
}

int kl_pipe_poll(KlPipe p, int timeout_ms) {
    if (p == KL_PIPE_INVALID) return -1;
    ULONGLONG start = GetTickCount64();
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe((HANDLE)(uintptr_t)p, NULL, 0, NULL, &avail, NULL))
            return 1;   // closed/broken pipe: a read will report EOF
        if (avail > 0) return 1;
        if (timeout_ms <= 0) return 0;
        if (GetTickCount64() - start >= (ULONGLONG)timeout_ms) return 0;
        Sleep(10);
    }
}

void kl_pipe_close(KlPipe p) {
    if (p != KL_PIPE_INVALID) CloseHandle((HANDLE)(uintptr_t)p);
}

struct KlChild {
    HANDLE process;
    long   pid;
    int    exited;
};

static int platform_socket_pair(KlSocket out[2], char *err, size_t cap) {
    if (socket_ensure_init(err, cap)) return -1;
    out[0] = out[1] = KL_SOCKET_INVALID;
    SOCKET l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (l == INVALID_SOCKET) {
        if (err && cap) snprintf(err, cap, "socket failed: %d", WSAGetLastError());
        return -1;
    }
    win_socket_noinherit(l);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    if (bind(l, (struct sockaddr *)&a, sizeof a) != 0 ||
        listen(l, 1) != 0) {
        if (err && cap) snprintf(err, cap, "socket pair bind failed: %d",
                                 WSAGetLastError());
        closesocket(l);
        return -1;
    }
    int alen = sizeof a;
    if (getsockname(l, (struct sockaddr *)&a, &alen) != 0) {
        if (err && cap) snprintf(err, cap, "getsockname failed: %d",
                                 WSAGetLastError());
        closesocket(l);
        return -1;
    }
    SOCKET c = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (c != INVALID_SOCKET) win_socket_noinherit(c);
    if (c == INVALID_SOCKET || connect(c, (struct sockaddr *)&a, alen) != 0) {
        if (err && cap) snprintf(err, cap, "socket pair connect failed: %d",
                                 WSAGetLastError());
        if (c != INVALID_SOCKET) closesocket(c);
        closesocket(l);
        return -1;
    }
    SOCKET s = accept(l, NULL, NULL);
    int ae = s == INVALID_SOCKET ? WSAGetLastError() : 0;
    closesocket(l);
    if (s == INVALID_SOCKET) {
        if (err && cap) snprintf(err, cap, "socket pair accept failed: %d", ae);
        closesocket(c);
        return -1;
    }
    win_socket_noinherit(s);
    out[0] = c;
    out[1] = s;
    return 0;
}

int kl_socket_pair_local(KlSocket out[2], char *err, size_t cap) {
    if (!out) {
        if (err && cap) snprintf(err, cap, "%s", "invalid socket pair arguments");
        return -1;
    }
    return platform_socket_pair(out, err, cap);
}

KlChild *kl_child_spawn_socket(const KlChildSpec *spec, KlSocket *parent_sock,
                               char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (parent_sock) *parent_sock = KL_SOCKET_INVALID;
    if (!spec || !parent_sock || !spec->argv || !spec->argv[0] ||
        !*spec->argv[0] ||
        (spec->socket_arg && !*spec->socket_arg)) {
        if (err && cap) snprintf(err, cap, "%s", "invalid child specification");
        return NULL;
    }
    KlSocket sv[2];
    if (platform_socket_pair(sv, err, cap) != 0) return NULL;
    if (!SetHandleInformation((HANDLE)sv[1], HANDLE_FLAG_INHERIT,
                              HANDLE_FLAG_INHERIT)) {
        if (err && cap) snprintf(err, cap, "SetHandleInformation failed: %lu",
                                 (unsigned long)GetLastError());
        closesocket(sv[0]); closesocket(sv[1]);
        return NULL;
    }
    char *cmd = NULL;
    size_t cmdlen = 0, cmdcap = 0;
    if (proc_cmdline_build(spec->argv, &cmd, &cmdlen, &cmdcap) != 0) {
        free(cmd);
        closesocket(sv[0]); closesocket(sv[1]);
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return NULL;
    }
    if (spec->socket_arg) {
        char hval[32];
        snprintf(hval, sizeof hval, "%llu",
                 (unsigned long long)(uintptr_t)sv[1]);
        if (proc_cmdline_append(&cmd, &cmdlen, &cmdcap, spec->socket_arg) != 0 ||
            proc_cmdline_append(&cmd, &cmdlen, &cmdcap, hval) != 0) {
            free(cmd);
            closesocket(sv[0]); closesocket(sv[1]);
            if (err && cap) snprintf(err, cap, "%s", "out of memory");
            return NULL;
        }
    }
    wchar_t *envblk = (spec->env_set || spec->env_unset)
        ? build_env_block(spec->env_set, spec->env_unset) : NULL;
    if ((spec->env_set || spec->env_unset) && !envblk) {
        free(cmd);
        closesocket(sv[0]); closesocket(sv[1]);
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return NULL;
    }
    STARTUPINFOEXW six;
    PROCESS_INFORMATION pi;
    memset(&six, 0, sizeof six);
    memset(&pi, 0, sizeof pi);
    six.StartupInfo.cb = sizeof six;
    HANDLE inherit[1] = { (HANDLE)sv[1] };
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &attr_size);
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = malloc(attr_size);
    int have_attrs = attrs &&
        InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) &&
        UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                  inherit, sizeof inherit, NULL, NULL);
    if (!have_attrs) {
        if (attrs) {
            DeleteProcThreadAttributeList(attrs);
            free(attrs);
        }
        free(cmd); free(envblk);
        closesocket(sv[0]); closesocket(sv[1]);
        if (err && cap) snprintf(err, cap, "process attribute setup failed: %lu",
                                 (unsigned long)GetLastError());
        return NULL;
    }
    six.lpAttributeList = attrs;
    BOOL ok = win_create_process(cmd, envblk,
                                 EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW,
                                 &six.StartupInfo, &pi);
    DWORD ce = ok ? 0 : GetLastError();
    DeleteProcThreadAttributeList(attrs);
    free(attrs);
    free(cmd); free(envblk);
    closesocket(sv[1]);
    if (!ok) {
        closesocket(sv[0]);
        if (err && cap) snprintf(err, cap, "CreateProcess failed: %lu",
                                 (unsigned long)ce);
        return NULL;
    }
    CloseHandle(pi.hThread);
    KlChild *ch = calloc(1, sizeof *ch);
    if (!ch) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 1000);
        CloseHandle(pi.hProcess);
        closesocket(sv[0]);
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return NULL;
    }
    ch->process = pi.hProcess;
    ch->pid = (long)pi.dwProcessId;
    *parent_sock = sv[0];
    return ch;
}

long kl_child_pid(const KlChild *child) {
    return child ? child->pid : -1;
}

int kl_child_poll(KlChild *child) {
    if (!child) return -1;
    if (child->exited) return 1;
    DWORD rc = WaitForSingleObject(child->process, 0);
    if (rc == WAIT_OBJECT_0) { child->exited = 1; return 1; }
    if (rc == WAIT_TIMEOUT) return 0;
    return -1;
}

int kl_child_wait(KlChild *child, int timeout_ms) {
    if (!child) return -1;
    if (child->exited) return 1;
    DWORD ms = timeout_ms > 0 ? (DWORD)timeout_ms : INFINITE;
    DWORD rc = WaitForSingleObject(child->process, ms);
    if (rc == WAIT_OBJECT_0) { child->exited = 1; return 1; }
    if (rc == WAIT_TIMEOUT) return 0;
    return -1;
}

void kl_child_terminate(KlChild *child, int hard) {
    (void)hard;
    if (!child || child->exited || !child->process) return;
    TerminateProcess(child->process, 1);
    if (WaitForSingleObject(child->process, 5000) == WAIT_OBJECT_0)
        child->exited = 1;
}

void kl_child_free(KlChild *child) {
    if (!child) return;
    if (!child->exited && child->process) {
        TerminateProcess(child->process, 1);
        (void)WaitForSingleObject(child->process, 5000);
    }
    if (child->process) CloseHandle(child->process);
    free(child);
}
#else
extern char **environ;

static ssize_t proc_write_no_sigpipe(int fd, const void *buf, size_t n) {
    sigset_t set, old, pend;
    sigemptyset(&set);
    sigaddset(&set, SIGPIPE);
    sigprocmask(SIG_BLOCK, &set, &old);
    ssize_t w = write(fd, buf, n);
    int e = errno;
    sigpending(&pend);
    if (sigismember(&pend, SIGPIPE)) {
        struct timespec ts = { 0, 0 };
        while (sigtimedwait(&set, NULL, &ts) < 0 && errno == EINTR) {}
    }
    sigprocmask(SIG_SETMASK, &old, NULL);
    errno = e;
    return w;
}


static int proc_env_name_in(const char *name, size_t nlen,
                            const char *const *list) {
    if (!list) return 0;
    for (int i = 0; list[i]; i++) {
        if (strlen(list[i]) == nlen && !strncmp(list[i], name, nlen)) return 1;
    }
    return 0;
}

static char **build_envp(const char *const *set, const char *const *unset) {
    size_t n = 0, cap = 32;
    char **envp = malloc(cap * sizeof *envp);
    if (!envp) return NULL;
    for (char **e = environ; e && *e; e++) {
        const char *eq = strchr(*e, '=');
        size_t klen = eq ? (size_t)(eq - *e) : strlen(*e);
        if (proc_env_name_in(*e, klen, unset)) continue;
        int overridden = 0;
        if (set) {
            for (int i = 0; set[i]; i++) {
                const char *seq = strchr(set[i], '=');
                size_t sl = seq ? (size_t)(seq - set[i]) : strlen(set[i]);
                if (sl == klen && !strncmp(set[i], *e, klen)) {
                    overridden = 1;
                    break;
                }
            }
        }
        if (overridden) continue;
        if (n + 2 >= cap) {
            cap *= 2;
            char **ne = realloc(envp, cap * sizeof *ne);
            if (!ne) goto fail;
            envp = ne;
        }
        envp[n] = strdup(*e);
        if (!envp[n]) goto fail;
        n++;
    }
    if (set) {
        for (int i = 0; set[i]; i++) {
            if (n + 2 >= cap) {
                cap *= 2;
                char **ne = realloc(envp, cap * sizeof *ne);
                if (!ne) goto fail;
                envp = ne;
            }
            envp[n] = strdup(set[i]);
            if (!envp[n]) goto fail;
            n++;
        }
    }
    envp[n] = NULL;
    return envp;
fail:
    for (size_t i = 0; i < n; i++) free(envp[i]);
    free(envp);
    return NULL;
}

static void proc_cap_drain(int *fdp, KlCapBuf *cap) {
    if (*fdp < 0) return;
    for (;;) {
        char buf[4096];
        ssize_t n = read(*fdp, buf, sizeof buf);
        if (n > 0) {
            cap_buf_push(cap, buf, (size_t)n);
            continue;
        }
        if (n == 0) { close(*fdp); *fdp = -1; return; }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return;
        close(*fdp); *fdp = -1;
        return;
    }
}

static void proc_cap_finish(int *fdp, KlCapBuf *cap) {
    if (*fdp < 0) return;
    for (;;) {
        char buf[4096];
        ssize_t n = read(*fdp, buf, sizeof buf);
        if (n > 0) {
            cap_buf_push(cap, buf, (size_t)n);
            continue;
        }
        if (n == 0) break;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            struct pollfd p = { *fdp, POLLIN, 0 };
            int pr = poll(&p, 1, 50);
            if (pr > 0 &&
                (p.revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)))
                continue;
            if (pr < 0 && errno == EINTR) continue;
        }
        break;
    }
    close(*fdp);
    *fdp = -1;
}

int kl_process_run_capture(const KlProcessSpec *spec, KlProcessResult *res,
                           char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!spec || !res || !spec->argv || !spec->argv[0] || !*spec->argv[0]) {
        if (err && cap) snprintf(err, cap, "%s", "invalid process specification");
        return -1;
    }
    memset(res, 0, sizeof *res);
    res->exit_code = -1;
    size_t maxout = spec->max_output ? spec->max_output : 128 * 1024;
    size_t maxerr = spec->max_stderr ? spec->max_stderr : maxout;
    int split = spec->capture_stderr;
    KlCapBuf outcap = { 0 }, errcap = { 0 };
    if (cap_buf_init(&outcap, maxout, spec->tail_output,
                     spec->sanitize_output) != 0) {
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
    if (split && cap_buf_init(&errcap, maxerr, spec->tail_output,
                              spec->sanitize_output) != 0) {
        cap_buf_free(&outcap);
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
    char **envp = (spec->env_set || spec->env_unset)
        ? build_envp(spec->env_set, spec->env_unset) : NULL;
    if ((spec->env_set || spec->env_unset) && !envp) {
        cap_buf_free(&outcap);
        if (split) cap_buf_free(&errcap);
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
    int pfd[2] = { -1, -1 }, sfd[2] = { -1, -1 };
    int errp[2] = { -1, -1 }, inpipe[2] = { -1, -1 };
    int bad = 0;
    if (pipe_cloexec(errp) != 0) bad = 1;
    if (!bad && !spec->inherit_stdio) {
        if (pipe_cloexec(pfd) != 0) bad = 1;
        else if (split && pipe_cloexec(sfd) != 0) bad = 1;
        else if (spec->stdin_data && spec->stdin_len &&
                 pipe_cloexec(inpipe) != 0) bad = 1;
    }
    if (bad) {
        if (err && cap) snprintf(err, cap, "pipe failed: %s", strerror(errno));
        if (pfd[0] >= 0) close(pfd[0]);
        if (pfd[1] >= 0) close(pfd[1]);
        if (sfd[0] >= 0) close(sfd[0]);
        if (sfd[1] >= 0) close(sfd[1]);
        if (errp[0] >= 0) close(errp[0]);
        if (errp[1] >= 0) close(errp[1]);
        if (inpipe[0] >= 0) close(inpipe[0]);
        if (inpipe[1] >= 0) close(inpipe[1]);
        if (envp) { for (char **e = envp; *e; e++) free(*e); free(envp); }
        cap_buf_free(&outcap);
        if (split) cap_buf_free(&errcap);
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        int e = errno;
        if (pfd[0] >= 0) close(pfd[0]);
        if (pfd[1] >= 0) close(pfd[1]);
        if (sfd[0] >= 0) close(sfd[0]);
        if (sfd[1] >= 0) close(sfd[1]);
        if (errp[0] >= 0) close(errp[0]);
        if (errp[1] >= 0) close(errp[1]);
        if (inpipe[0] >= 0) close(inpipe[0]);
        if (inpipe[1] >= 0) close(inpipe[1]);
        if (envp) { for (char **e2 = envp; *e2; e2++) free(*e2); free(envp); }
        cap_buf_free(&outcap);
        if (split) cap_buf_free(&errcap);
        if (err && cap) snprintf(err, cap, "fork failed: %s", strerror(e));
        return -1;
    }
    if (pid == 0) {
        if (spec->process_group) setpgid(0, 0);
        close(errp[0]);
        if (!spec->inherit_stdio) {
            close(pfd[0]);
            if (split) close(sfd[0]);
            int nullfd = open("/dev/null", O_RDWR);
            if (inpipe[0] >= 0) {
                dup2(inpipe[0], STDIN_FILENO);
                if (inpipe[0] > STDERR_FILENO) close(inpipe[0]);
                if (inpipe[1] > STDERR_FILENO) close(inpipe[1]);
            } else if (nullfd >= 0) {
                dup2(nullfd, STDIN_FILENO);
            }
            dup2(pfd[1], STDOUT_FILENO);
            if (split) {
                dup2(sfd[1], STDERR_FILENO);
            } else if (spec->discard_stderr && nullfd >= 0) {
                dup2(nullfd, STDERR_FILENO);
            } else {
                dup2(pfd[1], STDERR_FILENO);
            }
            if (nullfd >= 0) close(nullfd);
            if (pfd[1] > STDERR_FILENO) close(pfd[1]);
            if (split && sfd[1] > STDERR_FILENO) close(sfd[1]);
        }
        if (envp) environ = envp;
        execvp(spec->argv[0], (char *const *)spec->argv);
        int e = errno;
        ssize_t w = write(errp[1], &e, sizeof e);
        (void)w;
        dprintf(STDERR_FILENO, "cannot run %s: %s\n", spec->argv[0],
                strerror(errno));
        _exit(127);
    }
    if (spec->process_group) setpgid(pid, pid);
    close(errp[1]);
    errp[1] = -1;
    int fd = -1, efd = -1, wfd = -1;
    if (!spec->inherit_stdio) {
        close(pfd[1]);
        fd = pfd[0];
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        if (split) {
            close(sfd[1]);
            efd = sfd[0];
            fcntl(efd, F_SETFL, fcntl(efd, F_GETFL, 0) | O_NONBLOCK);
        }
        if (inpipe[0] >= 0) {
            close(inpipe[0]);
            wfd = inpipe[1];
            fcntl(wfd, F_SETFL, fcntl(wfd, F_GETFL, 0) | O_NONBLOCK);
        }
    }
    size_t in_off = 0;
    int status = 0, done = 0, reaped = 0;
    long long deadline = spec->timeout_ms > 0
        ? platform_mono_ms() + spec->timeout_ms : 0;
    while (!done) {
        if (spec->cancel && *spec->cancel) { res->cancelled = 1; break; }
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) { done = 1; reaped = 1; break; }
        if (r < 0 && errno != EINTR) break;
        int wait = 50;
        if (deadline) {
            long long left = deadline - platform_mono_ms();
            if (left <= 0) { res->timed_out = 1; break; }
            if (left < wait) wait = (int)left;
        }
        if (fd >= 0 || efd >= 0 || wfd >= 0) {
            struct pollfd p[3];
            int nf = 0, ri = -1, ei = -1, wi = -1;
            if (fd >= 0) {
                p[nf].fd = fd; p[nf].events = POLLIN; p[nf].revents = 0;
                ri = nf++;
            }
            if (efd >= 0) {
                p[nf].fd = efd; p[nf].events = POLLIN; p[nf].revents = 0;
                ei = nf++;
            }
            if (wfd >= 0) {
                p[nf].fd = wfd; p[nf].events = POLLOUT; p[nf].revents = 0;
                wi = nf++;
            }
            int pr = poll(p, (nfds_t)nf, wait);
            if (pr > 0) {
                if (wi >= 0 &&
                    (p[wi].revents & (POLLOUT | POLLHUP | POLLERR | POLLNVAL))) {
                    const char *data = (const char *)spec->stdin_data;
                    while (in_off < spec->stdin_len) {
                        ssize_t nw = proc_write_no_sigpipe(
                            wfd, data + in_off, spec->stdin_len - in_off);
                        if (nw > 0) { in_off += (size_t)nw; continue; }
                        if (nw < 0 && errno == EINTR) continue;
                        if (nw < 0 &&
                            (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                        in_off = spec->stdin_len;
                        break;
                    }
                    if (in_off >= spec->stdin_len ||
                        (p[wi].revents & (POLLHUP | POLLERR | POLLNVAL))) {
                        close(wfd);
                        wfd = -1;
                    }
                }
                if (ri >= 0 &&
                    (p[ri].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)))
                    proc_cap_drain(&fd, &outcap);
                if (ei >= 0 &&
                    (p[ei].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)))
                    proc_cap_drain(&efd, &errcap);
            }
        } else {
            struct timespec ts = { 0, (long)wait * 1000 * 1000 };
            nanosleep(&ts, NULL);
        }
    }
    if (wfd >= 0) close(wfd);
    if (res->timed_out || res->cancelled) {
        if (spec->process_group) kill(-pid, SIGKILL);
        else kill(pid, SIGKILL);
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        reaped = 1;
    } else if (!reaped) {
        pid_t r;
        do { r = waitpid(pid, &status, 0); } while (r < 0 && errno == EINTR);
        if (r == pid) reaped = 1;
    }
    proc_cap_finish(&fd, &outcap);
    if (split) proc_cap_finish(&efd, &errcap);
    int exec_errno = 0;
    ssize_t en;
    do en = read(errp[0], &exec_errno, sizeof exec_errno);
    while (en < 0 && errno == EINTR);
    if (en != (ssize_t)sizeof exec_errno) exec_errno = 0;
    close(errp[0]);
    res->exec_errno = exec_errno;
    res->term_signal = (reaped && WIFSIGNALED(status)) ? WTERMSIG(status) : 0;
    res->out = cap_buf_take(&outcap, &res->out_len, &res->truncated);
    if (split)
        res->err_out = cap_buf_take(&errcap, &res->err_out_len,
                                    &res->err_truncated);
    cap_buf_free(&outcap);
    if (split) cap_buf_free(&errcap);
    if (!res->out || (split && !res->err_out)) {
        free(res->out); res->out = NULL;
        free(res->err_out); res->err_out = NULL;
        if (envp) { for (char **e = envp; *e; e++) free(*e); free(envp); }
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
    if (res->cancelled) res->exit_code = 130;
    else if (res->timed_out) res->exit_code = 124;
    else if (reaped && WIFEXITED(status)) res->exit_code = WEXITSTATUS(status);
    else if (res->term_signal) res->exit_code = 128 + res->term_signal;
    else res->exit_code = -1;
    if (envp) {
        for (char **e = envp; *e; e++) free(*e);
        free(envp);
    }
    return 0;
}

int kl_process_spawn_detached(const KlSpawnSpec *spec, long *pid_out,
                               char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (pid_out) *pid_out = 0;
    if (!spec || !spec->argv || !spec->argv[0] || !*spec->argv[0]) {
        if (err && cap) snprintf(err, cap, "%s", "invalid spawn specification");
        return -1;
    }
    char **envp = (spec->env_set || spec->env_unset)
        ? build_envp(spec->env_set, spec->env_unset) : NULL;
    if ((spec->env_set || spec->env_unset) && !envp) {
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
    int devnull = open("/dev/null", O_RDWR);
    int logfd = -1;
    if (devnull < 0) {
        if (err && cap) snprintf(err, cap, "open /dev/null failed: %s",
                                 strerror(errno));
        if (envp) {
            for (char **e = envp; *e; e++) free(*e);
            free(envp);
        }
        return -1;
    }
    if (spec->log_path && *spec->log_path) {
        logfd = open(spec->log_path, O_WRONLY | O_CREAT | O_TRUNC,
                     spec->log_mode ? spec->log_mode : 0644);
        if (logfd < 0) {
            if (err && cap) snprintf(err, cap, "open log failed: %s",
                                     strerror(errno));
            close(devnull);
            if (envp) {
                for (char **e = envp; *e; e++) free(*e);
                free(envp);
            }
            return -1;
        }
    }
    int pfd[2] = { -1, -1 };
    if (pipe(pfd) != 0) {
        if (err && cap) snprintf(err, cap, "pipe failed: %s", strerror(errno));
        close(devnull);
        if (logfd >= 0) close(logfd);
        if (envp) {
            for (char **e = envp; *e; e++) free(*e);
            free(envp);
        }
        return -1;
    }
    pid_t p1 = fork();
    if (p1 < 0) {
        if (err && cap) snprintf(err, cap, "fork failed: %s", strerror(errno));
        close(pfd[0]); close(pfd[1]);
        close(devnull);
        if (logfd >= 0) close(logfd);
        if (envp) {
            for (char **e = envp; *e; e++) free(*e);
            free(envp);
        }
        return -1;
    }
    if (p1 == 0) {
        close(pfd[0]);
        setsid();
        pid_t p2 = fork();
        if (p2 < 0) {
            pid_t zero = 0;
            ssize_t w = write(pfd[1], &zero, sizeof zero);
            (void)w;
            _exit(1);
        }
        if (p2 > 0) {
            ssize_t w = write(pfd[1], &p2, sizeof p2);
            (void)w;
            _exit(0);
        }
        close(pfd[1]);
        if (devnull != STDIN_FILENO) dup2(devnull, STDIN_FILENO);
        if (devnull != STDOUT_FILENO)
            dup2(logfd >= 0 ? logfd : devnull, STDOUT_FILENO);
        if (devnull != STDERR_FILENO)
            dup2(logfd >= 0 ? logfd : devnull, STDERR_FILENO);
        if (spec->inherit_fd >= 0) {
            int fl = fcntl(spec->inherit_fd, F_GETFD, 0);
            if (fl >= 0) fcntl(spec->inherit_fd, F_SETFD, fl & ~FD_CLOEXEC);
        }
        if (devnull > STDERR_FILENO) close(devnull);
        if (logfd > STDERR_FILENO) close(logfd);
        if (envp) environ = envp;
        execvp(spec->argv[0], (char *const *)spec->argv);
        _exit(127);
    }
    close(pfd[1]);
    close(devnull);
    if (logfd >= 0) close(logfd);
    pid_t p2 = 0;
    ssize_t got = 0;
    while (got < (ssize_t)sizeof p2) {
        ssize_t r = read(pfd[0], (char *)&p2 + got, sizeof p2 - (size_t)got);
        if (r > 0) { got += r; continue; }
        if (r < 0 && errno == EINTR) continue;
        break;
    }
    close(pfd[0]);
    int st = 0;
    while (waitpid(p1, &st, 0) < 0 && errno == EINTR) {}
    if (envp) {
        for (char **e = envp; *e; e++) free(*e);
        free(envp);
    }
    if (got != (ssize_t)sizeof p2 || p2 <= 0) {
        if (err && cap) snprintf(err, cap, "%s", "cannot start detached process");
        return -1;
    }
    if (pid_out) *pid_out = (long)p2;
    return 0;
}

int kl_process_exec_replace(const char *const *argv, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!argv || !argv[0] || !*argv[0]) {
        if (err && cap) snprintf(err, cap, "%s", "invalid exec specification");
        return -1;
    }
    execv(argv[0], (char *const *)argv);
    if (err && cap)
        snprintf(err, cap, "%s: %s", argv[0], strerror(errno));
    return -1;
}

int kl_process_start(const KlProcSpec *spec, long *pid_out,
                     char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (pid_out) *pid_out = 0;
    if (!spec || !spec->argv || !spec->argv[0] || !*spec->argv[0]) {
        if (err && cap) snprintf(err, cap, "%s", "invalid process specification");
        return -1;
    }
    char **envp = (spec->env_set || spec->env_unset)
        ? build_envp(spec->env_set, spec->env_unset) : NULL;
    if ((spec->env_set || spec->env_unset) && !envp) {
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
    int errp[2] = { -1, -1 };
    if (pipe_cloexec(errp) != 0) {
        int e = errno;
        if (envp) { for (char **p = envp; *p; p++) free(*p); free(envp); }
        if (err && cap) snprintf(err, cap, "pipe failed: %s", strerror(e));
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        int e = errno;
        close(errp[0]);
        close(errp[1]);
        if (envp) { for (char **p = envp; *p; p++) free(*p); free(envp); }
        if (err && cap) snprintf(err, cap, "fork failed: %s", strerror(e));
        return -1;
    }
    if (pid == 0) {
        close(errp[0]);
        if (spec->process_group) setpgid(0, 0);
        if (spec->close_extra_fds) {
            long maxfd = sysconf(_SC_OPEN_MAX);
            if (maxfd < 0 || maxfd > 4096) maxfd = 4096;
            for (int fd = 3; fd < maxfd; fd++) {
                if (fd != errp[1]) close(fd);
            }
        }
        if (envp) environ = envp;
        execvp(spec->argv[0], (char *const *)spec->argv);
        int e = errno;
        ssize_t w = write(errp[1], &e, sizeof e);
        (void)w;
        _exit(127);
    }
    if (spec->process_group) setpgid(pid, pid);
    close(errp[1]);
    int exec_errno = 0;
    ssize_t en;
    do en = read(errp[0], &exec_errno, sizeof exec_errno);
    while (en < 0 && errno == EINTR);
    close(errp[0]);
    if (envp) { for (char **p = envp; *p; p++) free(*p); free(envp); }
    if (en != 0) {
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        if (en != (ssize_t)sizeof exec_errno) exec_errno = EIO;
        if (err && cap)
            snprintf(err, cap, "cannot run %s: %s", spec->argv[0],
                     strerror(exec_errno));
        return -1;
    }
    if (pid_out) *pid_out = (long)pid;
    return 0;
}

int kl_process_try_wait(long pid, int *exit_code) {
    if (exit_code) *exit_code = 0;
    if (pid <= 0) return -1;
    int st = 0;
    pid_t r = waitpid((pid_t)pid, &st, WNOHANG);
    if (r == 0) return 0;
    if (r < 0) {
        if (errno == EINTR) return 0;
        if (errno == ECHILD) return 1;
        return -1;
    }
    if (exit_code) {
        if (WIFEXITED(st)) *exit_code = WEXITSTATUS(st);
        else if (WIFSIGNALED(st)) *exit_code = -WTERMSIG(st);
        else *exit_code = -1;
    }
    return 1;
}

int kl_process_wait_pid(long pid, int *exit_code) {
    if (exit_code) *exit_code = 0;
    if (pid <= 0) return -1;
    int st = 0;
    pid_t r;
    do { r = waitpid((pid_t)pid, &st, 0); } while (r < 0 && errno == EINTR);
    if (r < 0) return errno == ECHILD ? 0 : -1;
    if (exit_code) {
        if (WIFEXITED(st)) *exit_code = WEXITSTATUS(st);
        else if (WIFSIGNALED(st)) *exit_code = -WTERMSIG(st);
        else *exit_code = -1;
    }
    return 0;
}

int kl_process_terminate_group(long pid, int hard) {
    if (pid <= 0) return -1;
    if (kill(-(pid_t)pid, hard ? SIGKILL : SIGTERM) == 0) return 0;
    return errno == ESRCH ? 0 : -1;
}

int kl_process_spawn_pipes(const KlPipeSpec *spec, KlPipeChild *child,
                           char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (child) { child->pid = 0; child->in = KL_PIPE_INVALID;
                 child->out = KL_PIPE_INVALID; }
    if (!spec || !child || !spec->argv || !spec->argv[0] || !*spec->argv[0]) {
        if (err && cap) snprintf(err, cap, "%s", "invalid pipe process specification");
        return -1;
    }
    char **envp = (spec->env_set || spec->env_unset)
        ? build_envp(spec->env_set, spec->env_unset) : NULL;
    if ((spec->env_set || spec->env_unset) && !envp) {
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
    int pin[2] = { -1, -1 }, pout[2] = { -1, -1 }, errp[2] = { -1, -1 };
    int bad = 0;
    if (pipe_cloexec(errp) != 0) bad = 1;
    if (!bad && spec->pipe_stdin && pipe_cloexec(pin) != 0) bad = 1;
    if (!bad && spec->pipe_stdout && pipe_cloexec(pout) != 0) bad = 1;
    if (bad) {
        int e = errno;
        if (pin[0] >= 0) close(pin[0]);
        if (pin[1] >= 0) close(pin[1]);
        if (pout[0] >= 0) close(pout[0]);
        if (pout[1] >= 0) close(pout[1]);
        if (errp[0] >= 0) close(errp[0]);
        if (errp[1] >= 0) close(errp[1]);
        if (envp) { for (char **x = envp; *x; x++) free(*x); free(envp); }
        if (err && cap) snprintf(err, cap, "pipe failed: %s", strerror(e));
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        int e = errno;
        if (pin[0] >= 0) close(pin[0]);
        if (pin[1] >= 0) close(pin[1]);
        if (pout[0] >= 0) close(pout[0]);
        if (pout[1] >= 0) close(pout[1]);
        close(errp[0]); close(errp[1]);
        if (envp) { for (char **x = envp; *x; x++) free(*x); free(envp); }
        if (err && cap) snprintf(err, cap, "fork failed: %s", strerror(e));
        return -1;
    }
    if (pid == 0) {
        close(errp[0]);
        int exec_fail = 0;
        if (spec->process_group) setpgid(0, 0);
        if (spec->pipe_stdin) {
            close(pin[1]);
            if (dup2(pin[0], STDIN_FILENO) < 0) { exec_fail = errno; goto child_fail; }
            if (pin[0] > STDERR_FILENO) close(pin[0]);
        }
        if (spec->pipe_stdout) {
            close(pout[0]);
            if (dup2(pout[1], STDOUT_FILENO) < 0) { exec_fail = errno; goto child_fail; }
            if (pout[1] > STDERR_FILENO) close(pout[1]);
        }
        if (spec->discard_stderr) {
            int nul = open("/dev/null", O_WRONLY);
            if (nul >= 0) {
                dup2(nul, STDERR_FILENO);
                if (nul > STDERR_FILENO) close(nul);
            }
        }
        if (spec->close_extra_fds) {
            long maxfd = sysconf(_SC_OPEN_MAX);
            if (maxfd < 0 || maxfd > 4096) maxfd = 4096;
            for (int fd = 3; fd < maxfd; fd++) {
                if (fd != errp[1]) close(fd);
            }
        }
        if (envp) environ = envp;
        execvp(spec->argv[0], (char *const *)spec->argv);
        exec_fail = errno;
child_fail:
        if (exec_fail) {
            ssize_t w = write(errp[1], &exec_fail, sizeof exec_fail);
            (void)w;
        }
        _exit(127);
    }
    close(errp[1]);
    if (spec->process_group) setpgid(pid, pid);
    int exec_errno = 0;
    ssize_t en;
    do en = read(errp[0], &exec_errno, sizeof exec_errno);
    while (en < 0 && errno == EINTR);
    close(errp[0]);
    if (en != 0) {
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        if (pin[0] >= 0) close(pin[0]);
        if (pin[1] >= 0) close(pin[1]);
        if (pout[0] >= 0) close(pout[0]);
        if (pout[1] >= 0) close(pout[1]);
        if (envp) { for (char **x = envp; *x; x++) free(*x); free(envp); }
        if (en != (ssize_t)sizeof exec_errno) exec_errno = EIO;
        if (err && cap)
            snprintf(err, cap, "cannot run %s: %s", spec->argv[0],
                     strerror(exec_errno));
        return -1;
    }
    if (spec->pipe_stdin) {
        close(pin[0]);
        child->in = pin[1];
    }
    if (spec->pipe_stdout) {
        close(pout[1]);
        child->out = pout[0];
    }
    if (envp) { for (char **x = envp; *x; x++) free(*x); free(envp); }
    child->pid = (long)pid;
    return 0;
}

int kl_pipe_create(KlPipe *read_end, KlPipe *write_end, int nonblocking,
                   char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (read_end) *read_end = KL_PIPE_INVALID;
    if (write_end) *write_end = KL_PIPE_INVALID;
    if (!read_end || !write_end) {
        if (err && cap) snprintf(err, cap, "%s", "invalid pipe arguments");
        return -1;
    }
    int pfd[2] = { -1, -1 };
    if (pipe_cloexec(pfd) != 0) {
        if (err && cap) snprintf(err, cap, "pipe failed: %s", strerror(errno));
        return -1;
    }
    for (int i = 0; i < 2; i++) {
        int fd = pfd[i];
        if (nonblocking) {
            int fl = fcntl(fd, F_GETFL, 0);
            if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0) {
                int e = errno;
                close(pfd[0]); close(pfd[1]);
                if (err && cap)
                    snprintf(err, cap, "pipe setup failed: %s", strerror(e));
                return -1;
            }
        }
    }
    *read_end = (KlPipe)pfd[0];
    *write_end = (KlPipe)pfd[1];
    return 0;
}

long kl_pipe_read(KlPipe p, void *buf, size_t n) {
    if (p == KL_PIPE_INVALID || (!buf && n)) return -1;
    ssize_t r;
    do { r = read(p, buf, n); } while (r < 0 && errno == EINTR);
    return (long)r;
}

long kl_pipe_write(KlPipe p, const void *buf, size_t n) {
    if (p == KL_PIPE_INVALID || (!buf && n)) return -1;
    const char *q = buf;
    size_t off = 0;
    while (off < n) {
        ssize_t w = proc_write_no_sigpipe(p, q + off, n - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (w == 0) return -1;
        off += (size_t)w;
    }
    return (long)n;
}

int kl_pipe_poll(KlPipe p, int timeout_ms) {
    if (p == KL_PIPE_INVALID) return -1;
    struct pollfd pfd = { p, POLLIN, 0 };
    int pr;
    do { pr = poll(&pfd, 1, timeout_ms); } while (pr < 0 && errno == EINTR);
    if (pr < 0) return -1;
    if (pr == 0) return 0;
    return (pfd.revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) ? 1 : 0;
}

void kl_pipe_close(KlPipe p) {
    if (p != KL_PIPE_INVALID) close(p);
}

struct KlChild {
    pid_t pid;
    int   exited;
    int   status;
};

KlChild *kl_child_spawn_socket(const KlChildSpec *spec, KlSocket *parent_sock,
                               char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (parent_sock) *parent_sock = KL_SOCKET_INVALID;
    if (!spec || !parent_sock || !spec->argv || !spec->argv[0] ||
        !*spec->argv[0] ||
        (spec->socket_arg && !*spec->socket_arg)) {
        if (err && cap) snprintf(err, cap, "%s", "invalid child specification");
        return NULL;
    }
    int nargs = 0;
    while (spec->argv[nargs]) nargs++;
    size_t extra = spec->socket_arg ? 2 : 0;
    char **argv = malloc(((size_t)nargs + extra + 1) * sizeof *argv);
    if (!argv) {
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return NULL;
    }
    for (int i = 0; i < nargs; i++) argv[i] = (char *)spec->argv[i];
    if (spec->socket_arg) {
        argv[nargs] = (char *)spec->socket_arg;
        argv[nargs + 1] = (char *)"3";
    }
    argv[nargs + (int)extra] = NULL;
    int want_env = spec->env_set || spec->env_unset;
    char **envp = want_env ? build_envp(spec->env_set, spec->env_unset) : NULL;
    if (want_env && !envp) {
        free(argv);
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return NULL;
    }
    int sv[2] = { -1, -1 }, errp[2] = { -1, -1 };
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        if (err && cap) snprintf(err, cap, "socketpair failed: %s",
                                 strerror(errno));
        free(argv);
        if (envp) {
            for (char **e = envp; *e; e++) free(*e);
            free(envp);
        }
        return NULL;
    }
    if (fd_set_cloexec(sv[0]) != 0 || fd_set_cloexec(sv[1]) != 0 ||
        pipe_cloexec(errp) != 0) {
        int e = errno;
        close(sv[0]); close(sv[1]);
        if (errp[0] >= 0) close(errp[0]);
        if (errp[1] >= 0) close(errp[1]);
        free(argv);
        if (envp) {
            for (char **e2 = envp; *e2; e2++) free(*e2);
            free(envp);
        }
        if (err && cap) snprintf(err, cap, "child setup failed: %s",
                                 strerror(e));
        return NULL;
    }
    pid_t pid = fork();
    if (pid < 0) {
        int e = errno;
        close(sv[0]); close(sv[1]);
        close(errp[0]); close(errp[1]);
        free(argv);
        if (envp) {
            for (char **e = envp; *e; e++) free(*e);
            free(envp);
        }
        if (err && cap) snprintf(err, cap, "fork failed: %s", strerror(e));
        return NULL;
    }
    if (pid == 0) {
        close(sv[0]);
        close(errp[0]);
        int exec_fail = 0;
        if (sv[1] != 3) {
            if (dup2(sv[1], 3) < 0) exec_fail = errno;
            else close(sv[1]);
        } else {
            int fl = fcntl(3, F_GETFD, 0);
            if (fl < 0 || fcntl(3, F_SETFD, fl & ~FD_CLOEXEC) != 0)
                exec_fail = errno;
        }
        if (!exec_fail) {
            if (envp) execve(argv[0], argv, envp);
            else execv(argv[0], argv);
            exec_fail = errno;
        }
        if (exec_fail) {
            ssize_t w = write(errp[1], &exec_fail, sizeof exec_fail);
            (void)w;
        }
        _exit(127);
    }
    close(sv[1]);
    close(errp[1]);
    int exec_errno = 0;
    ssize_t en;
    do en = read(errp[0], &exec_errno, sizeof exec_errno);
    while (en < 0 && errno == EINTR);
    close(errp[0]);
    free(argv);
    if (envp) {
        for (char **e = envp; *e; e++) free(*e);
        free(envp);
    }
    if (en != 0) {
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        close(sv[0]);
        if (en != (ssize_t)sizeof exec_errno) exec_errno = EIO;
        if (err && cap)
            snprintf(err, cap, "cannot run %s: %s", spec->argv[0],
                     strerror(exec_errno));
        return NULL;
    }
    KlChild *ch = calloc(1, sizeof *ch);
    if (!ch) {
        close(sv[0]);
        kill(pid, SIGKILL);
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return NULL;
    }
    ch->pid = pid;
    *parent_sock = sv[0];
    return ch;
}

long kl_child_pid(const KlChild *child) {
    return child ? (long)child->pid : -1;
}

int kl_child_poll(KlChild *child) {
    if (!child) return -1;
    if (child->exited) return 1;
    int st = 0;
    pid_t r;
    do {
        r = waitpid(child->pid, &st, WNOHANG);
    } while (r < 0 && errno == EINTR);
    if (r == child->pid) {
        child->exited = 1;
        child->status = st;
        return 1;
    }
    if (r == 0) return 0;
    return -1;
}

int kl_child_wait(KlChild *child, int timeout_ms) {
    if (!child) return -1;
    if (child->exited) return 1;
    long long deadline = timeout_ms > 0
        ? platform_mono_ms() + timeout_ms : 0;
    for (;;) {
        int r = kl_child_poll(child);
        if (r != 0) return r;
        if (deadline && platform_mono_ms() >= deadline) return 0;
        struct timespec ts = { 0, 10 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
}

void kl_child_terminate(KlChild *child, int hard) {
    if (!child || child->exited) return;
    kill(child->pid, hard ? SIGKILL : SIGTERM);
    int st = 0;
    pid_t r;
    if (hard) {
        do r = waitpid(child->pid, &st, 0); while (r < 0 && errno == EINTR);
    } else {
        do r = waitpid(child->pid, &st, WNOHANG); while (r < 0 && errno == EINTR);
    }
    if (r == child->pid) { child->exited = 1; child->status = st; }
}

void kl_child_free(KlChild *child) {
    if (!child) return;
    if (!child->exited && child->pid > 0) {
        kill(child->pid, SIGKILL);
        int st = 0;
        while (waitpid(child->pid, &st, 0) < 0 && errno == EINTR) {}
        child->exited = 1;
    }
    free(child);
}
#endif

void kl_process_result_free(KlProcessResult *res) {
    if (!res) return;
    free(res->out);
    free(res->err_out);
    memset(res, 0, sizeof *res);
}

static int dir_name_cmp(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

int kl_dir_remove(const char *path, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!path || !*path) {
        if (err && cap) snprintf(err, cap, "%s", "empty directory path");
        return -1;
    }
#if defined(_WIN32)
    wchar_t *w = win_utf8_to_wide(path);
    BOOL ok = w && RemoveDirectoryW(w);
    DWORD e = GetLastError();
    free(w);
    if (ok) return 0;
    if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return 0;
    if (err && cap) snprintf(err, cap, "remove %s failed: %lu", path,
                             (unsigned long)e);
    return -1;
#else
    if (rmdir(path) == 0) return 0;
    if (errno == ENOENT) return 0;
    if (err && cap) snprintf(err, cap, "remove %s failed: %s", path,
                             strerror(errno));
    return -1;
#endif
}

int kl_dir_list(const char *path, const char *suffix, int regular_only,
                KlDirList *out, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!out) {
        if (err && cap) snprintf(err, cap, "%s", "directory list output is NULL");
        return -1;
    }
    out->names = NULL;
    out->count = 0;
    if (!path || !*path) {
        if (err && cap) snprintf(err, cap, "%s", "empty directory path");
        return -1;
    }
    size_t slen = suffix ? strlen(suffix) : 0;
#if defined(_WIN32)
    size_t plen = strlen(path);
    char *pat = malloc(plen + 3);
    if (!pat) {
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
    snprintf(pat, plen + 3, "%s/*", path);
    wchar_t *wpat = win_utf8_to_wide(pat);
    free(pat);
    WIN32_FIND_DATAW fd;
    HANDLE h = wpat ? FindFirstFileW(wpat, &fd) : INVALID_HANDLE_VALUE;
    DWORD ferr = GetLastError();
    free(wpat);
    if (h == INVALID_HANDLE_VALUE) {
        if (err && cap) snprintf(err, cap, "open directory %s failed: %lu",
                                 path, (unsigned long)ferr);
        return -1;
    }
    size_t n = 0, acap = 0;
    char **names = NULL;
    int oom = 0;
    do {
        char *nm = win_wide_to_utf8_alloc(fd.cFileName);
        if (!nm) { oom = 1; break; }
        if (!strcmp(nm, ".") || !strcmp(nm, "..")) {
            free(nm);
            continue;
        }
        size_t l = strlen(nm);
        if (slen && (l < slen || strcmp(nm + l - slen, suffix))) {
            free(nm);
            continue;
        }
        if (regular_only &&
            (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY |
                                    FILE_ATTRIBUTE_REPARSE_POINT))) {
            free(nm);
            continue;
        }
        if (n == acap) {
            size_t na = acap ? (acap > SIZE_MAX / 2 ? SIZE_MAX : acap * 2) : 16;
            if (na <= acap || na > SIZE_MAX / sizeof(char *)) {
                free(nm);
                oom = 1;
                break;
            }
            char **nn = realloc(names, na * sizeof *nn);
            if (!nn) {
                free(nm);
                oom = 1;
                break;
            }
            names = nn; acap = na;
        }
        names[n++] = nm;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (oom) {
        for (size_t i = 0; i < n; i++) free(names[i]);
        free(names);
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
#else
    DIR *d = opendir(path);
    if (!d) {
        if (err && cap) snprintf(err, cap, "open directory %s: %s", path,
                                 strerror(errno));
        return -1;
    }
    size_t n = 0, acap = 0;
    char **names = NULL;
    int oom = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        const char *nm = e->d_name;
        if (!strcmp(nm, ".") || !strcmp(nm, "..")) continue;
        size_t l = strlen(nm);
        if (slen && (l < slen || strcmp(nm + l - slen, suffix))) continue;
        if (regular_only) {
            char full[4096];
            int pn = snprintf(full, sizeof full, "%s/%s", path, nm);
            struct stat st;
            if (pn <= 0 || (size_t)pn >= sizeof full ||
                lstat(full, &st) != 0 || !S_ISREG(st.st_mode))
                continue;
        }
        if (n == acap) {
            size_t na = acap ? (acap > SIZE_MAX / 2 ? SIZE_MAX : acap * 2) : 16;
            if (na <= acap || na > SIZE_MAX / sizeof(char *)) {
                oom = 1;
                break;
            }
            char **nn = realloc(names, na * sizeof *nn);
            if (!nn) { oom = 1; break; }
            names = nn; acap = na;
        }
        names[n] = strdup(nm);
        if (!names[n]) { oom = 1; break; }
        n++;
    }
    closedir(d);
    if (oom) {
        for (size_t i = 0; i < n; i++) free(names[i]);
        free(names);
        if (err && cap) snprintf(err, cap, "%s", "out of memory");
        return -1;
    }
#endif
    if (n > 1) qsort(names, n, sizeof *names, dir_name_cmp);
    out->names = names;
    out->count = n;
    return 0;
}

void kl_dir_list_free(KlDirList *list) {
    if (!list) return;
    for (size_t i = 0; i < list->count; i++) free(list->names[i]);
    free(list->names);
    list->names = NULL;
    list->count = 0;
}
