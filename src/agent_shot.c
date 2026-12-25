// agent_shot.c — screenshot capture backend (window/desktop tools and
// headless Playwright) for the local agent tools (split from agent_tools.c).
#include "agent_tools.h"
#include "agent_tools_internal.h"
#include "clocksub.h"
#include "kl_platform.h"
#include "kl_util.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

int agent_capture_desktop(const char *path) {
#if defined(_WIN32)
    (void)path;
    return -1;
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
                                     : "desktop screenshots are not supported on Windows yet";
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

