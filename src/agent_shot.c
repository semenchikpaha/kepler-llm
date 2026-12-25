// agent_shot.c — screenshot capture backend (window/desktop tools and
// headless Playwright) for the local agent tools (split from agent_tools.c).
#include "agent_tools.h"
#include "agent_tools_internal.h"
#include "clocksub.h"
#include "kl_platform.h"
#include "kl_util.h"
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

// Run argv to completion with a deadline; stdout/stderr are discarded.
static int run_capture(char *const argv[]) {
    KlProcessSpec spec = { 0 };
    spec.argv = (const char *const *)argv;
    spec.timeout_ms = 60000;
    spec.max_output = 1;
    spec.process_group = 1;
    spec.cancel = agent_tools_interrupt_flag();
    KlProcessResult res;
    char err[128] = "";
    if (kl_process_run_capture(&spec, &res, err, sizeof err) != 0) return -1;
    int ok = !res.cancelled && !res.timed_out && res.exit_code == 0;
    kl_process_result_free(&res);
    return ok ? 0 : -1;
}

static int file_ok(const char *path) {
    KlFileInfo fi;
    return kl_file_info(path, &fi) == 0 && fi.regular_nofollow && fi.size > 0;
}

// Nonzero if `py -c "import MODULE"` succeeds.
static int py_has(const char *py, const char *mod) {
    char code[128];
    snprintf(code, sizeof code, "import %s", mod);
    const char *av[] = { py, "-c", code, NULL };
    KlProcessSpec spec = { 0 };
    spec.argv = av;
    spec.timeout_ms = 30000;
    spec.max_output = 1;
    spec.process_group = 1;
    spec.cancel = agent_tools_interrupt_flag();
    KlProcessResult res;
    char err[128] = "";
    if (kl_process_run_capture(&spec, &res, err, sizeof err) != 0) return 0;
    int ok = !res.cancelled && !res.timed_out && res.exit_code == 0;
    kl_process_result_free(&res);
    return ok;
}

// Find a Python that can import `mod`: explicit override, active venv, the
// project venv, ~/.venv, any ~/*/.venv, then PATH python3.
static int find_py(const char *mod, char *out, size_t cap) {
    const char *cand[8];
    int n = 0;
    char venv[PATH_MAX], cwd[PATH_MAX], home_venv[PATH_MAX];
    const char *e = getenv("KEPLER_PYTHON");
    if (e && *e) cand[n++] = e;
    const char *v = getenv("VIRTUAL_ENV");
    if (v && *v) { snprintf(venv, sizeof venv, "%s/bin/python", v); cand[n++] = venv; }
    if (kl_platform_cwd(cwd, sizeof cwd) == 0) {
        static char proj[PATH_MAX];
        snprintf(proj, sizeof proj, "%s/.venv/bin/python", cwd);
        cand[n++] = proj;
    }
    char home[PATH_MAX];
    int have_home = kl_platform_home_dir(home, sizeof home) == 0;
    if (have_home) {
        snprintf(home_venv, sizeof home_venv, "%s/.venv/bin/python", home);
        cand[n++] = home_venv;
    }
    cand[n++] = "python3";
    for (int i = 0; i < n; i++) {
        if (!cand[i]) continue;
        // Bare names ("python3") are looked up in PATH by execvp; only check
        // access() for explicit paths.
        if (strchr(cand[i], '/') && kl_path_find_exe(cand[i], NULL, 0) != 0) continue;
        if (py_has(cand[i], mod)) { snprintf(out, cap, "%s", cand[i]); return 0; }
    }
    if (have_home) {
        KlDirList list;
        if (kl_dir_list(home, NULL, 0, &list, NULL, 0) == 0) {
            for (size_t i = 0; i < list.count; i++) {
                char cand[PATH_MAX];
                if (snprintf(cand, sizeof cand, "%s/%s/.venv/bin/python",
                             home, list.names[i]) >= (int)sizeof cand)
                    continue;
                if (!kl_file_exists(cand)) continue;
                if (py_has(cand, mod)) {
                    snprintf(out, cap, "%s", cand);
                    kl_dir_list_free(&list);
                    return 0;
                }
            }
            kl_dir_list_free(&list);
        }
    }
    return -1;
}

