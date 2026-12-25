// agent_desktop.c — native desktop helpers for the local agent tools.
//
// The engine stays free of toolkit headers: active window, clipboard and
// keyboard input are delegated to the small command-line tools already
// present on X11 and Wayland desktops (xdotool/import/wl-copy/wtype, ...).
// Every helper reports a concrete reason when no backend is available and
// falls back to a full-desktop capture with an explicit flag instead of
// pretending it captured the focused window.
#include "agent_tools.h"
#include "kl_platform.h"
#include "agent_tools_internal.h"
#include "clocksub.h"
#include "kl_util.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#include <shellapi.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

// ---- small helpers ---------------------------------------------------------

static int have_exe(const char *name) {
    return kl_path_find_exe(name, NULL, 0) == 0;
}

static int has_wayland(void) {
    const char *w = getenv("WAYLAND_DISPLAY");
    return w && *w;
}

static int file_ok(const char *path) {
    KlFileInfo fi;
    return kl_file_info(path, &fi) == 0 && fi.regular_nofollow && fi.size > 0;
}

#if defined(_WIN32)
static int win_clipboard_open(void) {
    for (int i = 0; i < 10; i++) {
        if (OpenClipboard(NULL)) return 0;
        kl_sleep_ms(15);
    }
    return -1;
}
#endif

typedef struct {
    char *p;
    size_t n, cap;
    int truncated;
} DBuf;

static int dbuf_add(DBuf *b, const char *s, size_t n, size_t max) {
    if (max && b->n >= max) { b->truncated = 1; return 0; }
    size_t take = n;
    if (max && b->n + take > max) { take = max - b->n; b->truncated = 1; }
    if (b->n + take + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap < b->n + take + 1) cap *= 2;
        char *np = realloc(b->p, cap);
        if (!np) return -1;
        b->p = np;
        b->cap = cap;
    }
    memcpy(b->p + b->n, s, take);
    b->n += take;
    b->p[b->n] = 0;
    return 0;
}

// Run argv with optional stdin text and a hard deadline. `out` (if non-NULL)
// receives stdout; stderr is discarded. When `out` is NULL stdout goes to
// /dev/null so a helper that daemonizes (wl-copy, xclip) cannot hold a pipe
// open and stall the caller.
static int run_argv(char *const argv[], const char *in, size_t in_n,
                    int timeout_ms, char **out, size_t max_out) {
    if (out) *out = NULL;
    KlProcessSpec spec = { 0 };
    spec.argv = (const char *const *)argv;
    spec.timeout_ms = timeout_ms > 0 ? timeout_ms : 5000;
    spec.max_output = out ? (max_out ? max_out : 128 * 1024) : 1;
    spec.process_group = 1;
    spec.discard_stderr = 1;
    spec.stdin_data = in;
    spec.stdin_len = in ? in_n : 0;
    KlProcessResult res = { 0 };
    char perr[128] = "";
    if (kl_process_run_capture(&spec, &res, perr, sizeof perr) != 0) return -1;
    int ok = !res.cancelled && !res.timed_out && !res.term_signal &&
             res.exit_code == 0;
    if (out && ok) {
        *out = res.out ? res.out : strdup("");
        res.out = NULL;
        if (!*out) ok = 0;
    }
    kl_process_result_free(&res);
    return ok ? 0 : -1;
}

static int run_simple(char *const argv[], int timeout_ms) {
    return run_argv(argv, NULL, 0, timeout_ms, NULL, 0);
}

// Trim trailing CR/LF from a malloc'd command output.
static void trim_tail(char *s) {
    if (!s) return;
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' ||
                 s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = 0;
}

#if defined(_WIN32)
// Convert a UTF-16 Win32 string to UTF-8, truncating on a char boundary.
static void win_w2u(const wchar_t *w, char *out, size_t cap) {
    if (!out || !cap) return;
    out[0] = 0;
    if (!w || !*w) return;
    int need = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (need <= 1) return;
    char *tmp = malloc((size_t)need);
    if (!tmp) return;
    if (WideCharToMultiByte(CP_UTF8, 0, w, -1, tmp, need, NULL, NULL) == need)
        snprintf(out, cap, "%s", tmp);
    free(tmp);
}
#endif

// ---- active window ---------------------------------------------------------

typedef struct {
    char title[512];
    char app[256];
    char id[64];
    char wm[32];
    int x, y, w, h;
    int have_geom;
} ActiveWin;

#if !defined(_WIN32)
// Extract the first JSON value for a top-level key: string or [x, y].
static int json_val_start(const char *json, const char *key, const char **out) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\":", key);
    const char *p = json ? strstr(json, pat) : NULL;
    if (!p) return 0;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\n') p++;
    *out = p;
    return 1;
}

static int json_string(const char *json, const char *key, char *out, size_t cap) {
    const char *p = NULL;
    if (!json_val_start(json, key, &p) || *p != '"') return 0;
    p++;
    size_t n = 0;
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\' && *p) {
            char e = *p++;
            if (e == 'n') c = '\n';
            else if (e == 't') c = '\t';
            else if (e == 'r') c = '\r';
            else c = e;
        }
        if (n + 1 < cap) out[n++] = c;
    }
    if (*p == '"') p++;
    out[n] = 0;
    return n > 0;
}

static int json_int(const char *json, const char *key, int *out) {
    const char *p = NULL;
    if (!json_val_start(json, key, &p)) return 0;
    char *end = NULL;
    long v = strtol(p, &end, 10);
    if (end == p) return 0;
    *out = (int)v;
    return 1;
}

// Parse `"key":[a,b]` (or `"key": [a, b]`).
static int json_pair(const char *json, const char *key, int *a, int *b) {
    const char *p = NULL;
    if (!json_val_start(json, key, &p) || *p != '[') return 0;
    p++;
    char *end = NULL;
    long x = strtol(p, &end, 10);
    if (end == p) return 0;
    p = end;
    while (*p == ' ' || *p == ',') p++;
    long y = strtol(p, &end, 10);
    if (end == p) return 0;
    *a = (int)x;
    *b = (int)y;
    return 1;
}

static int active_hyprland(ActiveWin *w) {
    if (!has_wayland() || !have_exe("hyprctl")) return 0;
    char *json = NULL;
    char *av[] = { "hyprctl", "activewindow", "-j", NULL };
    if (run_argv(av, NULL, 0, 1500, &json, 128 * 1024) != 0 || !json) {
        free(json);
        return 0;
    }
    int ok = 0;
    if (json_string(json, "title", w->title, sizeof w->title)) ok = 1;
    if (json_string(json, "class", w->app, sizeof w->app)) ok = 1;
    int pid = 0;
    if (json_int(json, "pid", &pid) && pid > 0) {
        snprintf(w->id, sizeof w->id, "%d", pid);
        ok = 1;
    }
    int ax = 0, ay = 0, sw = 0, sh = 0;
    if (json_pair(json, "at", &ax, &ay) && json_pair(json, "size", &sw, &sh)) {
        w->x = ax; w->y = ay; w->w = sw; w->h = sh;
        w->have_geom = 1;
    }
    snprintf(w->wm, sizeof w->wm, "hyprland");
    free(json);
    return ok;
}

static int active_x11(ActiveWin *w) {
    if (!have_exe("xdotool")) return 0;
    char *id = NULL;
    char *av1[] = { "xdotool", "getactivewindow", NULL };
    if (run_argv(av1, NULL, 0, 1500, &id, 128) != 0 || !id) {
        free(id);
        return 0;
    }
    trim_tail(id);
    if (!*id) { free(id); return 0; }
    snprintf(w->id, sizeof w->id, "%s", id);
    char *title = NULL;
    char *av2[] = { "xdotool", "getwindowname", id, NULL };
    if (run_argv(av2, NULL, 0, 1500, &title, 1024) == 0 && title) {
        trim_tail(title);
        snprintf(w->title, sizeof w->title, "%s", title);
    }
    free(title);
    char *geo = NULL;
    char *av3[] = { "xdotool", "getwindowgeometry", "--shell", id, NULL };
    if (run_argv(av3, NULL, 0, 1500, &geo, 2048) == 0 && geo) {
        int x = 0, y = 0, ww = 0, hh = 0, got = 0;
        char *line = geo;
        while (line && *line) {
            char *nl = strchr(line, '\n');
            if (nl) *nl = 0;
            if (sscanf(line, "X=%d", &x) == 1) got |= 1;
            else if (sscanf(line, "Y=%d", &y) == 1) got |= 2;
            else if (sscanf(line, "WIDTH=%d", &ww) == 1) got |= 4;
            else if (sscanf(line, "HEIGHT=%d", &hh) == 1) got |= 8;
            line = nl ? nl + 1 : NULL;
        }
        if (got == 15) {
            w->x = x; w->y = y; w->w = ww; w->h = hh;
            w->have_geom = 1;
        }
    }
    free(geo);
    if (have_exe("xprop")) {
        char *cls = NULL;
        char *av4[] = { "xprop", "-id", id, "WM_CLASS", NULL };
        if (run_argv(av4, NULL, 0, 1500, &cls, 1024) == 0 && cls) {
            // WM_CLASS(STRING) = "instance", "Class"
            char *q = strrchr(cls, '"');
            if (q && q > cls) {
                char *p = q - 1;
                while (p > cls && *p != '"') p--;
                if (*p == '"' && q > p + 1) {
                    size_t n = (size_t)(q - p - 1);
                    if (n >= sizeof w->app) n = sizeof w->app - 1;
                    memcpy(w->app, p + 1, n);
                    w->app[n] = 0;
                }
            }
        }
        free(cls);
    }
    snprintf(w->wm, sizeof w->wm, "x11");
    free(id);
    return w->title[0] || w->app[0] || w->id[0];
}
#endif

#if defined(_WIN32)
// Win32 foreground window: title/class from the window itself, geometry from
// GetWindowRect, and the HWND in hex as the stable id used by window actions.
static int active_win32(ActiveWin *w) {
    HWND h = GetForegroundWindow();
    if (!h) return 0;
    wchar_t wt[512] = L"", wc[256] = L"";
    if (GetWindowTextW(h, wt, 512) > 0) win_w2u(wt, w->title, sizeof w->title);
    if (GetClassNameW(h, wc, 256) > 0) win_w2u(wc, w->app, sizeof w->app);
    snprintf(w->id, sizeof w->id, "%llx",
             (unsigned long long)(uintptr_t)h);
    snprintf(w->wm, sizeof w->wm, "win32");
    RECT rc;
    if (GetWindowRect(h, &rc)) {
        w->x = rc.left; w->y = rc.top;
        w->w = rc.right - rc.left; w->h = rc.bottom - rc.top;
        w->have_geom = 1;
    }
    return w->title[0] || w->app[0] || w->id[0];
}
#endif

static int active_info(ActiveWin *w) {
    memset(w, 0, sizeof *w);
#if defined(_WIN32)
    return active_win32(w);
#else
    if (active_hyprland(w)) return 1;
    if (active_x11(w)) return 1;
    return 0;
#endif
}

