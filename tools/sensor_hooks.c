// sensor_hooks.c — see tools/sensor_hooks.h.
#include "sensor_hooks.h"

#include "audio_capture.h"
#include "kl_platform.h"
#include "kl_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SENSOR_MIC_RATE 16000
#define SENSOR_MIC_MAX_SEC 60

typedef struct {
    char *text;
} SpeakOnceArg;

static void *speak_once_worker(void *arg) {
    SpeakOnceArg *a = (SpeakOnceArg *)arg;
    if (a) {
        schedule_speak_announce("Kepler", a->text ? a->text : "", NULL, 0,
                                NULL, NULL);
        free(a->text);
        free(a);
    }
    return NULL;
}

int sensor_hook_speak(const char *speaker, const char *text, void *ctx) {
    (void)speaker; // single default output until per-speaker routing exists
    if (!text || !*text) return -1;
    SensorHooksCtx *hc = (SensorHooksCtx *)ctx;
    if (hc && hc->speakq)
        return schedule_speak_queue_push(hc->speakq, "Kepler", text) == 0 ? 0
                                                                        : -1;
    SpeakOnceArg *a = calloc(1, sizeof *a);
    if (!a) return -1;
    a->text = strdup(text);
    if (!a->text) {
        free(a);
        return -1;
    }
    char err[128] = "";
    KlThread *th = kl_thread_start(speak_once_worker, a, err, sizeof err);
    if (!th) {
        free(a->text);
        free(a);
        return -1;
    }
    kl_thread_detach(th);
    return 0;
}

typedef struct {
    AudioCapture *cap;
    int seconds;
} MicArg;

static void *mic_worker(void *arg) {
    MicArg *a = (MicArg *)arg;
    if (!a) return NULL;
    long long deadline = kl_platform_mono_ms() + (long long)a->seconds * 1000LL;
    short buf[1600];
    while (kl_platform_mono_ms() < deadline) {
        int n = audio_capture_read(a->cap, buf, 1600, 200);
        if (n < 0) break;
    }
    audio_capture_close(a->cap);
    free(a);
    return NULL;
}

int sensor_hook_capture_mic(const char *mic, int seconds, void *ctx) {
    (void)mic; // default input device for now; alias keeps the policy signal
    (void)ctx;
    if (seconds <= 0) seconds = 8;
    if (seconds > SENSOR_MIC_MAX_SEC) seconds = SENSOR_MIC_MAX_SEC;
    AudioCapture *cap = audio_capture_open(SENSOR_MIC_RATE);
    if (!cap) return -1;
    MicArg *a = calloc(1, sizeof *a);
    if (!a) {
        audio_capture_close(cap);
        return -1;
    }
    a->cap = cap;
    a->seconds = seconds;
    char err[128] = "";
    KlThread *th = kl_thread_start(mic_worker, a, err, sizeof err);
    if (!th) {
        audio_capture_close(cap);
        free(a);
        return -1;
    }
    kl_thread_detach(th);
    return 0;
}

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>

static DWORD WINAPI notify_cleanup(LPVOID arg) {
    HWND hwnd = (HWND)arg;
    Sleep(6000);
    NOTIFYICONDATAW del;
    memset(&del, 0, sizeof del);
    del.cbSize = sizeof del;
    del.hWnd = hwnd;
    del.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &del);
    DestroyWindow(hwnd);
    return 0;
}