// Write `script` to a temp file, run `py file args...`, remove the script.
static int run_py_script(const char *py, const char *script, const char *const *args) {
    char path[PATH_MAX], terr[256] = "";
    if (kl_temp_file_create("kepler-cap", ".py", path, sizeof path,
                            terr, sizeof terr) != 0)
        return -1;
    if (kl_write_file_atomic_bytes(path, script, strlen(script), 0600,
                                   terr, sizeof terr) != 0) {
        kl_file_remove(path, NULL, 0);
        return -1;
    }
    char *av[8];
    int n = 0;
    av[n++] = (char *)py;
    av[n++] = path;
    while (args && *args && n < 7) av[n++] = (char *)*args++;
    av[n] = NULL;
    int rc = run_capture(av);
    kl_file_remove(path, NULL, 0);
    return rc;
}

// GNOME/Wayland: xdg-desktop-portal screenshot, no dialog (interactive=false).
static const char g_portal_py[] =
    "import sys, gi, urllib.parse, shutil\n"
    "gi.require_version('Gio','2.0')\n"
    "from gi.repository import Gio, GLib\n"
    "out = sys.argv[1]\n"
    "bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)\n"
    "loop = GLib.MainLoop(); res = {'done': False, 'uri': None, 'resp': None}\n"
    "def cb(conn, sender, obj, iface, sig, params, *a):\n"
    "    r, u = params.unpack()\n"
    "    res['resp'] = r; res['uri'] = u.get('uri'); res['done'] = True; loop.quit()\n"
    "bus.signal_subscribe('org.freedesktop.portal.Desktop', 'org.freedesktop.portal.Request',\n"
    "                     'Response', None, None, Gio.DBusSignalFlags.NONE, cb)\n"
    "try:\n"
    "    bus.call_sync('org.freedesktop.portal.Desktop', '/org/freedesktop/portal/desktop',\n"
    "                  'org.freedesktop.portal.Screenshot', 'Screenshot',\n"
    "                  GLib.Variant('(sa{sv})', ('', {})), GLib.VariantType('(o)'),\n"
    "                  Gio.DBusCallFlags.NONE, -1, None)\n"
    "except Exception as e:\n"
    "    sys.stderr.write('portal: ' + repr(e) + '\\n')\n"
    "    sys.exit(2)\n"
    "def stop():\n"
    "    if not res['done']: loop.quit()\n"
    "    return False\n"
    "GLib.timeout_add_seconds(30, stop)\n"
    "loop.run()\n"
    "if res['resp'] != 0 or not res['uri']:\n"
    "    sys.exit(3)\n"
    "src = urllib.parse.unquote(urllib.parse.urlparse(res['uri']).path)\n"
    "shutil.copy(src, out)\n";

// Playwright: render a page in headless Chromium and screenshot it.
static const char g_playwright_py[] =
    "import sys\n"
    "from playwright.sync_api import sync_playwright\n"
    "url, out = sys.argv[1], sys.argv[2]\n"
    "with sync_playwright() as p:\n"
    "    b = p.chromium.launch(args=['--no-sandbox'])\n"
    "    pg = b.new_page(viewport={'width': 1280, 'height': 900})\n"
    "    try:\n"
    "        pg.goto(url, wait_until='networkidle', timeout=45000)\n"
    "    except Exception:\n"
    "        pg.goto(url, wait_until='load', timeout=45000)\n"
    "    pg.screenshot(path=out, full_page=True)\n"
    "    b.close()\n";

int agent_capture_url(const char *url, const char *path) {
    char py[PATH_MAX];
    if (find_py("playwright", py, sizeof py)) return -1;
    const char *args[] = { url, path, NULL };
    return run_py_script(py, g_playwright_py, args);
}

#if defined(_WIN32)
// ---- Win32 GDI capture with a minimal stored-deflate PNG encoder -----------

typedef struct {
    unsigned char *p;
    size_t n, cap;
    int oom;
} ShotBuf;