int agent_desktop_active_window(char **out) {
    if (!out) return -1;
    *out = NULL;
    ActiveWin w;
    if (!active_info(&w)) {
#if defined(_WIN32)
        *out = strdup("ERROR: no foreground window (is an interactive desktop "
                      "session running?)");
#else
        *out = strdup("ERROR: cannot detect the active window on this desktop. "
                      "Install xdotool (X11), hyprctl (Hyprland) or capture the "
                      "full desktop instead.");
#endif
        return -1;
    }
    DBuf b = {0};
    char line[768];
    if (w.title[0]) {
        snprintf(line, sizeof line, "title: %s\n", w.title);
        dbuf_add(&b, line, strlen(line), 0);
    }
    if (w.app[0]) {
        snprintf(line, sizeof line, "app: %s\n", w.app);
        dbuf_add(&b, line, strlen(line), 0);
    }
    if (w.id[0]) {
        snprintf(line, sizeof line, "id: %s\n", w.id);
        dbuf_add(&b, line, strlen(line), 0);
    }
    if (w.wm[0]) {
        snprintf(line, sizeof line, "source: %s\n", w.wm);
        dbuf_add(&b, line, strlen(line), 0);
    }
    if (w.have_geom) {
        snprintf(line, sizeof line, "geometry: x=%d y=%d %dx%d\n",
                 w.x, w.y, w.w, w.h);
        dbuf_add(&b, line, strlen(line), 0);
    }
    if (!b.p) { *out = strdup("ERROR: out of memory"); return -1; }
    trim_tail(b.p);
    *out = b.p;
    return 0;
}

// Capture the focused window when the desktop lets us; otherwise fall back to
// the whole desktop and say so in *err with *fell_back set.
int agent_desktop_capture_active(const char *path, int *fell_back, char **err) {
    if (fell_back) *fell_back = 0;
    if (err) *err = NULL;
    if (!path || !*path) {
        if (err) *err = strdup("empty screenshot path");
        return -1;
    }
#if defined(_WIN32)
    if (agent_capture_windows(path, 1) == 0 && file_ok(path)) return 0;
    if (err) *err = strdup("could not capture the foreground window "
                           "(is an interactive desktop session running?)");
    return -1;
#endif
    ActiveWin w;
    int have = active_info(&w);
    char *p = (char *)path;

    // Hyprland: grim can crop to the exact focused-window rectangle.
    if (have && !strcmp(w.wm, "hyprland") && w.have_geom &&
        w.w > 0 && w.h > 0 && have_exe("grim")) {
        char geo[64];
        snprintf(geo, sizeof geo, "%d,%d %dx%d", w.x, w.y, w.w, w.h);
        char *av[] = { "grim", "-g", geo, p, NULL };
        if (run_simple(av, 10000) == 0 && file_ok(path)) return 0;
        kl_file_remove(path, NULL, 0);
    }
    // GNOME / KDE Wayland helpers can capture the focused window themselves.
    if (have_exe("gnome-screenshot")) {
        char *av[] = { "gnome-screenshot", "-w", "-f", p, NULL };
        if (run_simple(av, 10000) == 0 && file_ok(path)) return 0;
        kl_file_remove(path, NULL, 0);
    }
    if (have_exe("spectacle")) {
        char *av[] = { "spectacle", "-a", "-b", "-n", "-o", p, NULL };
        if (run_simple(av, 15000) == 0 && file_ok(path)) return 0;
        kl_file_remove(path, NULL, 0);
    }
    // X11: capture the active window id directly (or the focused window via
    // scrot when only that is installed).
    if (have && !strcmp(w.wm, "x11") && w.id[0]) {
        if (have_exe("import")) {
            char *av[] = { "import", "-window", w.id, p, NULL };
            if (run_simple(av, 10000) == 0 && file_ok(path)) return 0;
            kl_file_remove(path, NULL, 0);
        }
        if (have_exe("maim")) {
            char *av[] = { "maim", "-i", w.id, p, NULL };
            if (run_simple(av, 10000) == 0 && file_ok(path)) return 0;
            kl_file_remove(path, NULL, 0);
        }
        if (have_exe("scrot")) {
            char *av[] = { "scrot", "-u", "-o", p, NULL };
            if (run_simple(av, 10000) == 0 && file_ok(path)) return 0;
            kl_file_remove(path, NULL, 0);
        }
    }
    char *why = NULL;
    if (agent_capture_desktop(path) == 0 && file_ok(path)) {
        if (fell_back) *fell_back = 1;
        if (err) *err = strdup("active-window capture is not supported by this "
                               "desktop; captured the full desktop instead");
        return 0;
    }
    if (err) {
        *err = why ? why : strdup("no active-window or desktop capture backend worked "
                                  "(install grim, gnome-screenshot, spectacle, "
                                  "xdotool+import/maim/scrot, or python3-gi for the GNOME portal)");
    }
    return -1;
}

// ---- clipboard -------------------------------------------------------------

static const int CLIP_MAX = 64 * 1024;

int agent_desktop_clipboard_read(char **out) {
    if (!out) return -1;
    *out = NULL;
#if defined(_WIN32)
    if (win_clipboard_open() != 0) {
        *out = strdup("ERROR: could not open the Windows clipboard");
        return -1;
    }
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    if (!h) {
        CloseClipboard();
        *out = strdup("ERROR: the Windows clipboard has no text");
        return -1;
    }
    wchar_t *w = (wchar_t *)GlobalLock(h);
    if (!w) {
        CloseClipboard();
        *out = strdup("ERROR: could not lock the Windows clipboard data");
        return -1;
    }
    int need = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (need <= 0 || (size_t)(need - 1) > (size_t)CLIP_MAX) {
        GlobalUnlock(h);
        CloseClipboard();
        *out = strdup(need <= 0
            ? "ERROR: could not convert Windows clipboard text"
            : "ERROR: clipboard text is too large (limit 64 KiB)");
        return -1;
    }
    char *text = malloc((size_t)need);
    if (!text) {
        GlobalUnlock(h);
        CloseClipboard();
        *out = strdup("ERROR: out of memory");
        return -1;
    }
    int got = WideCharToMultiByte(CP_UTF8, 0, w, -1, text, need, NULL, NULL);
    GlobalUnlock(h);
    CloseClipboard();
    if (got != need) {
        free(text);
        *out = strdup("ERROR: could not convert Windows clipboard text");
        return -1;
    }
    *out = text;
    return 0;
#endif
    int tried = 0;
    if (has_wayland() && have_exe("wl-paste")) {
        tried++;
        char *av[] = { "wl-paste", "--no-newline", NULL };
        if (run_argv(av, NULL, 0, 2000, out, (size_t)CLIP_MAX) == 0) return 0;
    }
    if (have_exe("xclip")) {
        tried++;
        char *av[] = { "xclip", "-selection", "clipboard", "-o", NULL };
        if (run_argv(av, NULL, 0, 2000, out, (size_t)CLIP_MAX) == 0) return 0;
    }
    if (have_exe("xsel")) {
        tried++;
        char *av[] = { "xsel", "--clipboard", "--output", NULL };
        if (run_argv(av, NULL, 0, 2000, out, (size_t)CLIP_MAX) == 0) return 0;
    }
    if (!has_wayland() && have_exe("wl-paste")) {
        tried++;
        char *av[] = { "wl-paste", "--no-newline", NULL };
        if (run_argv(av, NULL, 0, 2000, out, (size_t)CLIP_MAX) == 0) return 0;
    }
    if (out) {
        *out = tried
            ? strdup("ERROR: could not read the clipboard (no selection or the helper failed)")
            : strdup("ERROR: no clipboard reader available (install wl-clipboard, xclip or xsel)");
    }
    return -1;
}

int agent_desktop_clipboard_write(const char *text, char **err) {
    if (err) *err = NULL;
    if (!text) text = "";
    size_t n = strlen(text);
    if (n > 256 * 1024) {
        if (err) *err = strdup("clipboard text is too large (limit 256 KiB)");
        return -1;
    }
#if defined(_WIN32)
    int wlen = n ? MultiByteToWideChar(CP_UTF8, 0, text, (int)n, NULL, 0)
                 : 0;
    if (n && wlen <= 0) {
        if (err) *err = strdup("clipboard text is not valid UTF-8");
        return -1;
    }
    size_t bytes = ((size_t)wlen + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!mem) {
        if (err) *err = strdup("out of memory");
        return -1;
    }
    wchar_t *dst = (wchar_t *)GlobalLock(mem);
    if (!dst) {
        GlobalFree(mem);
        if (err) *err = strdup("could not allocate Windows clipboard memory");
        return -1;
    }
    if (n && MultiByteToWideChar(CP_UTF8, 0, text, (int)n, dst, wlen) != wlen) {
        GlobalUnlock(mem);
        GlobalFree(mem);
        if (err) *err = strdup("could not convert clipboard text");
        return -1;
    }
    dst[wlen] = 0;
    GlobalUnlock(mem);
    if (win_clipboard_open() != 0) {
        GlobalFree(mem);
        if (err) *err = strdup("could not open the Windows clipboard");
        return -1;
    }
    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, mem)) {
        CloseClipboard();
        GlobalFree(mem);
        if (err) *err = strdup("could not write the Windows clipboard");
        return -1;
    }
    CloseClipboard();
    return 0;
#endif
    int tried = 0;
    if (has_wayland() && have_exe("wl-copy")) {
        tried++;
        char *av[] = { "wl-copy", NULL };
        if (run_argv(av, text, n, 3000, NULL, 0) == 0) return 0;
    }
    if (have_exe("xclip")) {
        tried++;
        char *av[] = { "xclip", "-selection", "clipboard", "-in", NULL };
        if (run_argv(av, text, n, 3000, NULL, 0) == 0) return 0;
    }
    if (have_exe("xsel")) {
        tried++;
        char *av[] = { "xsel", "--clipboard", "--input", NULL };
        if (run_argv(av, text, n, 3000, NULL, 0) == 0) return 0;
    }
    if (!has_wayland() && have_exe("wl-copy")) {
        tried++;
        char *av[] = { "wl-copy", NULL };
        if (run_argv(av, text, n, 3000, NULL, 0) == 0) return 0;
    }
    if (err) {
        *err = tried
            ? strdup("clipboard writer failed (is a graphical session running?)")
            : strdup("no clipboard writer available (install wl-clipboard, xclip or xsel)");
    }
    return -1;
}

// ---- keyboard input --------------------------------------------------------

#if defined(_WIN32)
static int win_send_vk(WORD vk, int down, int ext) {
    INPUT in;
    memset(&in, 0, sizeof in);
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = (WORD)MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    in.ki.dwFlags = (down ? 0 : KEYEVENTF_KEYUP) |
                    (ext ? KEYEVENTF_EXTENDEDKEY : 0);
    return SendInput(1, &in, sizeof in) == 1;
}

