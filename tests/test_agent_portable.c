// test_agent_portable — cross-platform agent tool checks (shell, system facts,
// backend availability). Runs on Linux and in the MinGW/Wine test suite.
#include "agent_tools.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

    rc = agent_tool_run("notify", "{\"body\":\"hi\"}", &out);
    check(rc == -1 && has(out, "not supported on Windows"),
          "notify: explains notifications are unsupported on Windows");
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
    check(rc == -1 && has(out, "not supported on Windows"),
          "window: next explains it is unsupported on Windows");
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

    rc = agent_tool_run("volume", "{\"action\":\"get\"}", &out);
    check(rc == -1 && has(out, "not supported on Windows"),
          "volume: explains audio volume control is unsupported on Windows");
    free(out);
    out = NULL;

    rc = agent_tool_run("player", "{\"action\":\"status\"}", &out);
    check(rc == -1 && has(out, "not supported on Windows"),
          "player: explains media control is unsupported on Windows");
    free(out);
    out = NULL;

    rc = agent_tool_run("brightness", "{\"action\":\"get\"}", &out);
    check(rc == -1 && has(out, "not supported on Windows"),
          "brightness: explains brightness control is unsupported on Windows");
    free(out);
    out = NULL;

    rc = agent_tool_run("screenshot", "{\"target\":\"desktop\"}", &out);
    check(rc == -1 && has(out, "not supported on Windows") && has(out, "screenshot"),
          "screenshot: explains desktop capture is unsupported on Windows");
    free(out);
    out = NULL;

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
