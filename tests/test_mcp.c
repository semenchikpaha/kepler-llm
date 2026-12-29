#if defined(_WIN32)
// POSIX-only integration harness (fork/exec/shell/sockets); the
// Windows port tracks this test under docs/open-issues.md.
#include <stdio.h>
int main(void) {
    printf("SKIP test_mcp: POSIX integration harness\n");
    return 0;
}
#else
#include "kl_platform.h"
// test_mcp — the MCP client against a fake server (stdio and HTTP).
#include "mcp.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures = 0;

static void check(int cond, const char *what) {
    printf("%-58s %s\n", what, cond ? "OK" : "FAIL");
    if (!cond) failures++;
}

static void write_file(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); exit(1); }
    fputs(text, f);
    fclose(f);
}

// Where tests/fake_mcp_server.py lives, from the test binary's own path.
static void server_script(char *out, size_t cap, const char *argv0) {
    char dir[1024];
    if (argv0 && strchr(argv0, '/')) {
        snprintf(dir, sizeof dir, "%s", argv0);
        char *slash = strrchr(dir, '/');
        if (slash) {
            *slash = 0;
            snprintf(out, cap, "%s/fake_mcp_server.py", dir);
            if (kl_file_readable(out)) return;
        }
    }
    snprintf(out, cap, "tests/fake_mcp_server.py");
}

// Path to a sibling helper script next to the fake MCP server.
static void sibling_script(char *out, size_t cap, const char *argv0,
                           const char *name) {
    char dir[1024];
    if (argv0 && strchr(argv0, '/')) {
        snprintf(dir, sizeof dir, "%s", argv0);
        char *slash = strrchr(dir, '/');
        if (slash) {
            *slash = 0;
            snprintf(out, cap, "%s/%s", dir, name);
            if (kl_file_readable(out)) return;
        }
    }
    snprintf(out, cap, "tests/%s", name);
}

static int read_small(const char *path, char *out, size_t cap) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    char *s = fgets(out, (int)cap, f);
    fclose(f);
    if (!s) return -1;
    while (*out == ' ' || *out == '\t' || *out == '\n' || *out == '\r') memmove(out, out + 1, strlen(out));
    return out[0] ? 0 : -1;
}

// Start the same fake server in HTTP mode; it writes the chosen port to
// `port_file` once it is listening and appends DELETEs to `delete_log`.
static pid_t start_http(const char *script, const char *port_file,
                        const char *delete_log) {
    unlink(port_file);
    unlink(delete_log);
    pid_t pid = fork();
    if (pid == 0) {
        execlp("python3", "python3", script, "--http",
               "--port-file", port_file, "--delete-log", delete_log,
               (char *)NULL);
        _exit(127);
    }
    if (pid < 0) return -1;
    for (int i = 0; i < 200; i++) {
        char port[32];
        if (read_small(port_file, port, sizeof port) == 0) return pid;
        usleep(25 * 1000);
    }
    return pid;
}

// The command line is executed by /bin/sh, so quote the path.
static int count_lines(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    int n = 0;
    char b[4096];
    while (fgets(b, sizeof b, f)) n++;
    fclose(f);
    return n;
}

static int wait_lines(const char *path, int want, int ms) {
    for (int i = 0; i < ms / 25; i++) {
        int n = count_lines(path);
        if (n >= want) return n;
        usleep(25 * 1000);
    }
    return count_lines(path);
}

// Does the first line start with `prefix`?
static int first_line_starts(const char *path, const char *prefix) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    char line[256] = "";
    char *s = fgets(line, sizeof line, f);
    fclose(f);
    return s && !strncmp(line, prefix, strlen(prefix));
}