static int win_send_unicode(wchar_t ch) {
    INPUT in[2];
    memset(in, 0, sizeof in);
    in[0].type = INPUT_KEYBOARD;
    in[0].ki.wScan = ch;
    in[0].ki.dwFlags = KEYEVENTF_UNICODE;
    in[1] = in[0];
    in[1].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
    return SendInput(2, in, sizeof in) == 2;
}

static int win_key_vk(const char *name, WORD *vk, int *ext, int *shift) {
    static const struct { const char *name; WORD vk; int ext; } keys[] = {
        { "Return", VK_RETURN, 0 }, { "Enter", VK_RETURN, 0 },
        { "Tab", VK_TAB, 0 }, { "Escape", VK_ESCAPE, 0 },
        { "Esc", VK_ESCAPE, 0 }, { "Space", VK_SPACE, 0 },
        { "BackSpace", VK_BACK, 0 }, { "Delete", VK_DELETE, 1 },
        { "Del", VK_DELETE, 1 }, { "Insert", VK_INSERT, 1 },
        { "Up", VK_UP, 1 }, { "Down", VK_DOWN, 1 },
        { "Left", VK_LEFT, 1 }, { "Right", VK_RIGHT, 1 },
        { "Home", VK_HOME, 1 }, { "End", VK_END, 1 },
        { "Page_Up", VK_PRIOR, 1 }, { "Page_Down", VK_NEXT, 1 },
        { "Prior", VK_PRIOR, 1 }, { "Next", VK_NEXT, 1 },
        { "Print", VK_SNAPSHOT, 1 }, { "Pause", VK_PAUSE, 0 },
        { "F1", VK_F1, 0 }, { "F2", VK_F2, 0 }, { "F3", VK_F3, 0 },
        { "F4", VK_F4, 0 }, { "F5", VK_F5, 0 }, { "F6", VK_F6, 0 },
        { "F7", VK_F7, 0 }, { "F8", VK_F8, 0 }, { "F9", VK_F9, 0 },
        { "F10", VK_F10, 0 }, { "F11", VK_F11, 0 }, { "F12", VK_F12, 0 },
    };
    *shift = 0;
    *ext = 0;
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        if (!strcasecmp(name, keys[i].name)) {
            *vk = keys[i].vk;
            *ext = keys[i].ext;
            return 1;
        }
    }
    if (strlen(name) == 1) {
        SHORT ks = VkKeyScanW((wchar_t)(unsigned char)name[0]);
        if (ks != -1) {
            *vk = (WORD)(ks & 0xff);
            *shift = (ks >> 8) & 1;
            if ((ks >> 8) & 6) return 0;  // ctrl/alt-altered chars not supported
            return 1;
        }
    }
    return 0;
}
#endif

int agent_desktop_type_text(const char *text, char **err) {
    if (err) *err = NULL;
    if (!text || !*text) {
        if (err) *err = strdup("nothing to type");
        return -1;
    }
    if (strlen(text) > 8192) {
        if (err) *err = strdup("text is too long to type (limit 8192 bytes)");
        return -1;
    }
#if defined(_WIN32)
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1,
                                   NULL, 0);
    if (wlen <= 0) {
        if (err) *err = strdup("text is not valid UTF-8");
        return -1;
    }
    wchar_t *wtxt = malloc((size_t)wlen * sizeof *wtxt);
    if (!wtxt) {
        if (err) *err = strdup("out of memory");
        return -1;
    }
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, wtxt,
                            wlen) != wlen) {
        free(wtxt);
        if (err) *err = strdup("could not convert text to UTF-16");
        return -1;
    }
    int ok = 1;
    for (int i = 0; wtxt[i] && ok; i++) {
        wchar_t ch = wtxt[i];
        if (ch == L'\r' && wtxt[i + 1] == L'\n') continue;
        if (ch == L'\r' || ch == L'\n') {
            ok = win_send_vk(VK_RETURN, 1, 0) && win_send_vk(VK_RETURN, 0, 0);
        } else if (ch == L'\t') {
            ok = win_send_vk(VK_TAB, 1, 0) && win_send_vk(VK_TAB, 0, 0);
        } else {
            ok = win_send_unicode(ch);
        }
        if ((i & 31) == 31) Sleep(1);
    }
    free(wtxt);
    if (!ok) {
        if (err) *err = strdup("could not inject keyboard input (is an "
                               "interactive desktop session running?)");
        return -1;
    }
    return 0;
#endif
    int tried = 0;
    if (has_wayland() && have_exe("wtype")) {
        tried++;
        char *av[] = { "wtype", "--", (char *)text, NULL };
        if (run_simple(av, 15000) == 0) return 0;
    }
    if (have_exe("xdotool")) {
        tried++;
        char *av[] = { "xdotool", "type", "--delay", "12", "--", (char *)text, NULL };
        if (run_simple(av, 15000) == 0) return 0;
    }
    if (have_exe("ydotool")) {
        tried++;
        char *av[] = { "ydotool", "type", (char *)text, NULL };
        if (run_simple(av, 15000) == 0) return 0;
    }
    if (err) {
        *err = tried
            ? strdup("typing failed (the helper could not reach the focused window)")
            : strdup("no keyboard injection tool available (install wtype, xdotool or ydotool)");
    }
    return -1;
}

static int key_name_ok(const char *s) {
    if (!s || !*s) return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (!isalnum(*p) && *p != '_' && *p != '-' && *p != '.') return 0;
    return 1;
}

static const char *wtype_mod(const char *tok) {
    if (!strcasecmp(tok, "ctrl") || !strcasecmp(tok, "control")) return "ctrl";
    if (!strcasecmp(tok, "alt")) return "alt";
    if (!strcasecmp(tok, "shift")) return "shift";
    if (!strcasecmp(tok, "super") || !strcasecmp(tok, "win") ||
        !strcasecmp(tok, "meta") || !strcasecmp(tok, "logo")) return "logo";
    return NULL;
}

int agent_desktop_press_key(const char *combo, char **err) {
    if (err) *err = NULL;
    if (!combo || !*combo || strlen(combo) > 64) {
        if (err) *err = strdup("bad key combo");
        return -1;
    }
    // Split on '+': ctrl+shift+t, Return, alt+Tab.
    char buf[96];
    snprintf(buf, sizeof buf, "%s", combo);
    char *parts[8];
    int np = 0, too_many = 0;
    char *p = buf;
    for (;;) {
        if (np >= 7) { too_many = 1; break; }
        parts[np++] = p;
        char *plus = strchr(p, '+');
        if (!plus) break;
        *plus = 0;
        p = plus + 1;
    }
    if (too_many || np == 0 || !key_name_ok(parts[np - 1])) {
        if (err) *err = strdup("bad key combo: expected Return, ctrl+l, alt+Tab, ...");
        return -1;
    }
    const char *mods[7];
    int nm = 0;
    for (int i = 0; i < np - 1; i++) {
        if (!key_name_ok(parts[i])) {
            if (err) *err = strdup("bad key modifier");
            return -1;
        }
        const char *wm = wtype_mod(parts[i]);
        if (!wm) {
            if (err) *err = strdup("unsupported modifier (use ctrl, alt, shift, super)");
            return -1;
        }
        mods[nm++] = wm;
    }
#if defined(_WIN32)
    static const struct { const char *name; WORD vk; } modvk[] = {
        { "ctrl", VK_CONTROL }, { "alt", VK_MENU },
        { "shift", VK_SHIFT }, { "logo", VK_LWIN },
    };
    WORD mvk[7];
    WORD kvk = 0;
    int kext = 0, kshift = 0;
    if (!win_key_vk(parts[np - 1], &kvk, &kext, &kshift)) {
        if (err) *err = kl_asprintf("unsupported key \"%s\"", parts[np - 1]);
        return -1;
    }
    int have_shift = 0;
    for (int i = 0; i < nm; i++) {
        mvk[i] = 0;
        for (size_t k = 0; k < sizeof modvk / sizeof modvk[0]; k++)
            if (!strcasecmp(mods[i], modvk[k].name)) mvk[i] = modvk[k].vk;
        if (mvk[i] == VK_SHIFT) have_shift = 1;
        if (!mvk[i] || !win_send_vk(mvk[i], 1, 0)) {
            for (int j = i - 1; j >= 0; j--) win_send_vk(mvk[j], 0, 0);
            if (err) *err = strdup("could not inject keyboard input (is an "
                                   "interactive desktop session running?)");
            return -1;
        }
    }
    if (kshift && !have_shift) win_send_vk(VK_SHIFT, 1, 0);
    int ok = win_send_vk(kvk, 1, kext) && win_send_vk(kvk, 0, kext);
    if (kshift && !have_shift) win_send_vk(VK_SHIFT, 0, 0);
    for (int i = nm - 1; i >= 0; i--) win_send_vk(mvk[i], 0, 0);
    if (!ok) {
        if (err) *err = strdup("could not inject keyboard input (is an "
                               "interactive desktop session running?)");
        return -1;
    }
    return 0;
#endif
    int tried = 0;
    if (has_wayland() && have_exe("wtype")) {
        tried++;
        char *av[32];
        int n = 0;
        av[n++] = "wtype";
        for (int i = 0; i < nm; i++) {
            av[n++] = "-M";
            av[n++] = (char *)mods[i];
        }
        av[n++] = "-k";
        av[n++] = parts[np - 1];
        for (int i = nm - 1; i >= 0; i--) {
            av[n++] = "-m";
            av[n++] = (char *)mods[i];
        }
        av[n] = NULL;
        if (run_simple(av, 5000) == 0) return 0;
    }
    if (have_exe("xdotool")) {
        tried++;
        char *av[] = { "xdotool", "key", (char *)combo, NULL };
        if (run_simple(av, 5000) == 0) return 0;
    }
    if (have_exe("ydotool")) {
        tried++;
        char *av[] = { "ydotool", "key", (char *)combo, NULL };
        if (run_simple(av, 5000) == 0) return 0;
    }
    if (err) {
        *err = tried
            ? strdup("key press failed (the helper could not reach the focused window)")
            : strdup("no keyboard injection tool available (install wtype, xdotool or ydotool)");
    }
    return -1;
}

// ---- open ------------------------------------------------------------------

// Open a URL, file or directory in the desktop's default application. No
// shell is involved; the target is passed as a single argv entry.
int agent_desktop_open(const char *target, char **err) {
    if (err) *err = NULL;
    if (!target || !*target) {
        if (err) *err = strdup("open needs a non-empty target");
        return -1;
    }
    if (target[0] == '-') {
        if (err) *err = strdup("open target must not start with '-'");
        return -1;
    }
#if defined(_WIN32)
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, target, -1,
                                   NULL, 0);
    if (wlen <= 0) {
        if (err) *err = strdup("open target is not valid UTF-8");
        return -1;
    }
    wchar_t *wtarget = malloc((size_t)wlen * sizeof *wtarget);
    if (!wtarget) {
        if (err) *err = strdup("out of memory");
        return -1;
    }
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, target, -1, wtarget,
                            wlen) != wlen) {
        free(wtarget);
        if (err) *err = strdup("could not convert open target to UTF-16");
        return -1;
    }
    HINSTANCE sr = ShellExecuteW(NULL, L"open", wtarget, NULL, NULL,
                                 SW_SHOWNORMAL);
    free(wtarget);
    if ((INT_PTR)sr <= 32) {
        if (err) *err = kl_asprintf("could not open %s (Windows error %ld)",
                                    target, (long)(INT_PTR)sr);
        return -1;
    }
    return 0;