static void sb_reserve(ShotBuf *b, size_t extra) {
    if (b->oom || b->n + extra <= b->cap) return;
    size_t cap = b->cap ? b->cap : 4096;
    while (cap < b->n + extra) {
        if (cap > SIZE_MAX / 2) { b->oom = 1; return; }
        cap *= 2;
    }
    unsigned char *np = realloc(b->p, cap);
    if (!np) { b->oom = 1; return; }
    b->p = np;
    b->cap = cap;
}

static void sb_bytes(ShotBuf *b, const void *data, size_t n) {
    sb_reserve(b, n);
    if (b->oom) return;
    memcpy(b->p + b->n, data, n);
    b->n += n;
}

static void sb_u32be(ShotBuf *b, uint32_t v) {
    unsigned char x[4] = { (unsigned char)(v >> 24), (unsigned char)(v >> 16),
                           (unsigned char)(v >> 8), (unsigned char)v };
    sb_bytes(b, x, 4);
}

static uint32_t sb_crc32(const unsigned char *data, size_t n, uint32_t crc) {
    static uint32_t table[256];
    static int init = 0;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        init = 1;
    }
    for (size_t i = 0; i < n; i++)
        crc = table[(crc ^ data[i]) & 0xff] ^ (crc >> 8);
    return crc;
}

static void sb_chunk(ShotBuf *b, const char type[4],
                     const unsigned char *data, size_t len) {
    if (b->oom || len > 0xffffffffu) { b->oom = 1; return; }
    sb_u32be(b, (uint32_t)len);
    size_t start = b->n;
    sb_bytes(b, type, 4);
    if (len) sb_bytes(b, data, len);
    if (b->oom) return;
    uint32_t crc = sb_crc32(b->p + start, 4 + len, 0xffffffffu) ^ 0xffffffffu;
    sb_u32be(b, crc);
}

static uint32_t sb_adler32(const unsigned char *data, size_t n) {
    uint32_t a = 1, b = 0;
    while (n) {
        size_t k = n > 5552 ? 5552 : n;
        n -= k;
        while (k--) { a += *data++; b += a; }
        a %= 65521u;
        b %= 65521u;
    }
    return (b << 16) | a;
}

// Encode top-down RGB24 pixels as a PNG using uncompressed DEFLATE blocks.
// The agent screenshot path is latency-sensitive, and stored blocks keep the
// writer dependency-free and small while producing a standard PNG.
static int win_write_png(const char *path, int width, int height,
                         const unsigned char *rgb) {
    if (width <= 0 || height <= 0) return -1;
    size_t stride = (size_t)width * 3;
    if ((size_t)height > SIZE_MAX / (stride + 1)) return -1;
    size_t raw_n = (size_t)height * (stride + 1);
    unsigned char *raw = malloc(raw_n);
    if (!raw) return -1;
    for (int y = 0; y < height; y++) {
        unsigned char *dst = raw + (size_t)y * (stride + 1);
        dst[0] = 0;  // filter None
        memcpy(dst + 1, rgb + (size_t)y * stride, stride);
    }
    ShotBuf zb = { 0 };
    unsigned char zhdr[2] = { 0x78, 0x01 };
    sb_bytes(&zb, zhdr, 2);
    size_t off = 0;
    while (off < raw_n) {
        size_t block = raw_n - off;
        if (block > 65535) block = 65535;
        int last = off + block == raw_n;
        unsigned char bh[5];
        bh[0] = last ? 0x01 : 0x00;
        bh[1] = (unsigned char)(block & 0xff);
        bh[2] = (unsigned char)((block >> 8) & 0xff);
        uint16_t nlen = (uint16_t)~block;
        bh[3] = (unsigned char)(nlen & 0xff);
        bh[4] = (unsigned char)((nlen >> 8) & 0xff);
        sb_bytes(&zb, bh, 5);
        sb_bytes(&zb, raw + off, block);
        off += block;
    }
    sb_u32be(&zb, sb_adler32(raw, raw_n));
    free(raw);
    if (zb.oom) { free(zb.p); return -1; }

    ShotBuf png = { 0 };
    static const unsigned char sig[8] = { 0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a };
    sb_bytes(&png, sig, 8);
    unsigned char ihdr[13];
    ihdr[0] = (unsigned char)(width >> 24);
    ihdr[1] = (unsigned char)(width >> 16);
    ihdr[2] = (unsigned char)(width >> 8);
    ihdr[3] = (unsigned char)width;
    ihdr[4] = (unsigned char)(height >> 24);
    ihdr[5] = (unsigned char)(height >> 16);
    ihdr[6] = (unsigned char)(height >> 8);
    ihdr[7] = (unsigned char)height;
    ihdr[8] = 8;  // bit depth
    ihdr[9] = 2;  // colour type RGB
    ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
    sb_chunk(&png, "IHDR", ihdr, sizeof ihdr);
    sb_chunk(&png, "IDAT", zb.p, zb.n);
    sb_chunk(&png, "IEND", NULL, 0);
    free(zb.p);
    if (png.oom) { free(png.p); return -1; }
    char werr[256] = "";
    int rc = kl_write_file_atomic_bytes(path, png.p, png.n, 0600,
                                        werr, sizeof werr);
    free(png.p);
    return rc == 0 ? 0 : -1;
}

