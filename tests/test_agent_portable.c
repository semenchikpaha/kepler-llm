// test_agent_portable — cross-platform agent tool checks (shell, system facts,
// backend availability). Runs on Linux and in the MinGW/Wine test suite.
#include "agent_tools.h"
#include "audio_capture.h"
#include "audio_output.h"
#include "kl_platform.h"
#if defined(_WIN32)
#include "../src/agent_tools_internal.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int failures = 0;

static void check(int cond, const char *what) {
    printf("%-62s %s\n", what, cond ? "OK" : "FAIL");
    if (!cond) failures++;
}

static int has(const char *s, const char *sub) {
    return s && strstr(s, sub) != NULL;
}

int main(void) {
    char *out = NULL;

    int rc = agent_tool_run("run_command",
                            "{\"command\":\"echo kepler-portable-ok\"}",
                            &out);
    check(rc == 0 && has(out, "kepler-portable-ok") && has(out, "exit: 0"),
          "run_command: shell runs a command and reports success");
    free(out);
    out = NULL;

#if defined(_WIN32)
    rc = agent_tool_run("run_command",
                        "{\"command\":\"exit /b 3\"}", &out);
#else
    rc = agent_tool_run("run_command",
                        "{\"command\":\"exit 3\"}", &out);
#endif
    check(rc == -1 && has(out, "exit: 3"),
          "run_command: shell failure reports the exit code");
    free(out);
    out = NULL;

    rc = agent_tool_run("system_info", "{}", &out);
    check(rc == 0 && has(out, "os:") && has(out, "memory:"),
          "system_info: reports OS and memory facts");
    free(out);
    out = NULL;

    rc = agent_tool_run("list_processes", "{\"limit\":3}", &out);
    check(rc == 0 && has(out, "processes:"),
          "list_processes: reports the process table");
    free(out);
    out = NULL;

    rc = agent_tool_run("calculate", "{\"expression\":\"2+3*4\"}", &out);
    check(rc == 0 && out && !strcmp(out, "14"),
          "calculate: evaluates an expression");
    free(out);
    out = NULL;

    char desk[4096] = "";
    check(agent_desktop_dir(desk, sizeof desk) == 0 && desk[0],
          "desktop directory resolves to a non-empty path");

#if defined(_WIN32)
    // Linux-only desktop backends must fail clearly on Windows instead of
    // looking for xdotool/notify-send/xdg-open and reporting them missing.
    rc = agent_tool_run("open",
                        "{\"target\":\"Z:\\\\kepler-no-such-target-xyz\"}",
                        &out);
    check(rc == -1 && has(out, "could not open") &&
          !has(out, "not supported on Windows"),
          "open: ShellExecuteW reports a concrete error for a missing target");
    free(out);
    out = NULL;

    rc = agent_tool_run("notify", "{\"title\":\"x\",\"body\":\"\"}", &out);
    check(rc == -1 && has(out, "non-empty") && has(out, "body"),
          "notify: rejects an empty notification body");
    free(out);
    out = NULL;

    rc = agent_tool_run("notify", "{\"title\":\"Kepler\",\"body\":\"portable test\"}", &out);
    check((rc == 0) || (rc == -1 && has(out, "could not show a Windows notification")),
          "notify: uses Win32 Shell_NotifyIcon or reports a concrete failure");
    free(out);
    out = NULL;

    rc = agent_tool_run("clipboard_write",
                        "{\"text\":\"kepler clipboard \xd0\xbf\xd1\x80\xd0\xb8\xd0\xb2\xd0\xb5\xd1\x82\"}",
                        &out);
    int wrote = rc == 0;
    free(out);
    out = NULL;
    rc = agent_tool_run("clipboard_read", "{}", &out);
    check(wrote && rc == 0 && has(out, "kepler clipboard") &&
          has(out, "\xd0\xbf\xd1\x80\xd0\xb8\xd0\xb2\xd0\xb5\xd1\x82"),
          "clipboard: Windows round-trips UTF-8 text");
    free(out);
    out = NULL;

    rc = agent_tool_run("active_window", "{}", &out);
    check((rc == 0 && has(out, "source: win32")) ||
          (rc == -1 && has(out, "no foreground window")),
          "active_window: reports the foreground window via Win32");
    free(out);
    out = NULL;

    rc = agent_tool_run("window", "{\"action\":\"list\"}", &out);
    check(rc == 0 && (has(out, "No windows are open.") || has(out, "- ")),
          "window: lists top-level windows via Win32");
    free(out);
    out = NULL;

    rc = agent_tool_run("window",
                        "{\"action\":\"focus\",\"match\":\"kepler-no-such-window-xyz\"}",
                        &out);
    check(rc == -1 && has(out, "no window matching"),
          "window: focus reports a concrete missing-window error");
    free(out);
    out = NULL;

    rc = agent_tool_run("window", "{\"action\":\"next\"}", &out);
    check((rc == 0 && has(out, "Focused the next window.")) ||
          (rc == -1 && (has(out, "no other window to focus") ||
                        has(out, "no windows to focus") ||
                        has(out, "could not focus"))),
          "window: next cycles windows or reports a concrete failure");
    free(out);
    out = NULL;

    rc = agent_tool_run("window", "{\"action\":\"prev\"}", &out);
    check((rc == 0 && has(out, "Focused the previous window.")) ||
          (rc == -1 && (has(out, "no other window to focus") ||
                        has(out, "no windows to focus") ||
                        has(out, "could not focus"))),
          "window: prev cycles windows or reports a concrete failure");
    free(out);
    out = NULL;

    rc = agent_tool_run("press_key", "{\"key\":\"ctrl+nosuchkey\"}", &out);
    check(rc == -1 && has(out, "unsupported key"),
          "press_key: unknown key names report a concrete error");
    free(out);
    out = NULL;

    rc = agent_tool_run("mouse", "{\"action\":\"jump\"}", &out);
    check(rc == -1 && has(out, "unsupported mouse action"),
          "mouse: unsupported actions report a concrete error");
    free(out);
    out = NULL;

    rc = agent_tool_run("volume", "{\"action\":\"bogus\"}", &out);
    check(rc == -1 && has(out, "unsupported volume action"),
          "volume: unsupported actions report a concrete error");
    free(out);
    out = NULL;

    rc = agent_tool_run("volume", "{\"action\":\"get\"}", &out);
    check((rc == 0 && has(out, "Volume:")) ||
          (rc == -1 && has(out, "could not open the default Windows audio output")),
          "volume: reads Core Audio volume or reports a concrete failure");
    free(out);
    out = NULL;

    rc = agent_tool_run("player", "{\"action\":\"status\"}", &out);
    check((rc == 0 && has(out, "Media:")) ||
          (rc == -1 && (has(out, "no active media player") ||
                        has(out, "no media player status backend available"))),
          "player: status queries Windows SMTC or reports a concrete failure");
    free(out);
    out = NULL;

    rc = agent_tool_run("player", "{\"action\":\"bogus\"}", &out);
    check(rc == -1 && has(out, "unsupported media action"),
          "player: unsupported actions report a concrete error");
    free(out);
    out = NULL;

    rc = agent_tool_run("brightness", "{\"action\":\"bogus\"}", &out);
    check(rc == -1 && has(out, "unsupported brightness action"),
          "brightness: unsupported actions report a concrete error");
    free(out);
    out = NULL;

    rc = agent_tool_run("brightness", "{\"action\":\"get\"}", &out);
    check((rc == 0 && has(out, "Brightness:")) ||
          (rc == -1 && (has(out, "could not read the screen brightness") ||
                        has(out, "no brightness backend available"))),
          "brightness: reads WMI brightness or reports a concrete failure");
    free(out);
    out = NULL;

    rc = agent_tool_run("screenshot", "{\"target\":\"bogus\"}", &out);
    check(rc == -1 && has(out, "screenshot target must be"),
          "screenshot: invalid targets are rejected before capture");
    free(out);
    out = NULL;

    rc = agent_tool_run("screenshot", "{\"target\":\"desktop\"}", &out);
    check((rc == 0 && has(out, "Screenshot saved to")) ||
          (rc == -1 && (has(out, "Win32 desktop capture failed") ||
                        has(out, "no screenshot backend worked"))),
          "screenshot: Win32 desktop capture succeeds or reports a concrete failure");
    free(out);
    out = NULL;

    AudioOutput *ao = audio_output_open(16000, 1);
    if (ao) {
        short blip[160];
        memset(blip, 0, sizeof blip);
        int wr = audio_output_write(ao, blip, 160);
        check((wr == 0 && audio_output_written(ao) == 160) ||
              (wr == -1 && has(audio_output_error(), "Windows audio output")),
              "audio_output: waveOut accepts PCM or reports a concrete error");
        audio_output_close(ao);
    } else {
        check(has(audio_output_error(), "waveOutOpen") ||
              has(audio_output_error(), "Windows audio output"),
              "audio_output: reports a concrete Windows device error");
    }

    AudioCapture *ac = audio_capture_open(16000);
    if (ac) {
        short inbuf[160];
        int cr = audio_capture_read(ac, inbuf, 160, 50);
        check(cr >= 0,
              "audio_capture: waveIn reads or times out without error");
        audio_capture_close(ac);
    } else {
        check(has(audio_error(), "waveInOpen") ||
              has(audio_error(), "Windows audio input"),
              "audio_capture: reports a concrete Windows device error");
    }

    char sdir[1024], sterr[128] = "";
    if (kl_temp_dir_create("test_portable_sched", sdir, sizeof sdir,
                           sterr, sizeof sterr) == 0) {
        kl_env_set("KEPLER_SCHEDULE_DIR", sdir);
        long long sid = 0;
        char *so = NULL, *se = NULL;
        int src = agent_schedule_add_event("T", "m", "proc:klp_nosuch",
                                           time(NULL), &sid, 1, &so, &se);
        check(src == 0 && sid > 0 && so && has(so, "klp_nosuch"),
              "schedule: Win32 process event source is accepted");
        free(so); free(se); so = se = NULL;
        if (sid > 0) {
            check(agent_schedule_cancel(sid, 0, &so, &se) == 0,
                  "schedule: event reminder can be cancelled");
            free(so); free(se);
        }
        kl_env_set("KEPLER_SCHEDULE_DIR", NULL);
    }

    AgentToolSet set = agent_tools(0);
    const char *run_desc = NULL;
    for (int i = 0; i < set.n; i++)
        if (!strcmp(set.v[i].name, "run_command")) run_desc = set.v[i].description;
    check(run_desc && has(run_desc, "cmd.exe"),
          "tools: run_command advertises cmd.exe on Windows");
#endif

    printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