#endif
    char *av[4];
    int n = 0;
    if (have_exe("xdg-open")) {
        av[n++] = "xdg-open";
        av[n++] = (char *)target;
    } else if (have_exe("gio")) {
        av[n++] = "gio";
        av[n++] = "open";
        av[n++] = (char *)target;
    } else {
        if (err) *err = strdup("no desktop opener available "
                               "(install xdg-utils for xdg-open or gio)");
        return -1;
    }
    av[n] = NULL;
    if (run_simple(av, 8000) != 0) {
        if (err) *err = kl_asprintf("could not open %s (is a graphical session running?)",
                                    target);
        return -1;
    }
    return 0;
}

// ---- volume ----------------------------------------------------------------

#if !defined(_WIN32)
static int vol_get_wp(int *pct, int *muted, char **err) {
    char *r = NULL;
    char *av[] = { "wpctl", "get-volume", "@DEFAULT_AUDIO_SINK@", NULL };
    if (run_argv(av, NULL, 0, 1500, &r, 256) != 0 || !r) {
        if (err) *err = strdup("wpctl get-volume failed (is PipeWire running?)");
        free(r);
        return -1;
    }
    float v = -1.0f;
    if (sscanf(r, "Volume: %f", &v) != 1 || v < 0.0f) {
        trim_tail(r);
        if (err) *err = kl_asprintf("unexpected wpctl output: %s", r);
        free(r);
        return -1;
    }
    int m = strstr(r, "MUTED") != NULL;
    int p = (int)(v * 100.0f + 0.5f);
    if (p < 0) p = 0;
    if (p > 100) p = 100;
    *pct = p;
    *muted = m;
    free(r);
    return 0;
}

static int vol_get_pa(int *pct, int *muted, char **err) {
    char *r = NULL;
    char *av[] = { "pactl", "get-sink-volume", "@DEFAULT_SINK@", NULL };
    if (run_argv(av, NULL, 0, 1500, &r, 512) != 0 || !r) {
        if (err) *err = strdup("pactl get-sink-volume failed (is PulseAudio/PipeWire running?)");
        free(r);
        return -1;
    }
    int p = -1;
    for (char *q = strchr(r, '%'); q; q = strchr(q + 1, '%')) {
        char *b = q;
        while (b > r && isdigit((unsigned char)b[-1])) b--;
        if (b < q) { p = (int)strtol(b, NULL, 10); break; }
    }
    free(r);
    if (p < 0) {
        if (err) *err = strdup("unexpected pactl volume output");
        return -1;
    }
    if (p > 100) p = 100;
    char *m = NULL;
    char *avm[] = { "pactl", "get-sink-mute", "@DEFAULT_SINK@", NULL };
    int mu = 0;
    if (run_argv(avm, NULL, 0, 1500, &m, 128) == 0 && m)
        mu = strstr(m, "yes") != NULL;
    free(m);
    *pct = p;
    *muted = mu;
    return 0;
}

#endif
#if defined(_WIN32)
typedef struct {
    IMMDeviceEnumerator *en;
    IAudioEndpointVolume *ep;
    int com_init;
} WinVol;

static void win_vol_close(WinVol *v) {
    if (v->ep) v->ep->lpVtbl->Release(v->ep);
    if (v->en) v->en->lpVtbl->Release(v->en);
    if (v->com_init) CoUninitialize();
    memset(v, 0, sizeof *v);
}

// Open the default render endpoint and its master volume interface.
static int win_vol_open(WinVol *v) {
    static const CLSID clsid_mmde = {
        0xbcde0395, 0xe52f, 0x467c,
        { 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e }
    };
    static const IID iid_en = {
        0xa95664d2, 0x9614, 0x4f35,
        { 0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6 }
    };
    static const IID iid_ep = {
        0x5cdf2c82, 0x841e, 0x4546,
        { 0x97, 0x22, 0x0c, 0xf7, 0x40, 0x78, 0x22, 0x9a }
    };
    memset(v, 0, sizeof *v);
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (hr == S_OK || hr == S_FALSE) v->com_init = 1;
    else if (hr != RPC_E_CHANGED_MODE) return -1;
    hr = CoCreateInstance(&clsid_mmde, NULL, CLSCTX_ALL, &iid_en,
                          (void **)&v->en);
    if (FAILED(hr) || !v->en) { win_vol_close(v); return -1; }
    IMMDevice *dev = NULL;
    hr = v->en->lpVtbl->GetDefaultAudioEndpoint(v->en, eRender, eConsole, &dev);
    if (FAILED(hr) || !dev) { win_vol_close(v); return -1; }
    hr = dev->lpVtbl->Activate(dev, &iid_ep, CLSCTX_ALL, NULL,
                               (void **)&v->ep);
    dev->lpVtbl->Release(dev);
    if (FAILED(hr) || !v->ep) { win_vol_close(v); return -1; }
    return 0;
}
#endif

// Read or change the default audio output volume. Uses Core Audio on Windows,
// wpctl (PipeWire) when present, otherwise pactl (PulseAudio). The result is
// a short status line in *out; *err carries a concrete reason on failure.
int agent_desktop_volume(const char *action, int percent, int step,
                         char **out, char **err) {
    if (out) *out = NULL;
    if (err) *err = NULL;
    if (!action || !*action) action = "get";
    int wp = have_exe("wpctl"), pa = !wp && have_exe("pactl");
#if !defined(_WIN32)
    if (!wp && !pa) {
        if (err) *err = strdup("no volume backend available (install wpctl "
                               "from WirePlumber or pactl from PulseAudio)");
        return -1;
    }
#else
    (void)wp;
    (void)pa;
#endif
    int mode = 0;   // 0 get, 1 set, 2 step, 3 mute family
    if (!strcmp(action, "get")) {
        mode = 0;
    } else if (!strcmp(action, "set")) {
        if (percent < 0 || percent > 100) {
            if (err) *err = strdup("volume set needs percent 0..100");
            return -1;
        }
        mode = 1;
    } else if (!strcmp(action, "up") || !strcmp(action, "down")) {
        if (step < 1 || step > 100) {
            if (err) *err = strdup("volume step must be 1..100");
            return -1;
        }
        mode = 2;
    } else if (!strcmp(action, "mute") || !strcmp(action, "unmute") ||
               !strcmp(action, "toggle")) {
        mode = 3;
    } else {
        if (err) *err = kl_asprintf("unsupported volume action \"%s\" "
                                    "(use get, set, up, down, mute, unmute or toggle)",
                                    action);
        return -1;
    }
#if defined(_WIN32)
    {
        (void)wp; (void)pa;
        WinVol wv;
        if (win_vol_open(&wv) != 0) {
            if (err) *err = strdup("could not open the default Windows audio "
                                   "output (is an audio device present?)");
            return -1;
        }
        HRESULT hr = S_OK;
        float win_level = 0.0f;
        BOOL win_mute = FALSE;
        if (mode) {
            hr = wv.ep->lpVtbl->GetMasterVolumeLevelScalar(wv.ep, &win_level);
            if (SUCCEEDED(hr))
                hr = wv.ep->lpVtbl->GetMute(wv.ep, &win_mute);
        }
        if (SUCCEEDED(hr) && mode == 1) {
            win_level = (float)percent / 100.0f;
            if (win_level < 0.0f) win_level = 0.0f;
            if (win_level > 1.0f) win_level = 1.0f;
            hr = wv.ep->lpVtbl->SetMasterVolumeLevelScalar(wv.ep, win_level, NULL);
        } else if (SUCCEEDED(hr) && mode == 2) {
            float delta = (float)step / 100.0f;
            win_level += action[0] == 'u' ? delta : -delta;
            if (win_level < 0.0f) win_level = 0.0f;
            if (win_level > 1.0f) win_level = 1.0f;
            hr = wv.ep->lpVtbl->SetMasterVolumeLevelScalar(wv.ep, win_level, NULL);
        } else if (SUCCEEDED(hr) && mode == 3) {
            BOOL want = !strcmp(action, "mute") ? TRUE :
                        !strcmp(action, "unmute") ? FALSE : !win_mute;
            hr = wv.ep->lpVtbl->SetMute(wv.ep, want, NULL);
        }
        if (SUCCEEDED(hr)) {
            hr = wv.ep->lpVtbl->GetMasterVolumeLevelScalar(wv.ep, &win_level);
            if (SUCCEEDED(hr))
                hr = wv.ep->lpVtbl->GetMute(wv.ep, &win_mute);
        }
        win_vol_close(&wv);
        if (FAILED(hr)) {
            if (err) *err = kl_asprintf("Windows audio volume %s failed "
                                        "(HRESULT 0x%08lx)",
                                        mode ? action : "get",
                                        (unsigned long)hr);
            return -1;
        }
        int win_pct = (int)(win_level * 100.0f + 0.5f);
        if (win_pct < 0) win_pct = 0;
        if (win_pct > 100) win_pct = 100;
        if (out)
            *out = kl_asprintf("Volume: %d%%%s", win_pct,
                               win_mute ? " (muted)" : " (unmuted)");
        return 0;
    }
#else
    if (mode && wp) {
        char val[32];
        int rc;
        if (mode == 1) {
            snprintf(val, sizeof val, "%d%%", percent);
            char *av[] = { "wpctl", "set-volume", "--limit", "1.0",
                           "@DEFAULT_AUDIO_SINK@", val, NULL };
            rc = run_simple(av, 2000);
        } else if (mode == 2) {
            snprintf(val, sizeof val, "%d%%%s", step, action[0] == 'u' ? "+" : "-");
            char *av[] = { "wpctl", "set-volume", "--limit", "1.0",
                           "@DEFAULT_AUDIO_SINK@", val, NULL };
            rc = run_simple(av, 2000);
        } else {
            char *arg = (char *)(!strcmp(action, "mute") ? "1" :
                                 !strcmp(action, "unmute") ? "0" : "toggle");
            char *av[] = { "wpctl", "set-mute", "@DEFAULT_AUDIO_SINK@", arg, NULL };
            rc = run_simple(av, 2000);
        }
        if (rc != 0) {
            if (err) *err = kl_asprintf("wpctl %s failed", action);
            return -1;
        }
    } else if (mode && pa) {
        char val[32];
        int rc;
        if (mode == 1) {
            snprintf(val, sizeof val, "%d%%", percent);
            char *av[] = { "pactl", "set-sink-volume", "@DEFAULT_SINK@", val, NULL };
            rc = run_simple(av, 2000);
        } else if (mode == 2) {
            snprintf(val, sizeof val, "%s%d%%", action[0] == 'u' ? "+" : "-", step);
            char *av[] = { "pactl", "set-sink-volume", "@DEFAULT_SINK@", val, NULL };
            rc = run_simple(av, 2000);
        } else {
            char *arg = (char *)(!strcmp(action, "mute") ? "1" :
                                 !strcmp(action, "unmute") ? "0" : "toggle");
            char *av[] = { "pactl", "set-sink-mute", "@DEFAULT_SINK@", arg, NULL };
            rc = run_simple(av, 2000);
        }
        if (rc != 0) {
            if (err) *err = kl_asprintf("pactl %s failed", action);
            return -1;
        }
    }
    int pct = 0, muted = 0;
    char *gerr = NULL;
    int gr = wp ? vol_get_wp(&pct, &muted, &gerr) : vol_get_pa(&pct, &muted, &gerr);
    if (gr != 0) {
        free(gerr);
        if (!mode) {
            if (err) *err = strdup("could not read the current volume");
            return -1;
        }
        if (out) *out = strdup("Volume updated.");
        return 0;
    }
    if (out)
        *out = kl_asprintf("Volume: %d%%%s", pct, muted ? " (muted)" : " (unmuted)");
    return 0;
#endif
}