static int notify_desktop(const char *title, const char *body, char *err,
                          size_t cap) {
    wchar_t wt[256], wb[1024];
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, title, -1, wt, 256) <= 0 ||
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, body, -1, wb, 1024) <= 0) {
        snprintf(err, cap, "notification text is not valid UTF-8 or is too long");
        return -1;
    }
    WNDCLASSW wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"KeplerSensorNotify";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"Kepler", WS_OVERLAPPED,
                                0, 0, 0, 0, NULL, NULL, wc.hInstance, NULL);
    if (!hwnd) {
        snprintf(err, cap, "could not create notification window");
        return -1;
    }
    NOTIFYICONDATAW nid;
    memset(&nid, 0, sizeof nid);
    nid.cbSize = sizeof nid;
    nid.hWnd = hwnd;
    nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_TIP;
    nid.hIcon = LoadIconW(NULL, MAKEINTRESOURCEW(32516));
    lstrcpynW(nid.szTip, L"Kepler", 64);
    if (!Shell_NotifyIconW(NIM_ADD, &nid)) {
        DestroyWindow(hwnd);
        snprintf(err, cap, "could not show a Windows notification (is Explorer running?)");
        return -1;
    }
    nid.uFlags = NIF_INFO;
    lstrcpynW(nid.szInfoTitle, wt, 64);
    lstrcpynW(nid.szInfo, wb, 256);
    nid.dwInfoFlags = NIIF_INFO;
    if (!Shell_NotifyIconW(NIM_MODIFY, &nid)) {
        Shell_NotifyIconW(NIM_DELETE, &nid);
        DestroyWindow(hwnd);
        snprintf(err, cap, "could not show Windows notification");
        return -1;
    }
    HANDLE th = CreateThread(NULL, 0, notify_cleanup, hwnd, 0, NULL);
    if (th) CloseHandle(th);
    return 0;
}
#else
static int notify_desktop(const char *title, const char *body, char *err,
                          size_t cap) {
    char exe[512];
    const char *cmd = getenv("KEPLER_NOTIFY_CMD");
    char cmd_path[512];
    if (cmd && *cmd) {
        snprintf(cmd_path, sizeof cmd_path, "%s", cmd);
        snprintf(exe, sizeof exe, "%s", cmd_path);
    } else if (kl_path_find_exe("notify-send", exe, sizeof exe) != 0) {
        snprintf(err, cap, "no notification sender available (install libnotify / notify-send)");
        return -1;
    }
    const char *argv[5];
    int ai = 0;
    argv[ai++] = exe;
    if (!(cmd && *cmd)) argv[ai++] = "--app-name=Kepler";
    if (!(cmd && *cmd)) argv[ai++] = "--";
    argv[ai++] = title;
    argv[ai++] = body;
    argv[ai] = NULL;
    KlProcessSpec spec;
    memset(&spec, 0, sizeof spec);
    spec.argv = argv;
    spec.timeout_ms = 2500;
    spec.max_output = 512;
    spec.discard_stderr = 1;
    KlProcessResult res;
    memset(&res, 0, sizeof res);
    char perr[128] = "";
    if (kl_process_run_capture(&spec, &res, perr, sizeof perr) != 0 ||
        res.exit_code != 0) {
        snprintf(err, cap, "notification command failed%s%s",
                 perr[0] ? ": " : "", perr[0] ? perr : "");
        kl_process_result_free(&res);
        return -1;
    }
    kl_process_result_free(&res);
    return 0;
}
#endif

int sensor_hook_notify(int is_call, const char *target, const char *text,
                       void *ctx) {
    (void)ctx;
    if (!text || !*text) return -1;
    char title[96];
    char body[768];
    snprintf(title, sizeof title, "%s",
             is_call ? "Kepler: urgent call" : "Kepler: alert");
    if (target && *target)
        snprintf(body, sizeof body, "To %s: %s", target, text);
    else
        snprintf(body, sizeof body, "%s", text);
    char err[160] = "";
    if (notify_desktop(title, body, err, sizeof err) != 0) {
        fprintf(stderr, "kepler: notify: %s\n", err[0] ? err : "failed");
        return -1;
    }
    return 0;
}

void sensor_hooks_init(DeliberatorHooks *hooks, SensorHooksCtx *ctx,
                       SchedSpeakQueue *speakq) {
    if (ctx) {
        memset(ctx, 0, sizeof *ctx);
        ctx->speakq = speakq;
    }
    if (!hooks) return;
    memset(hooks, 0, sizeof *hooks);
    hooks->speak = sensor_hook_speak;
    hooks->capture_mic = sensor_hook_capture_mic;
    hooks->notify = sensor_hook_notify;
}