int main(int argc, char **argv) {
    (void)argc;
    char dir[] = "/tmp/kepler-mcp-XXXXXX";
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }

    char script[1024], conf[1200], bad[1200], engram[1200];
    server_script(script, sizeof script, argv[0]);
    snprintf(conf, sizeof conf, "%s/mcp.conf", dir);
    snprintf(bad, sizeof bad, "%s/bad.conf", dir);
    snprintf(engram, sizeof engram, "%s/engram.conf", dir);

    char cmd[1400];
    snprintf(cmd, sizeof cmd, "fake python3 '%s'\n", script);
    write_file(conf, cmd);
    write_file(bad, "dead /bin/false\n");

    char *err = NULL;
    McpSet *set = mcp_open(conf, &err);
    check(set != NULL && mcp_server_count(set) == 1, "open: one server");
    check(mcp_server_ok(set, 0), "open: server initialized");
    if (!mcp_server_ok(set, 0))
        fprintf(stderr, "  server error: %s\n", mcp_server_error(set, 0));
    check(mcp_server_ntools(set, 0) == 6, "tools/list: pagination collected all 6");
    check(mcp_tool_count(set) == 6, "tools/list: flattened count");
    check(mcp_owns(set, "fake_echo"), "name: exposed server_tool");
    check(mcp_owns(set, "fake_do_thing"), "name: '-' sanitised to '_'");
    check(!mcp_owns(set, "fake_do-thing"), "name: unsafe name is not exposed");
    check(!mcp_owns(set, "read_file"), "name: local tools are not owned by MCP");

    const McpTool *t = mcp_tool_at(set, 0);
    check(t && t->name && t->schema && strstr(t->schema, "\"type\""),
          "tool: schema text is kept");

    char *out = NULL;
    int rc = mcp_call(set, "fake_echo", "{\"text\":\"hello\"}", &out);
    check(rc == 0 && out && strstr(out, "hello"), "call: echo returns the text");
    free(out);

    rc = mcp_call(set, "fake_do_thing", "{}", &out);
    check(rc == 0 && out && strstr(out, "did it"), "call: sanitised name still routes");
    free(out);

    rc = mcp_call(set, "fake_fail", "{}", &out);
    check(rc == -1 && out && strstr(out, "boom"), "call: isError becomes a failure");
    free(out);

    rc = mcp_call(set, "fake_big", "{}", &out);
    check(rc == 0 && out && strlen(out) >= 20000, "call: a 20 KB reply is not truncated");
    free(out);

    rc = mcp_call(set, "fake_nope", "{}", &out);
    check(rc == -1 && out && strstr(out, "no MCP tool"), "call: unknown tool explains itself");
    free(out);

    rc = mcp_call(set, "fake_crash", "{}", &out);
    check(rc == -1 && out && out[0], "call: a crashing server returns an error");
    free(out);

    rc = mcp_call(set, "fake_echo", "{}", &out);
    check(rc == -1 && out && out[0], "call: a dead server fails instead of hanging");
    free(out);
    mcp_close(set);

    // A call that outlives the timeout must fail, not block the chat.
    kl_env_set("KLLM_MCP_CALL_MS", "300");
    err = NULL;
    set = mcp_open(conf, &err);
    check(set && mcp_server_ok(set, 0), "timeout: server is up");
    rc = mcp_call(set, "fake_slow", "{}", &out);
    check(rc == -1, "timeout: slow call is cut off");
    free(out);
    kl_env_set("KLLM_MCP_CALL_MS", NULL);
    mcp_close(set);

    // A server that exits before initialize is kept with an explanation.
    err = NULL;
    set = mcp_open(bad, &err);
    check(set && mcp_server_count(set) == 1 && !mcp_server_ok(set, 0) &&
          mcp_server_error(set, 0)[0],
          "open: a dead server is reported, not fatal");
    mcp_close(set);
    free(err);

    err = NULL;
    set = mcp_open("/tmp/kepler-no-such-mcp.conf", &err);
    check(set == NULL && err && strstr(err, "cannot read"),
          "open: missing file is not a crash");
    free(err);

    check(mcp_have_program("sh"), "detect: a program on PATH is found");
    check(!mcp_have_program("kepler-no-such-program-xyz"),
          "detect: a missing program is not found");
    check(!mcp_conf_has(engram, "engram"), "add: starts empty");
    check(mcp_add_engram(engram) == 0 && mcp_conf_has(engram, "engram"),
          "add: engram line is written");
    check(mcp_add_engram(engram) == 0 && count_lines(engram) == 1,
          "add: adding twice stays idempotent");

    write_file(engram, "other command");   // no trailing newline
    check(mcp_add_engram(engram) == 0 && mcp_conf_has(engram, "engram") &&
          count_lines(engram) == 2,
          "add: a missing final newline is not glued");

    // ---- automatic engram recall ------------------------------------------
    {
        char escript[1024], elog[1200], econf[1400], ecmd[1800];
        sibling_script(escript, sizeof escript, argv[0],
                       "fake_engram_server.py");
        snprintf(elog, sizeof elog, "%s/engram-calls.log", dir);
        snprintf(econf, sizeof econf, "%s/engram-auto.conf", dir);
        unlink(elog);

        kl_env_set("KEPLER_ENGRAM_AUTO", NULL);
        kl_env_set("KEPLER_ENGRAM_PROJECT", "demo-proj");
        kl_env_set("KEPLER_PROJECT", NULL);
        snprintf(ecmd, sizeof ecmd, "engram python3 '%s' '%s'\n",
                 escript, elog);
        write_file(econf, ecmd);
        err = NULL;
        set = mcp_open(econf, &err);
        check(set && mcp_server_ok(set, 0), "engram: fake server starts");
        check(set && mcp_owns(set, "engram_context") &&
              mcp_owns(set, "engram_search"),
              "engram: tool names are not double-prefixed");
        char proj[256] = "";
        check(mcp_engram_project(proj, sizeof proj) == 0 &&
              !strcmp(proj, "demo-proj"),
              "engram: project comes from KEPLER_ENGRAM_PROJECT");

        char *rec = NULL;
        int erc = mcp_engram_recall(set, "favorite editor", 3, &rec);
        check(erc == 0 && rec && strstr(rec, "ENGRAM FACTS") &&
              strstr(rec, "favorite editor") &&
              strstr(rec, "prefers dark mode"),
              "engram: auto recall returns the context card");
        free(rec);

        char *ldata = NULL;
        long llen = 0;
        FILE *lf = fopen(elog, "rb");
        if (lf) {
            fseek(lf, 0, SEEK_END);
            llen = ftell(lf);
            fseek(lf, 0, SEEK_SET);
            if (llen >= 0) {
                ldata = malloc((size_t)llen + 1);
                if (ldata) {
                    size_t got = fread(ldata, 1, (size_t)llen, lf);
                    ldata[got] = 0;
                }
            }
            fclose(lf);
        }
        check(ldata && strstr(ldata, "\"name\": \"engram_context\"") &&
              strstr(ldata, "\"project\": \"demo-proj\"") &&
              strstr(ldata, "\"query\": \"favorite editor\"") &&
              strstr(ldata, "\"limit\": 3"),
              "engram: recall passes project, query and limit");
        free(ldata);
        ldata = NULL;

        rec = NULL;
        check(mcp_engram_recall(set, "nothing important", 3, &rec) == -1 &&
              rec == NULL,
              "engram: empty context answer is filtered out");
        free(rec);

        kl_env_set("KEPLER_ENGRAM_AUTO", "0");
        rec = NULL;
        check(mcp_engram_recall(set, "should not call", 3, &rec) == -1 &&
              rec == NULL && count_lines(elog) == 2,
              "engram: KEPLER_ENGRAM_AUTO=0 disables recall");
        kl_env_set("KEPLER_ENGRAM_AUTO", NULL);

        kl_env_set("KEPLER_ENGRAM_PROJECT", NULL);
        kl_env_set("KEPLER_PROJECT", "fallback-proj");
        check(mcp_engram_project(proj, sizeof proj) == 0 &&
              !strcmp(proj, "fallback-proj"),
              "engram: project falls back to KEPLER_PROJECT");
        kl_env_set("KEPLER_PROJECT", NULL);
        check(mcp_engram_project(proj, sizeof proj) == 0 && proj[0],
              "engram: project falls back to the working directory name");
        mcp_close(set);
        free(err);

        // Without engram_context the helper falls back to engram_search.
        unlink(elog);
        snprintf(ecmd, sizeof ecmd, "engram python3 '%s' '%s' --search-only\n",
                 escript, elog);
        write_file(econf, ecmd);
        err = NULL;
        set = mcp_open(econf, &err);
        check(set && mcp_owns(set, "engram_search") &&
              !mcp_owns(set, "engram_context"),
              "engram: search-only server starts");
        rec = NULL;
        check(mcp_engram_recall(set, "old decision", 2, &rec) == 0 &&
              rec && strstr(rec, "SEARCH FALLBACK") &&
              strstr(rec, "old decision"),
              "engram: recall falls back to engram_search");
        free(rec);
        mcp_close(set);
        free(err);

        // A server without engram tools is simply not queried.
        rec = NULL;
        err = NULL;
        set = mcp_open(conf, &err);
        check(set && mcp_engram_recall(set, "anything", 2, &rec) == -1,
              "engram: server without engram tools is skipped");
        free(rec);
        mcp_close(set);
        free(err);

        kl_env_set("KEPLER_ENGRAM_PROJECT", NULL);
        kl_env_set("KEPLER_PROJECT", NULL);
        kl_env_set("KEPLER_ENGRAM_AUTO", NULL);
    }

    // ---- Streamable HTTP ---------------------------------------------------
    char portfile[1200], httpconf[1200], httpbad[1200], dlog[1200];
    char ports[32], url[1400];
    snprintf(portfile, sizeof portfile, "%s/http-port", dir);
    snprintf(httpconf, sizeof httpconf, "%s/http.conf", dir);
    snprintf(httpbad, sizeof httpbad, "%s/http-bad.conf", dir);
    snprintf(dlog, sizeof dlog, "%s/http-delete.log", dir);

    kl_env_set("KLLM_MCP_DELETE_MS", "200");
    pid_t hpid = start_http(script, portfile, dlog);
    int have_http = hpid > 0 && read_small(portfile, ports, sizeof ports) == 0;
    check(have_http, "http: fake server is listening");
    if (have_http) {
        snprintf(url, sizeof url, "http://127.0.0.1:%s/mcp", ports);
        snprintf(cmd, sizeof cmd, "web %s\n", url);
        write_file(httpconf, cmd);

        err = NULL;
        set = mcp_open(httpconf, &err);
        check(set && mcp_server_count(set) == 1, "http: one server");
        check(set && mcp_server_ok(set, 0), "http: initialized over SSE");
        if (set && !mcp_server_ok(set, 0))
            fprintf(stderr, "  http server error: %s\n", mcp_server_error(set, 0));
        check(set && mcp_server_ntools(set, 0) == 6,
              "http: pagination collected all 6 tools");
        check(set && mcp_owns(set, "web_echo"), "http: tool names are prefixed");
        free(err);
        err = NULL;

        rc = mcp_call(set, "web_echo", "{\"text\":\"over http\"}", &out);
        check(rc == 0 && out && strstr(out, "over http"),
              "http: call returns the text");
        free(out);

        rc = mcp_call(set, "web_fail", "{}", &out);
        check(rc == -1 && out && strstr(out, "boom"),
              "http: isError becomes a failure");
        free(out);

        rc = mcp_call(set, "web_big", "{}", &out);
        check(rc == 0 && out && strlen(out) >= 20000,
              "http: a 20 KB reply survives chunked SSE");
        free(out);

        rc = mcp_call(set, "web_crash", "{}", &out);
        check(rc == -1 && out && out[0], "http: a dropped connection is an error");
        free(out);

        rc = mcp_call(set, "web_echo", "{\"text\":\"again\"}", &out);
        check(rc == 0 && out && strstr(out, "again"),
              "http: the next call works after a drop");
        free(out);

        kl_env_set("KLLM_MCP_CALL_MS", "300");
        rc = mcp_call(set, "web_slow", "{}", &out);
        check(rc == -1, "http: slow call is cut off");
        free(out);
        kl_env_set("KLLM_MCP_CALL_MS", NULL);
        mcp_close(set);
        check(wait_lines(dlog, 1, 2000) >= 1 && first_line_starts(dlog, "fake-"),
              "http: close deletes the session");

        // Some servers answer with a plain JSON body instead of SSE.
        snprintf(url, sizeof url, "http://127.0.0.1:%s/json", ports);
        snprintf(cmd, sizeof cmd, "json %s\n", url);
        write_file(httpconf, cmd);
        err = NULL;
        set = mcp_open(httpconf, &err);
        check(set && mcp_server_ok(set, 0),
              "http: plain JSON replies are accepted");
        rc = mcp_call(set, "json_echo", "{\"text\":\"as json\"}", &out);
        check(rc == 0 && out && strstr(out, "as json"),
              "http: call works with application/json");
        free(out);
        mcp_close(set);
        free(err);
        check(wait_lines(dlog, 2, 2000) >= 2,
              "http: each session is deleted once");

        // A server that goes away after initialize must fail the call fast,
        // not hang until the timeout.
        snprintf(url, sizeof url, "http://127.0.0.1:%s/mcp", ports);
        snprintf(cmd, sizeof cmd, "web %s\n", url);
        write_file(httpconf, cmd);
        err = NULL;
        set = mcp_open(httpconf, &err);
        check(set && mcp_server_ok(set, 0), "http: reopened before the drop");
        if (hpid > 0) {
            kill(hpid, SIGTERM);
            waitpid(hpid, NULL, 0);
            hpid = 0;
        }
        rc = mcp_call(set, "web_echo", "{\"text\":\"gone\"}", &out);
        check(rc == -1 && out && strstr(out, "connect"),
              "http: a server that went away is reported");
        free(out);
        mcp_close(set);
        free(err);
        check(count_lines(dlog) == 2, "http: a dead server gets no delete");
    }
    kl_env_set("KLLM_MCP_DELETE_MS", NULL);
    if (hpid > 0) {
        kill(hpid, SIGTERM);
        waitpid(hpid, NULL, 0);
    }

    // Bad HTTP endpoints are reported, never fatal.
    write_file(httpbad, "dead-http http://127.0.0.1:1/mcp\n"
                        "secure https://127.0.0.1:1/mcp\n");
    err = NULL;
    set = mcp_open(httpbad, &err);
    check(set && mcp_server_count(set) == 2 && !mcp_server_ok(set, 0) &&
          !mcp_server_ok(set, 1),
          "http: dead and https servers are reported");
    check(set && strstr(mcp_server_error(set, 0), "connect"),
          "http: a dead endpoint says it cannot connect");
    check(set && strstr(mcp_server_error(set, 1), "https"),
          "http: https explains itself");
    mcp_close(set);
    free(err);

    printf("%s (%d failure(s))\n", failures ? "mcp: FAILED" : "mcp: all checks passed",
           failures);
    return failures ? 1 : 0;
}
#endif