// ---- window management -----------------------------------------------------

typedef struct {
    char addr[48];
    char cls[160];
    char title[320];
} WinEntry;

// Parse one JSON string at *p == '"'; *after (optional) receives the pointer
// just past the closing quote.
static int json_read_string_at(const char *p, char *out, size_t cap,
                               const char **after) {
    if (!p || *p != '"') return 0;
    p++;
    size_t n = 0;
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\' && *p) {
            char e = *p++;
            if (e == 'n') c = '\n';
            else if (e == 't') c = '\t';
            else if (e == 'r') c = '\r';
            else c = e;
        }
        if (n + 1 < cap) out[n++] = c;
    }
    if (*p != '"') return 0;
    out[n] = 0;
    if (after) *after = p + 1;
    return 1;
}

// Find "key": "string" inside [start, end); strstr may run past end safely
// because the whole JSON buffer is NUL-terminated.
static int json_find_string_in(const char *start, const char *end,
                               const char *key, char *out, size_t cap) {
    char pat[64];
    if (snprintf(pat, sizeof pat, "\"%s\":", key) >= (int)sizeof pat) return 0;
    size_t pl = strlen(pat);
    const char *p = start;
    while (p && p < end) {
        const char *hit = strstr(p, pat);
        if (!hit || hit >= end) return 0;
        const char *v = hit + pl;
        while (v < end && (*v == ' ' || *v == '\t' || *v == '\n' || *v == '\r'))
            v++;
        if (v < end && *v == '"' && json_read_string_at(v, out, cap, NULL))
            return 1;
        p = hit + pl;
    }
    return 0;
}

static int has_ci(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return 0;
    size_t nl = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
            i++;
        if (i == nl) return 1;
    }
    return 0;
}

static void win_push(WinEntry **arr, int *count, int *cap, const WinEntry *e) {
    if (*count >= *cap) {
        int nc = *cap ? *cap * 2 : 8;
        WinEntry *na = realloc(*arr, (size_t)nc * sizeof *na);
        if (!na) return;
        *arr = na;
        *cap = nc;
    }
    (*arr)[(*count)++] = *e;
}

#if defined(_WIN32)
typedef struct {
    WinEntry *ws;
    int n, cap;
} WinEnum;

static BOOL CALLBACK win32_enum_proc(HWND h, LPARAM lp) {
    WinEnum *e = (WinEnum *)lp;
    if (e->n >= 200) return FALSE;
    if (!IsWindowVisible(h)) return TRUE;
    if (GetWindowLongW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) return TRUE;
    wchar_t wt[512] = L"", wc[256] = L"";
    int tl = GetWindowTextW(h, wt, 512);
    int cl = GetClassNameW(h, wc, 256);
    if (tl <= 0 && cl <= 0) return TRUE;
    WinEntry w;
    memset(&w, 0, sizeof w);
    snprintf(w.addr, sizeof w.addr, "%llx",
             (unsigned long long)(uintptr_t)h);
    if (tl > 0) win_w2u(wt, w.title, sizeof w.title);
    if (cl > 0) win_w2u(wc, w.cls, sizeof w.cls);
    if (!w.title[0] && !w.cls[0]) return TRUE;
    win_push(&e->ws, &e->n, &e->cap, &w);
    return TRUE;
}

static int win32_windows(WinEntry **out, int *count) {
    WinEnum e = { NULL, 0, 0 };
    EnumWindows(win32_enum_proc, (LPARAM)&e);
    *out = e.ws;
    *count = e.n;
    return 0;
}
#endif

static int hypr_windows(WinEntry **out, int *count) {
    *out = NULL;
    *count = 0;
    char *json = NULL;
    char *av[] = { "hyprctl", "clients", "-j", NULL };
    if (run_argv(av, NULL, 0, 1500, &json, 256 * 1024) != 0 || !json) {
        free(json);
        return -1;
    }
    int cap = 0;
    const char *cur = json;
    const char *end_all = json + strlen(json);
    for (;;) {
        const char *hit = strstr(cur, "\"address\":");
        if (!hit) break;
        const char *vp = hit + strlen("\"address\":");
        while (*vp == ' ' || *vp == '\t' || *vp == '\n' || *vp == '\r') vp++;
        WinEntry e;
        memset(&e, 0, sizeof e);
        const char *after = NULL;
        if (!json_read_string_at(vp, e.addr, sizeof e.addr, &after)) {
            cur = hit + 1;
            continue;
        }
        const char *next = strstr(after, "\"address\":");
        const char *seg_end = next ? next : end_all;
        if (!json_find_string_in(after, seg_end, "class", e.cls, sizeof e.cls))
            e.cls[0] = 0;
        if (!json_find_string_in(after, seg_end, "title", e.title, sizeof e.title))
            e.title[0] = 0;
        if (e.addr[0] && (e.cls[0] || e.title[0]))
            win_push(out, count, &cap, &e);
        if (!next) break;
        cur = next;
    }
    free(json);
    return 0;
}

// Parse WM_CLASS from xprop output: WM_CLASS(STRING) = "instance", "Class".
static void parse_wm_class(const char *cls, char *out, size_t cap) {
    out[0] = 0;
    if (!cls) return;
    const char *q = strrchr(cls, '"');
    if (q && q > cls) {
        const char *p = q - 1;
        while (p > cls && *p != '"') p--;
        if (*p == '"' && q > p + 1) {
            size_t n = (size_t)(q - p - 1);
            if (n >= cap) n = cap - 1;
            memcpy(out, p + 1, n);
            out[n] = 0;
        }
    }
}

static int x11_windows(WinEntry **out, int *count) {
    *out = NULL;
    *count = 0;
    char *ids = NULL;
    char *av[] = { "xdotool", "search", "--onlyvisible", "--name", ".*", NULL };
    if (run_argv(av, NULL, 0, 2000, &ids, 64 * 1024) != 0 || !ids) {
        free(ids);
        return 0;
    }
    int cap = 0;
    char *save = ids;
    while (save && *save) {
        char *nl = strchr(save, '\n');
        if (nl) *nl = 0;
        char *id = save;
        while (*id == ' ' || *id == '\t' || *id == '\r') id++;
        size_t idn = strlen(id);
        while (idn && (id[idn - 1] == ' ' || id[idn - 1] == '\t' ||
                       id[idn - 1] == '\r'))
            id[--idn] = 0;
        int numeric = idn > 0;
        for (size_t i = 0; i < idn; i++)
            if (!isdigit((unsigned char)id[i])) { numeric = 0; break; }
        if (numeric) {
            WinEntry e;
            memset(&e, 0, sizeof e);
            snprintf(e.addr, sizeof e.addr, "%s", id);
            char *title = NULL;
            char *avt[] = { "xdotool", "getwindowname", id, NULL };
            if (run_argv(avt, NULL, 0, 1000, &title, 1024) == 0 && title) {
                trim_tail(title);
                snprintf(e.title, sizeof e.title, "%s", title);
            }
            free(title);
            if (have_exe("xprop")) {
                char *cls = NULL;
                char *avc[] = { "xprop", "-id", id, "WM_CLASS", NULL };
                if (run_argv(avc, NULL, 0, 1000, &cls, 1024) == 0 && cls)
                    parse_wm_class(cls, e.cls, sizeof e.cls);
                free(cls);
            }
            if (e.title[0] || e.cls[0])
                win_push(out, count, &cap, &e);
        }
        if (!nl) break;
        save = nl + 1;
    }
    free(ids);
    return 0;
}

static WinEntry *win_find(WinEntry *ws, int n, const char *match) {
    for (int i = 0; i < n; i++)
        if (has_ci(ws[i].title, match) || has_ci(ws[i].cls, match))
            return &ws[i];
    return NULL;
}

static void win_name(const WinEntry *w, char *out, size_t cap) {
    if (w->title[0]) snprintf(out, cap, "%s", w->title);
    else if (w->cls[0]) snprintf(out, cap, "%s", w->cls);
    else snprintf(out, cap, "%s", w->addr);
}

static char *win_list_text(const WinEntry *ws, int n, const char *backend) {
    (void)backend;
    if (n <= 0) return strdup("No windows are open.");
    DBuf b = {0};
    char line[640];
    int lim = n > 100 ? 100 : n;
    for (int i = 0; i < lim; i++) {
        snprintf(line, sizeof line, "- %s [%s] (%s)\n",
                 ws[i].title[0] ? ws[i].title : "(untitled)",
                 ws[i].cls[0] ? ws[i].cls : "?",
                 ws[i].addr);
        dbuf_add(&b, line, strlen(line), 64 * 1024);
    }
    if (n > lim) {
        snprintf(line, sizeof line, "... and %d more\n", n - lim);
        dbuf_add(&b, line, strlen(line), 0);
    }
    if (!b.p) return strdup("ERROR: out of memory");
    trim_tail(b.p);
    return b.p;
}

static int hypr_dispatch(const char *dispatcher, const char *arg, char **err) {
    char *av[5];
    int n = 0;
    av[n++] = "hyprctl";
    av[n++] = "dispatch";
    av[n++] = (char *)dispatcher;
    if (arg && *arg) av[n++] = (char *)arg;
    av[n] = NULL;
    if (run_simple(av, 2000) != 0) {
        if (err) *err = kl_asprintf("hyprctl dispatch %s%s%s failed",
                                    dispatcher, arg && *arg ? " " : "",
                                    arg && *arg ? arg : "");
        return -1;
    }
    return 0;
}