static int win_capture_rect(const char *path, int x, int y, int w, int h) {
    if (w <= 0 || h <= 0) return -1;
    HDC screen = GetDC(NULL);
    if (!screen) return -1;
    HDC mem = CreateCompatibleDC(screen);
    if (!mem) { ReleaseDC(NULL, screen); return -1; }
    HBITMAP bmp = CreateCompatibleBitmap(screen, w, h);
    if (!bmp) {
        DeleteDC(mem);
        ReleaseDC(NULL, screen);
        return -1;
    }
    HGDIOBJ old = SelectObject(mem, bmp);
    BOOL copied = BitBlt(mem, 0, 0, w, h, screen, x, y,
                         SRCCOPY | CAPTUREBLT);
    SelectObject(mem, old);
    int rc = -1;
    if (copied) {
        BITMAPINFOHEADER bih;
        memset(&bih, 0, sizeof bih);
        bih.biSize = sizeof bih;
        bih.biWidth = w;
        bih.biHeight = -h;
        bih.biPlanes = 1;
        bih.biBitCount = 32;
        bih.biCompression = BI_RGB;
        size_t bgra_n = (size_t)w * (size_t)h * 4;
        unsigned char *bgra = malloc(bgra_n);
        unsigned char *rgb = bgra ? malloc((size_t)w * (size_t)h * 3) : NULL;
        if (bgra && rgb &&
            GetDIBits(mem, bmp, 0, (UINT)h, bgra,
                      (BITMAPINFO *)&bih, DIB_RGB_COLORS) == h) {
            for (size_t i = 0, n = (size_t)w * (size_t)h; i < n; i++) {
                rgb[i * 3 + 0] = bgra[i * 4 + 2];
                rgb[i * 3 + 1] = bgra[i * 4 + 1];
                rgb[i * 3 + 2] = bgra[i * 4 + 0];
            }
            rc = win_write_png(path, w, h, rgb);
        }
        free(bgra);
        free(rgb);
    }
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(NULL, screen);
    return rc;
}

// Capture the whole virtual desktop (active == 0) or the foreground window's
// rectangle (active != 0) into `path` as a PNG.
int agent_capture_windows(const char *path, int active) {
    if (!path || !*path) return -1;
    if (active) {
        HWND hw = GetForegroundWindow();
        if (!hw) return -1;
        RECT rc;
        if (!GetWindowRect(hw, &rc)) return -1;
        return win_capture_rect(path, rc.left, rc.top,
                                rc.right - rc.left, rc.bottom - rc.top);
    }
    int x = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int w = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    int h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (w <= 0 || h <= 0) {
        x = y = 0;
        w = GetSystemMetrics(SM_CXSCREEN);
        h = GetSystemMetrics(SM_CYSCREEN);
    }
    return win_capture_rect(path, x, y, w, h);
}
#endif