// List, focus, cycle or close windows through Hyprland (hyprctl) or X11
// (xdotool/xprop). Every unsupported combination returns a concrete error.
int agent_desktop_window(const char *action, const char *match,
                         char **out, char **err) {
    if (out) *out = NULL;
    if (err) *err = NULL;
    if (!action || !*action) action = "list";
    if (!match) match = "";
    static const char *const actions[] = {
        "list", "focus", "next", "prev", "close"
    };
    int ok = 0;
    for (size_t i = 0; i < sizeof actions / sizeof actions[0]; i++)
        if (!strcmp(action, actions[i])) { ok = 1; break; }
    if (!ok) {
        if (err) *err = kl_asprintf("unsupported window action \"%s\" "
                                    "(use list, focus, next, prev or close)", action);
        return -1;
    }
    if (!strcmp(action, "focus") && !*match) {
        if (err) *err = strdup("window focus needs a non-empty \"match\"");
        return -1;
    }
#if defined(_WIN32)
    {
    if (!strcmp(action, "next") || !strcmp(action, "prev")) {
        WinEntry *ws = NULL;
        int n = 0;
        win32_windows(&ws, &n);
        if (n <= 0) {
            free(ws);
            if (err) *err = strdup("no windows to focus");
            return -1;
        }
        HWND cur = GetForegroundWindow();
        char cur_addr[48] = "";
        snprintf(cur_addr, sizeof cur_addr, "%llx",
                 (unsigned long long)(uintptr_t)cur);
        int idx = -1;
        for (int i = 0; i < n; i++)
            if (!strcmp(ws[i].addr, cur_addr)) { idx = i; break; }
        if (n == 1 && idx >= 0) {
            free(ws);
            if (err) *err = strdup("no other window to focus");
            return -1;
        }
        int is_next = !strcmp(action, "next");
        int target;
        if (idx < 0) target = is_next ? 0 : n - 1;
        else target = (idx + (is_next ? 1 : n - 1)) % n;
        char name[384];
        win_name(&ws[target], name, sizeof name);
        unsigned long long hv = 0;
        if (sscanf(ws[target].addr, "%llx", &hv) != 1) hv = 0;
        free(ws);
        HWND h = (HWND)(uintptr_t)hv;
        if (!h || !IsWindow(h)) {
            if (err) *err = kl_asprintf("window \"%s\" is gone", name);
            return -1;
        }
        if (IsIconic(h)) ShowWindow(h, SW_RESTORE);
        else ShowWindow(h, SW_SHOW);
        if (!SetForegroundWindow(h)) {
            if (err) *err = kl_asprintf("could not focus \"%s\"", name);
            return -1;
        }
        if (out)
            *out = kl_asprintf("Focused the %s window.",
                               is_next ? "next" : "previous");
        return 0;
    }
    if (!strcmp(action, "list")) {
        WinEntry *ws = NULL;
        int n = 0;
        win32_windows(&ws, &n);
        if (out) *out = win_list_text(ws, n, "win32");
        free(ws);
        return 0;
    }
    if (!strcmp(action, "close") && !*match) {
        HWND h = GetForegroundWindow();
        if (!h) {
            if (err) *err = strdup("no active window to close");
            return -1;
        }
        if (!PostMessageW(h, WM_CLOSE, 0, 0)) {
            if (err) *err = strdup("could not close the active window");
            return -1;
        }
        if (out) *out = strdup("Closed the active window.");
        return 0;
    }
    WinEntry *ws = NULL;
    int n = 0;
    win32_windows(&ws, &n);
    WinEntry *w = win_find(ws, n, match);
    if (!w) {
        if (err) *err = kl_asprintf("no window matching \"%s\"", match);
        free(ws);
        return -1;
    }
    char name[384];
    win_name(w, name, sizeof name);
    unsigned long long hv = 0;
    if (sscanf(w->addr, "%llx", &hv) != 1) hv = 0;
    free(ws);
    HWND h = (HWND)(uintptr_t)hv;
    if (!h || !IsWindow(h)) {
        if (err) *err = kl_asprintf("window \"%s\" is gone", name);
        return -1;
    }
    int is_focus = !strcmp(action, "focus");
    if (is_focus) {
        if (IsIconic(h)) ShowWindow(h, SW_RESTORE);
        else ShowWindow(h, SW_SHOW);
        if (!SetForegroundWindow(h)) {
            if (err) *err = kl_asprintf("could not focus \"%s\"", name);
            return -1;
        }
    } else if (!PostMessageW(h, WM_CLOSE, 0, 0)) {
        if (err) *err = kl_asprintf("could not close \"%s\"", name);
        return -1;
    }
    if (out)
        *out = kl_asprintf("%s %s.", is_focus ? "Focused" : "Closed", name);
    return 0;
    }
#endif
    int hypr = has_wayland() && have_exe("hyprctl");
    const char *disp = getenv("DISPLAY");
    int have_disp = disp && *disp;
    int x11 = !hypr && have_exe("xdotool") && have_disp;
    if (!hypr && !x11) {
        if (err) {
            if (!hypr && have_exe("xdotool") && !have_disp)
                *err = strdup("xdotool is installed but DISPLAY is not set "
                              "(no X11 session)");
            else
                *err = strdup("no window manager backend available "
                              "(install hyprctl for Hyprland or xdotool for X11)");
        }
        return -1;
    }
    if (hypr) {
        if (!strcmp(action, "next") || !strcmp(action, "prev")) {
            const char *arg = !strcmp(action, "prev") ? "prev" : NULL;
            char *e = NULL;
            if (hypr_dispatch("cyclenext", arg, &e) != 0) {
                if (err) *err = e ? e : strdup("hyprctl dispatch cyclenext failed");
                else free(e);
                return -1;
            }
            if (out) *out = kl_asprintf("Focused the %s window.",
                                        !strcmp(action, "prev") ? "previous" : "next");
            return 0;
        }
        if (!strcmp(action, "close") && !*match) {
            char *e = NULL;
            if (hypr_dispatch("killactive", NULL, &e) != 0) {
                if (err) *err = e ? e : strdup("hyprctl dispatch killactive failed");
                else free(e);
                return -1;
            }
            if (out) *out = strdup("Closed the active window.");
            return 0;
        }
        WinEntry *ws = NULL;
        int n = 0;
        if (hypr_windows(&ws, &n) != 0) {
            if (err) *err = strdup("hyprctl clients failed (is Hyprland running?)");
            return -1;
        }
        if (!strcmp(action, "list")) {
            if (out) *out = win_list_text(ws, n, "hyprland");
            free(ws);
            return 0;
        }
        WinEntry *w = win_find(ws, n, match);
        if (!w) {
            if (err) *err = kl_asprintf("no window matching \"%s\"", match);
            free(ws);
            return -1;
        }
        char name[384], arg[64];
        win_name(w, name, sizeof name);
        snprintf(arg, sizeof arg, "address:%s", w->addr);
        char *e = NULL;
        int is_focus = !strcmp(action, "focus");
        int rc = hypr_dispatch(is_focus ? "focuswindow" : "closewindow", arg, &e);
        if (rc != 0 && !is_focus) {
            // Older Hyprland without closewindow: focus the match, then kill it.
            free(e);
            e = NULL;
            rc = hypr_dispatch("focuswindow", arg, &e);
            if (rc == 0) rc = hypr_dispatch("killactive", NULL, &e);
        }
        free(ws);
        if (rc != 0) {
            if (err) *err = e ? e : strdup("hyprctl window action failed");
            else free(e);
            return -1;
        }
        free(e);
        if (out)
            *out = kl_asprintf("%s %s.", is_focus ? "Focused" : "Closed", name);
        return 0;
    }
    // X11 via xdotool.
    if (!strcmp(action, "next") || !strcmp(action, "prev")) {
        if (err) *err = strdup("window next/prev is not supported on X11 with "
                               "xdotool; use focus with a title match");
        return -1;
    }
    if (!strcmp(action, "list")) {
        WinEntry *ws = NULL;
        int n = 0;
        x11_windows(&ws, &n);
        if (out) *out = win_list_text(ws, n, "x11");
        free(ws);
        return 0;
    }
    if (!strcmp(action, "close") && !*match) {
        char *id = NULL;
        char *av1[] = { "xdotool", "getactivewindow", NULL };
        if (run_argv(av1, NULL, 0, 1500, &id, 128) != 0 || !id) {
            free(id);
            if (err) *err = strdup("xdotool getactivewindow failed");
            return -1;
        }
        trim_tail(id);
        if (!*id) {
            free(id);
            if (err) *err = strdup("no active window to close");
            return -1;
        }
        char *av2[] = { "xdotool", "windowclose", id, NULL };
        int rc = run_simple(av2, 2000);
        free(id);
        if (rc != 0) {
            if (err) *err = strdup("xdotool windowclose failed");
            return -1;
        }
        if (out) *out = strdup("Closed the active window.");
        return 0;
    }
    WinEntry *ws = NULL;
    int n = 0;
    x11_windows(&ws, &n);
    WinEntry *w = win_find(ws, n, match);
    if (!w) {
        if (err) *err = kl_asprintf("no window matching \"%s\"", match);
        free(ws);
        return -1;
    }
    char name[384], id[48];
    win_name(w, name, sizeof name);
    snprintf(id, sizeof id, "%s", w->addr);
    free(ws);
    int is_focus = !strcmp(action, "focus");
    char *av[] = { "xdotool", is_focus ? "windowactivate" : "windowclose",
                   id, NULL };
    if (run_simple(av, 2000) != 0) {
        if (err) *err = kl_asprintf("xdotool %s failed",
                                    is_focus ? "windowactivate" : "windowclose");
        return -1;
    }
    if (out)
        *out = kl_asprintf("%s %s.", is_focus ? "Focused" : "Closed", name);
    return 0;
}

// ---- notifications ---------------------------------------------------------

#if defined(_WIN32)
typedef struct {
    HWND hwnd;
} WinNotifyCleanup;

static DWORD WINAPI win_notify_cleanup(LPVOID arg) {
    WinNotifyCleanup *c = (WinNotifyCleanup *)arg;
    if (c) {
        Sleep(10000);
        NOTIFYICONDATAW nid;
        memset(&nid, 0, sizeof nid);
        nid.cbSize = sizeof nid;
        nid.hWnd = c->hwnd;
        nid.uID = 1;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        DestroyWindow(c->hwnd);
        free(c);
    }
    return 0;
}
#endif