int agent_capture_desktop(const char *path) {
#if defined(_WIN32)
    return agent_capture_windows(path, 0);
#endif
    const char *way = getenv("WAYLAND_DISPLAY");
    char *p = (char *)path;
#define TRY(...) do { char *av[] = { __VA_ARGS__ }; \
        if (run_capture(av) == 0 && file_ok(path)) return 0; } while (0)
    if (way && *way) TRY("grim", p, NULL);
    TRY("gnome-screenshot", "-f", p, NULL);
    TRY("spectacle", "-b", "-n", "-o", p, NULL);
    TRY("scrot", "-o", p, NULL);
    TRY("maim", p, NULL);
    TRY("import", "-window", "root", p, NULL);
    {
        char py[PATH_MAX];
        if (find_py("gi", py, sizeof py) == 0) {
            const char *args[] = { path, NULL };
            if (run_py_script(py, g_portal_py, args) == 0 && file_ok(path)) return 0;
        }
    }
    {
        const char *d = getenv("DISPLAY");
        if (d && *d)
            TRY("ffmpeg", "-y", "-loglevel", "error", "-f", "x11grab",
                "-i", (char *)d, "-frames:v", "1", p, NULL);
    }
#undef TRY
    return -1;
}

int agent_tool_screenshot(const char *args, char **out) {
    char url[2048] = "", raw[PATH_MAX] = "", path[PATH_MAX] = "", target[32] = "";
    agent_arg_str(args, "url", url, sizeof url);
    agent_arg_str(args, "target", target, sizeof target);
    if (agent_arg_str(args, "path", raw, sizeof raw)) raw[0] = 0;
    if (raw[0] && agent_tool_expand_path(raw, path, sizeof path) != 0) {
        *out = kl_asprintf("ERROR: path too long: %s", raw);
        return -1;
    }
    if (!path[0]) {
        char dir[PATH_MAX];
        if (kl_platform_tmp_dir(dir, sizeof dir) != 0) dir[0] = '.';
        snprintf(path, sizeof path, "%s/kepler-shot-%ld-%lld.png", dir,
                 kl_process_id(), kllm_mono_ms());
    }
    if (url[0] && strncmp(url, "http", 4)) {
        *out = kl_asprintf("ERROR: screenshot url must start with http:// or https://");
        return -1;
    }
    int active = !strcmp(target, "active") || !strcmp(target, "window");
    if (target[0] && !active && strcmp(target, "desktop") && strcmp(target, "screen")) {
        *out = kl_asprintf("ERROR: screenshot target must be \"active\" or \"desktop\"");
        return -1;
    }
    if (url[0] && active) {
        *out = kl_asprintf("ERROR: screenshot target=active cannot be combined with url");
        return -1;
    }
    int rc;
    int fell_back = 0;
    char *fall_err = NULL;
    if (url[0]) {
        rc = agent_capture_url(url, path);
    } else if (active) {
        rc = agent_desktop_capture_active(path, &fell_back, &fall_err);
    } else {
        rc = agent_capture_desktop(path);
    }
    if (rc || !file_ok(path)) {
        const char *why = url[0] ? "Playwright is not installed or the page failed to load"
                                 : active && fall_err
                                     ? fall_err
#if defined(_WIN32)
                                     : "Win32 desktop capture failed (is an interactive desktop session running?)";
#else
                                     : "no screenshot backend worked (install grim/gnome-screenshot, or python3-gi for the GNOME portal)";
#endif
        *out = kl_asprintf("ERROR: screenshot failed: %s.", why);
        free(fall_err);
        return -1;
    }
    if (fell_back && fall_err) {
        *out = kl_asprintf("%s.\nScreenshot saved to %s.\n" RT_IMG_OPEN "%s" RT_IMG_CLOSE,
                           fall_err, path, path);
        free(fall_err);
        return 0;
    }
    free(fall_err);
    *out = kl_asprintf("Screenshot saved to %s.\n" RT_IMG_OPEN "%s" RT_IMG_CLOSE, path, path);
    return 0;
}