// Show a desktop notification through Win32 Shell_NotifyIcon on Windows and
// notify-send on Linux. The title and body are passed as argv (after --),
// never through a shell. The title and body are
// passed as argv (after --), never through a shell.
int agent_desktop_notify(const char *title, const char *body, char **err) {
    if (err) *err = NULL;
    if (!body || !*body) {
        if (err) *err = strdup("notify needs a non-empty body");
        return -1;
    }
    if (!title || !*title) title = "Kepler";
#if defined(_WIN32)
    {
        wchar_t win_wt[256], win_wb[1024];
        int win_tn = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, title, -1,
                                         win_wt, 256);
        int win_bn = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, body, -1,
                                         win_wb, 1024);
        if (win_tn <= 0 || win_bn <= 0) {
            if (err) *err = strdup("notification text is not valid UTF-8 or is too long");
            return -1;
        }
        WNDCLASSW win_wc;
        memset(&win_wc, 0, sizeof win_wc);
        win_wc.lpfnWndProc = DefWindowProcW;
        win_wc.hInstance = GetModuleHandleW(NULL);
        win_wc.lpszClassName = L"KeplerNotifyWindow";
        RegisterClassW(&win_wc);
        HWND win_hw = CreateWindowExW(0, win_wc.lpszClassName, L"Kepler",
                                      WS_OVERLAPPED, 0, 0, 0, 0, NULL, NULL,
                                      win_wc.hInstance, NULL);
        if (!win_hw) {
            if (err) *err = strdup("could not create the notification window");
            return -1;
        }
        NOTIFYICONDATAW win_nid;
        memset(&win_nid, 0, sizeof win_nid);
        win_nid.cbSize = sizeof win_nid;
        win_nid.hWnd = win_hw;
        win_nid.uID = 1;
        win_nid.uFlags = NIF_ICON | NIF_TIP;
        win_nid.hIcon = LoadIconW(NULL, MAKEINTRESOURCEW(32516));
        lstrcpynW(win_nid.szTip, L"Kepler", 64);
        if (!Shell_NotifyIconW(NIM_ADD, &win_nid)) {
            DestroyWindow(win_hw);
            if (err) *err = strdup("could not show a Windows notification "
                                   "(is Explorer running?)");
            return -1;
        }
        win_nid.uFlags = NIF_INFO;
        lstrcpynW(win_nid.szInfoTitle, win_wt, 64);
        lstrcpynW(win_nid.szInfo, win_wb, 256);
        win_nid.dwInfoFlags = NIIF_INFO;
        if (!Shell_NotifyIconW(NIM_MODIFY, &win_nid)) {
            NOTIFYICONDATAW win_del;
            memset(&win_del, 0, sizeof win_del);
            win_del.cbSize = sizeof win_del;
            win_del.hWnd = win_hw;
            win_del.uID = 1;
            Shell_NotifyIconW(NIM_DELETE, &win_del);
            DestroyWindow(win_hw);
            if (err) *err = strdup("could not show a Windows notification "
                                   "(is Explorer running?)");
            return -1;
        }
        WinNotifyCleanup *win_c = malloc(sizeof *win_c);
        if (win_c) {
            HANDLE th;
            win_c->hwnd = win_hw;
            th = CreateThread(NULL, 0, win_notify_cleanup, win_c, 0, NULL);
            if (th) CloseHandle(th);
            else {
                NOTIFYICONDATAW win_del;
                memset(&win_del, 0, sizeof win_del);
                win_del.cbSize = sizeof win_del;
                win_del.hWnd = win_hw;
                win_del.uID = 1;
                Shell_NotifyIconW(NIM_DELETE, &win_del);
                DestroyWindow(win_hw);
                free(win_c);
            }
        } else {
            NOTIFYICONDATAW win_del;
            memset(&win_del, 0, sizeof win_del);
            win_del.cbSize = sizeof win_del;
            win_del.hWnd = win_hw;
            win_del.uID = 1;
            Shell_NotifyIconW(NIM_DELETE, &win_del);
            DestroyWindow(win_hw);
        }
        return 0;
    }
#endif
    if (!have_exe("notify-send")) {
        if (err) *err = strdup("no notification sender available "
                               "(install libnotify / notify-send)");
        return -1;
    }
    char *av[] = { "notify-send", "--app-name=Kepler", "--",
                   (char *)title, (char *)body, NULL };
    if (run_simple(av, 2000) != 0) {
        if (err) *err = strdup("notify-send failed (is a notification daemon running?)");
        return -1;
    }
    return 0;
}

// ---- brightness ------------------------------------------------------------

static int bright_get(int *pct, char **err) {
    char *cur = NULL, *max = NULL;
    char *av1[] = { "brightnessctl", "get", NULL };
    if (run_argv(av1, NULL, 0, 1500, &cur, 128) != 0 || !cur) {
        if (err) *err = strdup("brightnessctl get failed (is a backlight device present?)");
        free(cur);
        return -1;
    }
    char *av2[] = { "brightnessctl", "max", NULL };
    if (run_argv(av2, NULL, 0, 1500, &max, 128) != 0 || !max) {
        if (err) *err = strdup("brightnessctl max failed (is a backlight device present?)");
        free(cur);
        free(max);
        return -1;
    }
    trim_tail(cur);
    trim_tail(max);
    char *e1 = NULL, *e2 = NULL;
    long c = strtol(cur, &e1, 10), m = strtol(max, &e2, 10);
    int ok = e1 != cur && e2 != max && m > 0;
    if (!ok) {
        if (err) *err = kl_asprintf("unexpected brightnessctl output: %s / %s", cur, max);
    } else {
        long p = (c * 100 + m / 2) / m;
        if (p < 0) p = 0;
        if (p > 100) p = 100;
        *pct = (int)p;
    }
    free(cur);
    free(max);
    return ok ? 0 : -1;
}

// Read or change the screen backlight brightness through brightnessctl.
int agent_desktop_brightness(const char *action, int percent, int step,
                             char **out, char **err) {
    if (out) *out = NULL;
    if (err) *err = NULL;
    if (!action || !*action) action = "get";
    int mode = 0;   // 0 get, 1 set, 2 up/down
    if (!strcmp(action, "get")) {
        mode = 0;
    } else if (!strcmp(action, "set")) {
        if (percent < 0 || percent > 100) {
            if (err) *err = strdup("brightness set needs percent 0..100");
            return -1;
        }
        mode = 1;
    } else if (!strcmp(action, "up") || !strcmp(action, "down")) {
        if (step < 1 || step > 100) {
            if (err) *err = strdup("brightness step must be 1..100");
            return -1;
        }
        mode = 2;
    } else {
        if (err) *err = kl_asprintf("unsupported brightness action \"%s\" "
                                    "(use get, set, up or down)", action);
        return -1;
    }
#if defined(_WIN32)
    {
        if (!have_exe("powershell")) {
            if (err) *err = strdup("no brightness backend available "
                                   "(PowerShell is required for WMI brightness on Windows)");
            return -1;
        }
        const char *win_get =
            "$ErrorActionPreference='Stop';"
            "$b=Get-CimInstance -Namespace root/WMI -ClassName WmiMonitorBrightness "
            "| Select-Object -First 1;"
            "if($null -eq $b){exit 2};"
            "[Console]::Write([int]$b.CurrentBrightness)";
        int win_cur = -1;
        {
            char win_cmd[64];
            char *av[] = { "powershell", "-NoProfile", "-NonInteractive",
                           "-Command", (char *)win_get, NULL };
            char *ret = NULL;
            if (run_argv(av, NULL, 0, 6000, &ret, 64) == 0 && ret) {
                trim_tail(ret);
                char *end = NULL;
                long v = strtol(ret, &end, 10);
                if (end != ret && v >= 0 && v <= 100) win_cur = (int)v;
            }
            free(ret);
            if (win_cur < 0) {
                if (err) *err = strdup("could not read the screen brightness "
                                       "(WMI brightness is unavailable on this display)");
                return -1;
            }
            if (mode) {
                int target = percent;
                if (mode == 2)
                    target = win_cur + (action[0] == 'u' ? step : -step);
                if (target < 0) target = 0;
                if (target > 100) target = 100;
                snprintf(win_cmd, sizeof win_cmd,
                         "$ErrorActionPreference='Stop';"
                         "$m=Get-CimInstance -Namespace root/WMI "
                         "-ClassName WmiMonitorBrightnessMethods "
                         "| Select-Object -First 1;"
                         "if($null -eq $m){exit 2};"
                         "Invoke-CimMethod -InputObject $m -MethodName "
                         "WmiSetBrightness -Arguments @{Timeout=[uint32]1;"
                         "Brightness=[byte]%d} | Out-Null;"
                         "[Console]::Write(%d)", target, target);
                char *wav[] = { "powershell", "-NoProfile", "-NonInteractive",
                                "-Command", win_cmd, NULL };
                char *wret = NULL;
                int wrc = run_argv(wav, NULL, 0, 8000, &wret, 64);
                free(wret);
                if (wrc != 0) {
                    if (err) *err = strdup("could not set the screen brightness "
                                           "(WMI brightness is unavailable or was refused)");
                    return -1;
                }
                win_cur = target;
            }
        }
        if (out) *out = kl_asprintf("Brightness: %d%%", win_cur);
        return 0;
    }
#endif
    if (!have_exe("brightnessctl")) {
        if (err) *err = strdup("no brightness backend available "
                               "(install brightnessctl)");
        return -1;
    }
    if (mode) {
        char val[32];
        if (mode == 1) snprintf(val, sizeof val, "%d%%", percent);
        else snprintf(val, sizeof val, "%d%%%s", step,
                      action[0] == 'u' ? "+" : "-");
        char *av[] = { "brightnessctl", "set", val, NULL };
        if (run_simple(av, 2000) != 0) {
            if (err) *err = kl_asprintf("brightnessctl set %s failed "
                                        "(permission denied? check the video "
                                        "group or udev rules)", val);
            return -1;
        }
    }
    int pct = 0;
    char *gerr = NULL;
    if (bright_get(&pct, &gerr) != 0) {
        if (mode) {
            free(gerr);
            if (out) *out = strdup("Brightness updated.");
            return 0;
        }
        if (err) *err = gerr ? gerr : strdup("could not read the current brightness");
        else free(gerr);
        return -1;
    }
    free(gerr);
    if (out) *out = kl_asprintf("Brightness: %d%%", pct);
    return 0;
}

// ---- media player ----------------------------------------------------------

static int player_read_status(char **out, char **err) {
    char *st = NULL;
    char *av[] = { "playerctl", "status", NULL };
    if (run_argv(av, NULL, 0, 1500, &st, 128) != 0 || !st) {
        if (err) *err = strdup("no active media player (playerctl status failed)");
        free(st);
        return -1;
    }
    trim_tail(st);
    if (!*st) {
        if (err) *err = strdup("no active media player");
        free(st);
        return -1;
    }
    char *md = NULL;
    char *avm[] = { "playerctl", "metadata", "--format",
                    "{{artist}} - {{title}}", NULL };
    int useful = 0;
    if (run_argv(avm, NULL, 0, 1500, &md, 512) == 0 && md) {
        trim_tail(md);
        for (char *p = md; *p; p++)
            if (isalnum((unsigned char)*p)) { useful = 1; break; }
    }
    if (useful) *out = kl_asprintf("Media: %s - %s", st, md);
    else *out = kl_asprintf("Media: %s", st);
    free(st);
    free(md);
    return 0;
}

// Query or control the active MPRIS media player through playerctl.
int agent_desktop_player(const char *action, char **out, char **err) {
    if (out) *out = NULL;
    if (err) *err = NULL;
    if (!action || !*action) action = "status";
    static const char *const actions[] = {
        "status", "play", "pause", "play-pause", "next", "previous", "stop"
    };
    int ok = 0;
    for (size_t i = 0; i < sizeof actions / sizeof actions[0]; i++)
        if (!strcmp(action, actions[i])) { ok = 1; break; }
    if (!ok) {
        if (err) *err = kl_asprintf("unsupported media action \"%s\" "
                                    "(use status, play, pause, play-pause, "
                                    "next, previous or stop)", action);
        return -1;
    }
#if defined(_WIN32)
    {
        if (!strcmp(action, "status")) {
            if (!have_exe("powershell")) {
                if (err) *err = strdup("no media player status backend available "
                                       "(PowerShell is required for Windows SMTC)");
                return -1;
            }
            const char *ps =
                "Add-Type -AssemblyName System.Runtime.WindowsRuntime;"
                "$t=[System.WindowsRuntimeSystemExtensions].GetMethods() | "
                "Where-Object {$_.Name -eq 'AsTask' -and "
                "$_.GetParameters().Count -eq 1 -and "
                "$_.GetParameters()[0].ParameterType.Name -eq 'IAsyncOperation`1'} | "
                "Select-Object -First 1;"
                "function Await($o,$r){$m=$t.MakeGenericMethod($r);"
                "$n=$m.Invoke($null,@($o));$n.Wait(-1)|Out-Null;$n.Result};"
                "[Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager,"
                "Windows.Media.Control,ContentType=WindowsRuntime]|Out-Null;"
                "$m=Await ([Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager]"
                "::RequestAsync()) "
                "([Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager]);"
                "$s=$m.GetCurrentSession();if($null -eq $s){exit 2};"
                "$p=Await ($s.TryGetMediaPropertiesAsync()) "
                "([Windows.Media.Control.GlobalSystemMediaTransportControlsSessionMediaProperties]);"
                "$st=$s.GetPlaybackInfo().PlaybackStatus.ToString();"
                "$a=$p.Artist;$ti=$p.Title;"
                "[Console]::WriteLine($st);"
                "if($a -and $ti){[Console]::Write(\"$a - $ti\")}"
                "elseif($ti){[Console]::Write($ti)}"
                "elseif($a){[Console]::Write($a)}";
            char *av[] = { "powershell", "-NoProfile", "-NonInteractive",
                           "-Command", (char *)ps, NULL };
            char *st = NULL;
            if (run_argv(av, NULL, 0, 8000, &st, 2048) != 0 || !st) {
                free(st);
                if (err) *err = strdup("no active media player (Windows SMTC "
                                       "query failed or no session is active)");
                return -1;
            }
            trim_tail(st);
            if (!*st) {
                free(st);
                if (err) *err = strdup("no active media player");
                return -1;
            }
            char *nl = strchr(st, '\n');
            char *meta = NULL;
            if (nl) {
                *nl = 0;
                meta = nl + 1;
                while (*meta == ' ' || *meta == '\t' || *meta == '\r' ||
                       *meta == '\n')
                    meta++;
                trim_tail(meta);
            }
            int useful = 0;
            if (meta) {
                for (char *p = meta; *p; p++)
                    if (isalnum((unsigned char)*p)) { useful = 1; break; }
            }
            if (out) {
                if (useful) *out = kl_asprintf("Media: %s - %s", st, meta);
                else *out = kl_asprintf("Media: %s", st);
            }
            free(st);
            return 0;
        }
        WORD win_vk = 0;
        if (!strcmp(action, "play") || !strcmp(action, "pause") ||
            !strcmp(action, "play-pause")) win_vk = VK_MEDIA_PLAY_PAUSE;
        else if (!strcmp(action, "next")) win_vk = VK_MEDIA_NEXT_TRACK;
        else if (!strcmp(action, "previous")) win_vk = VK_MEDIA_PREV_TRACK;
        else win_vk = VK_MEDIA_STOP;
        if (!win_send_vk(win_vk, 1, 1) || !win_send_vk(win_vk, 0, 1)) {
            if (err) *err = strdup("could not send media key (is an interactive "
                                   "desktop session running?)");
            return -1;
        }
        if (out) *out = kl_asprintf("Media: %s sent.", action);
        return 0;
    }
#endif
    if (!have_exe("playerctl")) {
        if (err) *err = strdup("no media player controller available "
                               "(install playerctl)");
        return -1;
    }
    if (!strcmp(action, "status")) return player_read_status(out, err);
    char *av[] = { "playerctl", (char *)action, NULL };
    if (run_simple(av, 2000) != 0) {
        if (err) *err = kl_asprintf("playerctl %s failed (is a media player running?)",
                                    action);
        return -1;
    }
    char *serr = NULL;
    if (player_read_status(out, &serr) == 0) {
        free(serr);
        return 0;
    }
    free(serr);
    if (out) *out = kl_asprintf("Media: %s sent.", action);
    return 0;
}

// ---- mouse -----------------------------------------------------------------

int agent_desktop_mouse(const char *action, int x, int y, const char *button,
                        int amount, char **err) {
    if (err) *err = NULL;
    if (!action || !*action) action = "click";
    if (x < 0 || y < 0) {
        if (err) *err = strdup("mouse coordinates must be non-negative");
        return -1;
    }
#if defined(_WIN32)
    {
    if (!strcmp(action, "scroll")) {
        int clicks = amount ? amount : -3;
        INPUT in;
        memset(&in, 0, sizeof in);
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = MOUSEEVENTF_WHEEL;
        in.mi.mouseData = (DWORD)(clicks * 120);
        if (SendInput(1, &in, sizeof in) != 1) {
            if (err) *err = strdup("scroll failed (is an interactive desktop "
                                   "session running?)");
            return -1;
        }
        return 0;
    }
    int is_move = !strcmp(action, "move");
    int is_click = !strcmp(action, "click");
    int is_double = !strcmp(action, "double_click") || !strcmp(action, "double");
    if (!is_move && !is_click && !is_double) {
        if (err) *err = strdup("unsupported mouse action (use click, double_click, move or scroll)");
        return -1;
    }
    if (!button || !*button) button = "left";
    int down = 0, up = 0;
    if (!strcmp(button, "left")) {
        down = MOUSEEVENTF_LEFTDOWN; up = MOUSEEVENTF_LEFTUP;
    } else if (!strcmp(button, "right")) {
        down = MOUSEEVENTF_RIGHTDOWN; up = MOUSEEVENTF_RIGHTUP;
    } else if (!strcmp(button, "middle")) {
        down = MOUSEEVENTF_MIDDLEDOWN; up = MOUSEEVENTF_MIDDLEUP;
    } else {
        if (err) *err = strdup("mouse button must be left, right or middle");
        return -1;
    }
    if (!SetCursorPos(x, y)) {
        if (err) *err = strdup("could not move the mouse pointer (is an "
                               "interactive desktop session running?)");
        return -1;
    }
    if (is_move) return 0;
    int reps = is_double ? 2 : 1;
    for (int i = 0; i < reps; i++) {
        INPUT in[2];
        memset(in, 0, sizeof in);
        in[0].type = INPUT_MOUSE;
        in[0].mi.dwFlags = (DWORD)down;
        in[1] = in[0];
        in[1].mi.dwFlags = (DWORD)up;
        if (SendInput(2, in, sizeof in) != 2) {
            if (err) *err = strdup("mouse click failed (is an interactive "
                                   "desktop session running?)");
            return -1;
        }
        if (i + 1 < reps) Sleep(20);
    }
    return 0;
    }
#endif
    if (!strcmp(action, "scroll")) {
        int tried = 0;
        if (have_exe("xdotool")) {
            tried++;
            int clicks = amount ? amount : -3;
            char repeat[32];
            snprintf(repeat, sizeof repeat, "%d", clicks < 0 ? -clicks : clicks);
            char *av[] = { "xdotool", "click", "--repeat", repeat,
                           clicks < 0 ? "5" : "4", NULL };
            if (run_simple(av, 5000) == 0) return 0;
        }
        const char *dir = (amount >= 0) ? "5" : "4";
        int clicks = amount < 0 ? -amount : amount;
        if (clicks <= 0) clicks = 3;
        if (have_exe("ydotool")) {
            tried++;
            for (int i = 0; i < clicks; i++) {
                char *av[] = { "ydotool", "click", (char *)dir, NULL };
                if (run_simple(av, 5000) != 0) break;
                if (i + 1 == clicks) return 0;
            }
        }
        if (err) {
            *err = tried
                ? strdup("scroll failed (the helper could not reach the pointer)")
                : strdup("no pointer injection tool available (install xdotool or ydotool)");
        }
        return -1;
    }
    int is_move = !strcmp(action, "move");
    int is_click = !strcmp(action, "click");
    int is_double = !strcmp(action, "double_click") || !strcmp(action, "double");
    if (!is_move && !is_click && !is_double) {
        if (err) *err = strdup("unsupported mouse action (use click, double_click, move or scroll)");
        return -1;
    }
    if (!button || !*button) button = "left";
    if (strcmp(button, "left") && strcmp(button, "right") &&
        strcmp(button, "middle")) {
        if (err) *err = strdup("mouse button must be left, right or middle");
        return -1;
    }
    char xs[32], ys[32];
    snprintf(xs, sizeof xs, "%d", x);
    snprintf(ys, sizeof ys, "%d", y);
    int tried = 0;
    if (have_exe("xdotool")) {
        tried++;
        char *av[] = { "xdotool", "mousemove", xs, ys, NULL };
        if (run_simple(av, 5000) == 0) {
            if (is_move) return 0;
            const char *num = !strcmp(button, "left") ? "1" :
                              !strcmp(button, "middle") ? "2" : "3";
            char *ck[] = { "xdotool", "click", "--repeat",
                           is_double ? "2" : "1", (char *)num, NULL };
            if (run_simple(ck, 5000) == 0) return 0;
        }
    }
    if (have_exe("ydotool")) {
        tried++;
        char *mv[] = { "ydotool", "mousemove", "--absolute",
                       "-x", xs, "-y", ys, NULL };
        if (run_simple(mv, 5000) == 0) {
            if (is_move) return 0;
            const char *btn = !strcmp(button, "left") ? "0xC0" :
                              !strcmp(button, "right") ? "0xC1" : "0xC2";
            char *ck[] = { "ydotool", "click", (char *)btn, NULL };
            if (run_simple(ck, 5000) == 0) {
                if (!is_double) return 0;
                if (run_simple(ck, 5000) == 0) return 0;
            }
        }
    }
    if (err) {
        *err = tried
            ? strdup("mouse input failed (the helper could not reach the display)")
            : strdup("no pointer injection tool available (install xdotool or ydotool)");
    }
    return -1;
}
