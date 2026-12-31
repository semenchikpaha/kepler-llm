// schedule_cli.c — `kepler schedule` add/list/cancel/run/log/next/path and
// the foreground `kepler daemon` loop over the local reminder store.
#define _POSIX_C_SOURCE 200809L

#include "kl_platform.h"
#include "schedule_cli.h"
#include "schedule_speak.h"
#include "planner_serve.h"
#include "../src/agent_tools_internal.h"
#include "kl_crypto.h"
#include "kl_util.h"
#include "daemon_chat_state.h"
#include "session_log.h"
#include "chat_sidecars.h"
#include "perception_worker.h"
#include "episode_consolidate.h"
#include "fast_memory.h"
#include "sensor_hooks.h"
#include "sensor_ingest.h"
#include "sensor_model.h"
#include "sensor_policy.h"
#include "sensor_registry.h"
#include "sensor_detector.h"
#include "event_dispatcher.h"
#include "audio_capture.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void cli_err(const char *fmt, ...) {
    fputs("kepler schedule: ", stderr);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static void api_err(const char *err) {
    const char *s = err ? err : "unknown error";
    if (!strncmp(s, "ERROR: ", 7)) s += 7;
    cli_err("%s", s);
}

static void json_string(FILE *f, const char *s) {
    fputc('"', f);
    kl_json_fput(f, s ? s : "");
    fputc('"', f);
}

static void print_message(const char *msg) {
    fputs(msg ? msg : "", stdout);
    size_t n = msg ? strlen(msg) : 0;
    if (n == 0 || msg[n - 1] != '\n') fputc('\n', stdout);
}

static void fmt_time(long long t, char *out, size_t cap) {
    time_t tt = (time_t)t;
    struct tm tm;
    if (kl_time_utc(tt, &tm) != 0 || !strftime(out, cap, "%Y-%m-%d %H:%M UTC", &tm))
        snprintf(out, cap, "?");
}

static int parse_ll(const char *s, long long *out) {
    if (!s || !*s) return -1;
    errno = 0;
    char *end = NULL;
    long long v = strtoll(s, &end, 10);
    if (errno == ERANGE || end == s || *end) return -1;
    *out = v;
    return 0;
}

// True when `name` is set to a non-empty value that does not start with '0'.
static int env_flag_on(const char *name) {
    const char *v = getenv(name);
    return v && *v && *v != '0';
}

static int parse_limit(const char *s, int max, int *out, const char *cmd) {
    long long v = 0;
    if (parse_ll(s, &v) != 0 || v < 1 || v > max) {
        cli_err("%s: limit must be an integer between 1 and %d: %s",
                cmd, max, s ? s : "");
        return -1;
    }
    *out = (int)v;
    return 0;
}

// Parse a duration like 30, 30s, 5m, 2h, 1d or 1w into seconds.
static int parse_duration(const char *s, int allow_zero, long long *out) {
    if (!s || !*s) return -1;
    errno = 0;
    char *end = NULL;
    long long v = strtoll(s, &end, 10);
    if (errno == ERANGE || end == s || v < 0) return -1;
    long long mul = 1;
    if (*end) {
        if (end[1]) return -1;
        switch (tolower((unsigned char)*end)) {
        case 's': mul = 1; break;
        case 'm': mul = 60; break;
        case 'h': mul = 3600; break;
        case 'd': mul = 86400; break;
        case 'w': mul = 604800; break;
        default: return -1;
        }
    }
    if (v > LLONG_MAX / mul) return -1;
    v *= mul;
    if (!allow_zero && v <= 0) return -1;
    *out = v;
    return 0;
}

static int cmd_add(int argc, char **argv, int json) {
    const char *title = NULL, *message = NULL, *cron = NULL, *watch = NULL,
               *web = NULL, *event = NULL, *speaker = NULL;
    long long in = 0, at = 0, every = 0;
    int have_in = 0, have_at = 0, have_every = 0, have_cron = 0,
        have_watch = 0, have_web = 0, have_event = 0, endopts = 0;
    KlBuf pos = {0};
    int rc = 1;

    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (!endopts && !strcmp(a, "--")) { endopts = 1; continue; }
        if (!endopts && !strcmp(a, "--json")) { json = 1; continue; }
        if (!endopts && (!strcmp(a, "--title") || !strcmp(a, "-t"))) {
            if (++i >= argc) { cli_err("add: --title needs a value"); goto done; }
            title = argv[i];
            continue;
        }
        if (!endopts && (!strcmp(a, "--message") || !strcmp(a, "-m") ||
                         !strcmp(a, "--body"))) {
            if (++i >= argc) { cli_err("add: --message needs a value"); goto done; }
            message = argv[i];
            continue;
        }
        if (!endopts && (!strcmp(a, "--speaker") || !strcmp(a, "--to"))) {
            if (++i >= argc) { cli_err("add: --speaker needs a value"); goto done; }
            speaker = argv[i];
            continue;
        }
        if (!endopts && !strcmp(a, "--cron")) {
            if (++i >= argc) { cli_err("add: --cron needs a value"); goto done; }
            if (have_cron) { cli_err("add: --cron given twice"); goto done; }
            cron = argv[i];
            have_cron = 1;
            continue;
        }
        if (!endopts && !strcmp(a, "--watch")) {
            if (++i >= argc) { cli_err("add: --watch needs a value"); goto done; }
            if (have_watch) { cli_err("add: --watch given twice"); goto done; }
            watch = argv[i];
            have_watch = 1;
            continue;
        }
        if (!endopts && !strcmp(a, "--web")) {
            if (++i >= argc) { cli_err("add: --web needs a value"); goto done; }
            if (have_web) { cli_err("add: --web given twice"); goto done; }
            web = argv[i];
            have_web = 1;
            continue;
        }
        if (!endopts && !strcmp(a, "--event")) {
            if (++i >= argc) { cli_err("add: --event needs a value"); goto done; }
            if (have_event) { cli_err("add: --event given twice"); goto done; }
            event = argv[i];
            have_event = 1;
            continue;
        }
        if (!endopts && !strcmp(a, "--in")) {
            if (++i >= argc) { cli_err("add: --in needs a value"); goto done; }
            if (parse_duration(argv[i], 1, &in) != 0) {
                cli_err("add: invalid --in duration: %s (use seconds or s/m/h/d/w)",
                        argv[i]);
                goto done;
            }
            have_in = 1;
            continue;
        }
        if (!endopts && !strcmp(a, "--at")) {
            if (++i >= argc) { cli_err("add: --at needs a value"); goto done; }
            if (parse_ll(argv[i], &at) != 0 || at <= 0) {
                cli_err("add: --at must be a positive Unix timestamp: %s",
                        argv[i]);
                goto done;
            }
            have_at = 1;
            continue;
        }
        if (!endopts && !strcmp(a, "--every")) {
            if (++i >= argc) { cli_err("add: --every needs a value"); goto done; }
            if (parse_duration(argv[i], 1, &every) != 0) {
                cli_err("add: invalid --every duration: %s (use seconds or s/m/h/d/w)",
                        argv[i]);
                goto done;
            }
            have_every = 1;
            continue;
        }
        if (!endopts && a[0] == '-' && a[1]) {
            cli_err("add: unknown option: %s", a);
            goto done;
        }
        if (pos.n && kl_buf_c(&pos, ' ') != 0) {
            cli_err("out of memory");
            goto done;
        }
        if (kl_buf_s(&pos, a) != 0) {
            cli_err("out of memory");
            goto done;
        }
    }
    (void)have_every;
    if (message && pos.n > 0) {
        cli_err("add: give either the message positionally or with --message, not both");
        goto done;
    }
    const char *msg = message ? message : (pos.p ? pos.p : "");
    if (!*msg) {
        cli_err("add needs a MESSAGE (positional or --message)");
        goto done;
    }
    if (have_in && have_at) {
        cli_err("add: use either --in or --at, not both");
        goto done;
    }
    if (have_cron && (have_in || have_at)) {
        cli_err("add: use either --cron or --in/--at, not both");
        goto done;
    }
    if (have_cron && have_every) {
        cli_err("add: use either --cron or --every, not both");
        goto done;
    }
    if (have_watch && have_web) {
        cli_err("add: use either --watch or --web, not both");
        goto done;
    }
    if (have_watch && (have_in || have_at || have_cron || have_every)) {
        cli_err("add: use either --watch or --in/--at/--cron/--every, not both");
        goto done;
    }
    if (have_web && (have_in || have_at || have_cron || have_every)) {
        cli_err("add: use either --web or --in/--at/--cron/--every, not both");
        goto done;
    }
    if (have_event && (have_watch || have_web)) {
        cli_err("add: use either --event or --watch/--web, not both");
        goto done;
    }
    if (have_event && (have_in || have_at || have_cron || have_every)) {
        cli_err("add: use either --event or --in/--at/--cron/--every, not both");
        goto done;
    }
    if (!have_in && !have_at && !have_cron && !have_watch && !have_web &&
        !have_event) {
        cli_err("add needs --in SECONDS or --at TIMESTAMP "
                "(or --cron EXPR, --watch PATH, --web URL or --event SPEC)");
        goto done;
    }
    long long now = (long long)time(NULL);
    long long due = at;
    if (have_in) {
        if (in > LLONG_MAX - now) {
            cli_err("add: --in is too large");
            goto done;
        }
        due = now + in;
    }
    char *out = NULL, *err = NULL;
    long long id = 0;
    int arc = have_event
        ? agent_schedule_add_event_speaker(title, msg, event, speaker, now,
                                           &id, json, &out, &err)
        : have_watch
          ? agent_schedule_add_watch_speaker(title, msg, watch, speaker, now,
                                             &id, json, &out, &err)
          : have_web
            ? agent_schedule_add_web_speaker(title, msg, web, speaker, now,
                                             &id, json, &out, &err)
            : have_cron
              ? agent_schedule_add_cron_speaker(title, msg, cron, speaker,
                                                now, &id, json, &out, &err)
              : agent_schedule_add_speaker(title, msg, speaker, due, every,
                                           now, &id, json, &out, &err);
    if (arc != 0) {
        api_err(err);
        free(err);
        goto done;
    }
    free(err);
    print_message(out);
    free(out);
    rc = 0;
done:
    kl_buf_free(&pos);
    return rc;
}

static int cmd_cancel(int argc, char **argv, int json) {
    const char *ids = NULL;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--json")) json = 1;
        else if ((!strcmp(a, "--id") || !strcmp(a, "-i"))) {
            if (++i >= argc) { cli_err("cancel: --id needs a value"); return 1; }
            if (ids) { cli_err("cancel: reminder id given twice"); return 1; }
            ids = argv[i];
        } else if (a[0] == '-' && a[1]) {
            cli_err("cancel: unknown option: %s", a);
            return 1;
        } else if (!ids) {
            ids = a;
        } else {
            cli_err("cancel: unexpected argument: %s", a);
            return 1;
        }
    }
    if (!ids) {
        cli_err("cancel needs a reminder ID (see `kepler schedule list`)");
        return 1;
    }
    long long id = 0;
    if (parse_ll(ids, &id) != 0 || id <= 0) {
        cli_err("cancel: reminder id must be a positive integer: %s", ids);
        return 1;
    }
    char *out = NULL, *err = NULL;
    if (agent_schedule_cancel(id, json, &out, &err) != 0) {
        api_err(err);
        free(err);
        return 1;
    }
    free(err);
    print_message(out);
    free(out);
    return 0;
}

static int cmd_list(int argc, char **argv, int json) {
    int limit = 0, want_limit = 0, history = 0;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--json")) json = 1;
        else if (!strcmp(a, "--history") || !strcmp(a, "--log")) history = 1;
        else if (!strcmp(a, "--limit") || !strcmp(a, "-n")) {
            if (++i >= argc) { cli_err("list: --limit needs a value"); return 1; }
            if (parse_limit(argv[i], AGENT_SCHEDULE_MAX_JOBS, &limit, "list") != 0)
                return 1;
            want_limit = 1;
        } else if (a[0] == '-' && a[1]) {
            cli_err("list: unknown option: %s", a);
            return 1;
        } else {
            cli_err("list: unexpected argument: %s", a);
            return 1;
        }
    }
    (void)want_limit;
    char *out = NULL, *err = NULL;
    if (agent_schedule_list((long long)time(NULL), limit, history, json, &out,
                            &err) != 0) {
        api_err(err);
        free(err);
        return 1;
    }
    free(err);
    print_message(out);
    free(out);
    return 0;
}

static int cmd_run(int argc, char **argv, int json) {
    int speak = env_flag_on("KEPLER_SCHEDULE_SPEAK");
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--json")) json = 1;
        else if (!strcmp(argv[i], "--speak")) speak = 1;
        else {
            cli_err("run: unexpected argument: %s", argv[i]);
            return 1;
        }
    }
    char *out = NULL, *err = NULL;
    AgentScheduleRunStats st;
    if (agent_schedule_run_ex((long long)time(NULL), &st, json,
                              speak ? schedule_speak_callback : NULL, NULL,
                              &out, &err) != 0) {
        api_err(err);
        free(err);
        return 1;
    }
    free(err);
    if (!json && st.fired == 0 && st.deferred == 0 && st.expired == 0) {
        fputs("(no reminders due)\n", stdout);
    } else {
        print_message(out);
    }
    free(out);
    return 0;
}

static int cmd_log(int argc, char **argv, int json) {
    int limit = 0;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--json")) json = 1;
        else if (!strcmp(a, "--limit") || !strcmp(a, "-n")) {
            if (++i >= argc) { cli_err("log: --limit needs a value"); return 1; }
            if (parse_limit(argv[i], 500, &limit, "log") != 0) return 1;
        } else if (a[0] == '-' && a[1]) {
            cli_err("log: unknown option: %s", a);
            return 1;
        } else {
            cli_err("log: unexpected argument: %s", a);
            return 1;
        }
    }
    char *out = NULL, *err = NULL;
    if (agent_schedule_log(limit, json, &out, &err) != 0) {
        api_err(err);
        free(err);
        return 1;
    }
    free(err);
    print_message(out);
    free(out);
    return 0;
}

static int cmd_next(int argc, char **argv, int json) {
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--json")) json = 1;
        else {
            cli_err("next: unexpected argument: %s", argv[i]);
            return 1;
        }
    }
    long long due = 0;
    char *err = NULL;
    if (agent_schedule_next(&due, &err) != 0) {
        api_err(err);
        free(err);
        return 1;
    }
    free(err);
    if (json) {
        printf("{\"next_due\":%lld}\n", due);
    } else if (due > 0) {
        char tb[40];
        fmt_time(due, tb, sizeof tb);
        printf("%s\n", tb);
    } else {
        puts("(no scheduled reminders)");
    }
    return 0;
}

static int cmd_path(int argc, char **argv, int json) {
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--json")) json = 1;
        else {
            cli_err("path: unexpected argument: %s", argv[i]);
            return 1;
        }
    }
    char *path = NULL, *err = NULL;
    if (agent_schedule_path(&path, &err) != 0) {
        api_err(err);
        free(err);
        return 1;
    }
    free(err);
    if (json) {
        fputs("{\"path\":", stdout);
        json_string(stdout, path);
        fputs("}\n", stdout);
    } else {
        printf("%s\n", path);
    }
    free(path);
    return 0;
}

// `kepler planner [--month YYYY-MM] [--out FILE] [--open] [--json]`:
// render a self-contained HTML dashboard from the schedule and queue stores.
static int mkdir_parents(const char *path) {
    if (!path || !strchr(path, '/')) return 0;
    char dir[1024];
    if (snprintf(dir, sizeof dir, "%s", path) >= (int)sizeof dir) return -1;
    char *slash = strrchr(dir, '/');
    if (!slash || slash == dir) return 0;
    *slash = 0;
    return kl_dir_create_p(dir, 0700, NULL, 0);
}

static int write_planner_file(const char *path, const char *data, size_t len,
                              char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!strcmp(path, "-")) {
        int rc = (len && fwrite(data, 1, len, stdout) != len) ? -1 : 0;
        if (fflush(stdout) != 0) rc = -1;
        if (rc != 0 && err && cap) snprintf(err, cap, "stdout write failed");
        return rc;
    }
    if (mkdir_parents(path) != 0) {
        if (err && cap) snprintf(err, cap, "cannot create parent directory");
        return -1;
    }
    return kl_write_file_atomic_bytes(path, data, len, 0644, err, cap);
}

static int open_planner_file(const char *path, char **err) {
    const char *av[] = { "xdg-open", path, NULL };
    KlProcessSpec spec = { 0 };
    spec.argv = av;
    spec.max_output = 1;
    spec.process_group = 1;
    spec.discard_stderr = 1;
    KlProcessResult res = { 0 };
    char perr[128] = "";
    if (kl_process_run_capture(&spec, &res, perr, sizeof perr) != 0 ||
        res.exit_code != 0) {
        kl_process_result_free(&res);
        if (err) *err = kl_asprintf("ERROR: xdg-open could not open %s.", path);
        return -1;
    }
    kl_process_result_free(&res);
    return 0;
}

int planner_cmd(int argc, char **argv, int json) {
    long long now = (long long)time(NULL);
    struct tm ltm;
    time_t tt = (time_t)now;
    if (kl_time_local(tt, &ltm) != 0) {
        cli_err("planner: cannot read local time");
        return 1;
    }
    int year = ltm.tm_year + 1900, month = ltm.tm_mon + 1;
    const char *out = NULL, *month_arg = NULL;
    int do_open = 0, do_serve = 0, have_port = 0, port_arg = 8765;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--json")) { json = 1; continue; }
        if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
            fputs("usage: kepler planner [--month YYYY-MM] [--out FILE] "
                  "[--open] [--json]\n"
                  "       kepler planner --serve [--port N] [--json]\n"
                  "\n"
                  "Renders a self-contained HTML dashboard of local reminders\n"
                  "(month calendar and upcoming jobs), system/file/web triggers,\n"
                  "the persistent task queue and firing history. Without --out\n"
                  "it writes ~/.local/share/kepler/planner.html; --out - prints\n"
                  "the HTML to stdout; --open launches xdg-open on the file.\n"
                  "--serve starts a loopback-only interactive web UI on\n"
                  "127.0.0.1 (default port 8765, 0 picks a free port) with\n"
                  "forms to add/cancel reminders and manage the task queue.\n"
                  "--json prints {\"format\":\"kepler-planner-serve\",\"url\":...,\n"
                  "\"port\":N} when serving, or the file result otherwise.\n",
                  stdout);
            return 0;
        }
        if (!strcmp(a, "--month")) {
            if (++i >= argc) { cli_err("planner: --month needs YYYY-MM"); return 1; }
            month_arg = argv[i];
            continue;
        }
        if (!strcmp(a, "--out") || !strcmp(a, "-o")) {
            if (++i >= argc) { cli_err("planner: --out needs a file path"); return 1; }
            out = argv[i];
            continue;
        }
        if (!strcmp(a, "--open")) { do_open = 1; continue; }
        if (!strcmp(a, "--serve")) { do_serve = 1; continue; }
        if (!strcmp(a, "--port")) {
            if (++i >= argc) { cli_err("planner: --port needs a number"); return 1; }
            char *end = NULL;
            errno = 0;
            long v = strtol(argv[i], &end, 10);
            if (errno || !end || end == argv[i] || *end || v < 0 || v > 65535) {
                cli_err("planner: --port must be 0..65535: %s", argv[i]);
                return 1;
            }
            port_arg = (int)v;
            have_port = 1;
            continue;
        }
        cli_err("planner: unexpected argument: %s", a);
        return 1;
    }
    if (do_serve) {
        if (out || do_open) {
            cli_err("planner: --serve cannot be combined with --out or --open");
            return 1;
        }
        if (month_arg) {
            cli_err("planner: --serve cannot be combined with --month "
                    "(use the month links in the page)");
            return 1;
        }
        return planner_serve_run(port_arg, json);
    }
    if (have_port) {
        cli_err("planner: --port requires --serve");
        return 1;
    }
    if (month_arg) {
        int y = 0, m = 0, used = 0;
        if (sscanf(month_arg, "%4d-%2d%n", &y, &m, &used) != 2 ||
            month_arg[used] != 0 || y < 1970 || y > 9999 || m < 1 || m > 12) {
            cli_err("planner: --month must be YYYY-MM (e.g. 2026-12): %s",
                    month_arg);
            return 1;
        }
        year = y;
        month = m;
    }
    char *path = out ? strdup(out) : NULL;
    if (!out) {
        char dir[PATH_MAX];
        if (kl_platform_app_dir(KLLM_APPDIR_DATA, "kepler", dir,
                                sizeof dir) == 0)
            path = kl_asprintf("%s/planner.html", dir);
        if (!path) {
            cli_err("planner: cannot locate output path "
                    "(set HOME, XDG_DATA_HOME or --out)");
            return 1;
        }
    }
    if (!strcmp(path, "-") && do_open) {
        cli_err("planner: --open needs a file, not --out -");
        free(path);
        return 1;
    }
    AgentScheduleSnapshot sched;
    AgentQueueSnapshot queue;
    memset(&sched, 0, sizeof sched);
    memset(&queue, 0, sizeof queue);
    char *err = NULL;
    if (agent_schedule_snapshot(now, 100, &sched, &err) != 0 ||
        agent_queue_snapshot(now, NULL, &queue, &err) != 0) {
        api_err(err);
        free(err);
        agent_schedule_snapshot_free(&sched);
        agent_queue_snapshot_free(&queue);
        free(path);
        return 1;
    }
    char *html = agent_planner_render_html(now, year, month, &sched, &queue, &err);
    agent_schedule_snapshot_free(&sched);
    agent_queue_snapshot_free(&queue);
    if (!html) {
        api_err(err);
        free(err);
        free(path);
        return 1;
    }
    char werr[256] = "";
    if (write_planner_file(path, html, strlen(html), werr, sizeof werr) != 0) {
        cli_err("planner: cannot write %s: %s", path,
                werr[0] ? werr : "write failed");
        free(html);
        free(path);
        return 1;
    }
    free(html);
    if (!strcmp(path, "-")) {
        free(path);
        return 0;
    }
    if (json) {
        fputs("{\"format\":\"kepler-planner\",\"path\":", stdout);
        json_string(stdout, path);
        printf(",\"month\":\"%04d-%02d\"}\n", year, month);
    } else {
        printf("planner: %s\n", path);
    }
    int rc = 0;
    if (do_open) {
        char *oerr = NULL;
        if (open_planner_file(path, &oerr) != 0) {
            api_err(oerr);
            free(oerr);
            rc = 1;
        }
    }
    free(path);
    return rc;
}

static void usage(FILE *f) {
    fputs(
        "usage: kepler schedule <command> [options]\n"
        "  list [--limit N] [--history] [--json]\n"
        "  add MESSAGE|--message TEXT\n"
        "      (--in DURATION | --at UNIX_TIME | --cron EXPR | --watch PATH |\n"
        "       --web URL | --event SPEC)\n"
        "      [--title TITLE] [--every DURATION] [--speaker NAME] [--json]\n"
        "  cancel ID [--json]\n"
        "  run [--speak] [--json]             fire due reminders once\n"
        "  log [--limit N] [--json]           fired-reminder history\n"
        "  next [--json]                      earliest pending due time\n"
        "  path [--json]\n"
        "  daemon [--interval DURATION] [--speak] [--json]  foreground loop\n"
        "  help\n"
        "\n"
        "`kepler planner [--month YYYY-MM] [--out FILE] [--open]` renders a\n"
        "visual HTML dashboard of reminders, triggers, queue and history;\n"
        "`kepler planner --serve [--port N]` serves an interactive loopback UI.\n"
        "\n"
        "Durations accept seconds or s/m/h/d/w suffixes (e.g. 30m, 2h).\n"
        "--cron takes a 5-field expression \"min hour day month weekday\" in\n"
        "local time (or @hourly/@daily/@weekly/@monthly/@yearly) and cannot\n"
        "be combined with --in/--at/--every. --watch PATH arms a reminder on\n"
        "file metadata changes (cannot be combined with --in/--at/--cron/\n"
        "--every). --web URL polls a page and fires when its readable text\n"
        "changes (cannot be combined with --in/--at/--cron/--watch/--every).\n"
        "--event SPEC triggers on system state changes: proc:NAME (process\n"
        "running/stopped), power:ac (AC online/offline) or net:IFACE (link\n"
        "up/down); cannot be combined with --in/--at/--cron/--every/--watch/\n"
        "--web.\n"
        "Reminders are stored in local JSONL (default\n"
        "~/.local/share/kepler/schedule/, override KEPLER_SCHEDULE_DIR).\n"
        "`run` and `daemon` deliver due reminders with notify-send and log\n"
        "them to history; missed repeats collapse into one firing.\n"
        "--speaker NAME targets a reminder at an enrolled voice/face profile;\n"
        "it is only delivered while that person is present in the fresh\n"
        "presence snapshot (voice or camera), is deferred for up to 30 minutes\n"
        "while they are away and recorded as missed if the window expires.\n"
        "--speak (or KEPLER_SCHEDULE_SPEAK=1) also announces fired reminders\n"
        "through the native TTS voice and audio backend; in daemon mode\n"
        "speech runs on a background queue so reminders and watchdog\n"
        "heartbeats keep flowing.\n",
        f);
}

int schedule_cmd(int argc, char **argv, int json) {
    if (argc <= 0) return cmd_list(0, NULL, json);
    if (!strcmp(argv[0], "--json")) return schedule_cmd(argc - 1, argv + 1, 1);
    const char *sub = argv[0];
    if (!strcmp(sub, "list") || !strcmp(sub, "ls"))
        return cmd_list(argc - 1, argv + 1, json);
    if (!strcmp(sub, "add") || !strcmp(sub, "remind") ||
        !strcmp(sub, "at"))
        return cmd_add(argc - 1, argv + 1, json);
    if (!strcmp(sub, "cancel") || !strcmp(sub, "rm") ||
        !strcmp(sub, "delete"))
        return cmd_cancel(argc - 1, argv + 1, json);
    if (!strcmp(sub, "run") || !strcmp(sub, "tick") ||
        !strcmp(sub, "check"))
        return cmd_run(argc - 1, argv + 1, json);
    if (!strcmp(sub, "log") || !strcmp(sub, "history"))
        return cmd_log(argc - 1, argv + 1, json);
    if (!strcmp(sub, "next"))
        return cmd_next(argc - 1, argv + 1, json);
    if (!strcmp(sub, "path") || !strcmp(sub, "where"))
        return cmd_path(argc - 1, argv + 1, json);
    if (!strcmp(sub, "daemon"))
        return schedule_daemon_cmd(argc - 1, argv + 1, json);
    if (!strcmp(sub, "help") || !strcmp(sub, "-h") || !strcmp(sub, "--help")) {
        usage(stdout);
        return 0;
    }
    cli_err("unknown command: %s", sub);
    usage(stderr);
    return 1;
}

// ---- foreground daemon -----------------------------------------------------

static volatile sig_atomic_t g_sched_stop;
static DaemonChatState *g_chat_state;
static KlMutex *g_print_mu;
static KlMutex *g_queue_mu;
static KlCond *g_queue_cv;
static int g_sched_sync_once;
static void sched_sync_init(void) {
    g_print_mu = kl_mutex_new();
    g_queue_mu = kl_mutex_new();
    g_queue_cv = kl_cond_new();
}
static void sched_sync(void) { kl_once(&g_sched_sync_once, sched_sync_init); }
static int g_queue_tick;
static int g_queue_stop;
static int g_queue_rc;
static volatile sig_atomic_t g_queue_cancel;

static void sched_stop_handler(int sig) {
    (void)sig;
    g_sched_stop = 1;
    g_queue_cancel = 1;
}

static void print_stdout_locked(const char *s) {
    if (!s) return;
    sched_sync();
    kl_mutex_lock(g_print_mu);
    fputs(s, stdout);
    fflush(stdout);
    kl_mutex_unlock(g_print_mu);
}

typedef struct {
    int json;
} DaemonQueueArg;

// Queue worker thread: runs due background tasks while the main loop keeps
// delivering reminders and systemd watchdog heartbeats. The thread is the
// only reader/writer of the queue for the daemon lifetime; store mutations
// still use queue.lock so `kepler queue list/show/add/cancel` remain safe.
static void *daemon_queue_worker(void *arg) {
    DaemonQueueArg *qa = arg;
    sched_sync();
    for (;;) {
        kl_mutex_lock(g_queue_mu);
        while (!g_queue_tick && !g_queue_stop && !g_queue_cancel)
            kl_cond_wait(g_queue_cv, g_queue_mu);
        int stop = g_queue_stop || g_queue_cancel;
        int run = !stop && g_queue_tick;
        g_queue_tick = 0;
        kl_mutex_unlock(g_queue_mu);
        if (stop) break;
        if (!run) continue;
        char *qout = NULL, *qerr = NULL;
        AgentQueueRunStats qst;
        long long now = (long long)time(NULL);
        if (agent_queue_run_locked(now, 0, qa->json, &qst, &qout, &qerr) != 0) {
            const char *qs = qerr ? qerr : "unknown error";
            if (!strncmp(qs, "ERROR: ", 7)) qs += 7;
            kl_mutex_lock(g_print_mu);
            fprintf(stderr, "kepler daemon: queue: %s\n", qs);
            fflush(stderr);
            kl_mutex_unlock(g_print_mu);
            free(qerr);
            free(qout);
            kl_mutex_lock(g_queue_mu);
            g_queue_rc = 1;
            kl_mutex_unlock(g_queue_mu);
            break;
        }
        free(qerr);
        if (qout && (qst.ran > 0 || qst.recovered > 0))
            print_stdout_locked(qout);
        free(qout);
    }
    return NULL;
}

// Best-effort sd_notify(3) equivalent: send one datagram state line to the
// $NOTIFY_SOCKET unix socket (filesystem path or "@abstract" name) without
// linking libsystemd. Returns 0 when no socket is configured or on success.
static int sd_notify_send(const char *state, char *err, size_t cap) {
    const char *sock = getenv("NOTIFY_SOCKET");
    if (!sock || !*sock) return 0;
    return kl_socket_local_dgram_send(sock, state, strlen(state), err, cap);
}

// Half the watchdog period from $WATCHDOG_USEC, in milliseconds, or 0 when
// systemd did not request a watchdog. Invalid or tiny values are ignored.
static long long watchdog_half_ms(void) {
    const char *s = getenv("WATCHDOG_USEC");
    if (!s || !*s) return 0;
    errno = 0;
    char *end = NULL;
    long long usec = strtoll(s, &end, 10);
    if (errno || end == s || *end || usec <= 0) return 0;
    long long ms = usec / 2000;
    if (ms < 10) ms = 10;
    return ms;
}

typedef void (*DaemonSleepPollFn)(void *ctx);

// Sleep up to `seconds`, keeping chat-state and watchdog handling. When
// `poll` is set it runs every ~1s inside the sleep so live sensor events are
// drained without shortening the reminder interval.
static void daemon_sleep_ex(long long seconds, DaemonSleepPollFn poll,
                            void *poll_ctx) {
    long long remain_ms = seconds * 1000;
    long long hb_ms = watchdog_half_ms();
    long long hb_acc = 0;
    long long poll_acc = 0;
    while (!g_sched_stop && remain_ms > 0) {
        long long step = remain_ms > 100 ? 100 : remain_ms;
        if (g_chat_state) daemon_chat_state_poll(g_chat_state, (int)step);
        else kl_sleep_ms((int)step);
        remain_ms -= step;
        if (hb_ms > 0) {
            hb_acc += step;
            if (hb_acc >= hb_ms && remain_ms > 0) {
                hb_acc = 0;
                sd_notify_send("WATCHDOG=1", NULL, 0);
            }
        }
        if (poll) {
            poll_acc += step;
            if (poll_acc >= 1000 && !g_sched_stop) {
                poll_acc = 0;
                poll(poll_ctx);
            }
        }
    }
}

static void daemon_sleep(long long seconds) {
    daemon_sleep_ex(seconds, NULL, NULL);
}

static int daemon_sensors_drain_with(const SensorRegistry *reg,
                                     const SensorPolicyConfig *pcfg,
                                     long long now_ms, SchedSpeakQueue *speakq,
                                     const SensorModel *model,
                                     const DeliberatorHooks *hooks,
                                     void *hooks_ctx, DaemonSensorSinkFn sink,
                                     void *sink_ctx, SensorIngestBatch *batch,
                                     char **err) {
    if (err) *err = NULL;
    if (batch) memset(batch, 0, sizeof *batch);
    if (now_ms <= 0) now_ms = kl_real_ms();

    SensorModel local_model;
    if (!model) {
        sensor_model_init(&local_model);
        model = &local_model;
    }
    SensorHooksCtx hctx;
    DeliberatorHooks real_hooks;
    const DeliberatorHooks *use_hooks = hooks;
    void *use_ctx = hooks_ctx;
    if (!use_hooks) {
        sensor_hooks_init(&real_hooks, &hctx, speakq);
        use_hooks = &real_hooks;
        use_ctx = &hctx;
    }
    SensorIngestOutcome outcomes[16];
    memset(outcomes, 0, sizeof outcomes);
    SensorIngestBatch b;
    memset(&b, 0, sizeof b);
    char e[256] = "";
    if (sensor_ingest_drain(reg, pcfg, now_ms, model, use_hooks, use_ctx,
                            outcomes, 16, &b, e, sizeof e) < 0) {
        if (err) *err = kl_asprintf("ERROR: %s",
                                    e[0] ? e : "sensor inbox drain failed");
        return -1;
    }
    if (sink) {
        for (int i = 0; i < 16; i++)
            if (outcomes[i].escalated) sink(&outcomes[i], sink_ctx);
    }
    if (batch) *batch = b;
    return 0;
}

int schedule_daemon_sensors_tick_ex(long long now_ms, SchedSpeakQueue *speakq,
                                    const SensorModel *model,
                                    const DeliberatorHooks *hooks, void *hooks_ctx,
                                    DaemonSensorSinkFn sink, void *sink_ctx,
                                    SensorIngestBatch *batch, char **err) {
    if (err) *err = NULL;
    if (batch) memset(batch, 0, sizeof *batch);
    if (now_ms <= 0) now_ms = kl_real_ms();
    int purged = 0;
    char e[256] = "";
    if (fast_memory_purge(now_ms, &purged, e, sizeof e) != 0) {
        if (err) *err = kl_asprintf("ERROR: %s", e[0] ? e : "fast memory purge failed");
        return -1;
    }
    SensorPolicyConfig pcfg;
    if (sensor_policy_load(&pcfg, e, sizeof e) != 0) {
        if (err) *err = kl_asprintf("ERROR: %s", e[0] ? e : "sensor policy load failed");
        return -1;
    }
    SensorRegistry reg;
    memset(&reg, 0, sizeof reg);
    if (sensors_load(&reg, e, sizeof e) != 0) {
        if (err) *err = kl_asprintf("ERROR: %s", e[0] ? e : "sensor registry load failed");
        return -1;
    }
    char *derr = NULL;
    if (daemon_sensors_drain_with(&reg, &pcfg, now_ms, speakq, model, hooks,
                                  hooks_ctx, sink, sink_ctx, batch,
                                  &derr) != 0) {
        if (err) *err = derr;
        else free(derr);
        return -1;
    }
    EpisodeReport rep;
    if (episode_consolidate(&reg, &pcfg.episodes, now_ms, &rep, e, sizeof e) != 0) {
        if (err) *err = kl_asprintf("ERROR: %s", e[0] ? e : "episode consolidation failed");
        return -1;
    }
    return 0;
}

int schedule_daemon_sensors_tick(long long now_ms, char **err) {
    return schedule_daemon_sensors_tick_ex(now_ms, NULL, NULL, NULL, NULL, NULL,
                                           NULL, NULL, err);
}

typedef struct {
    int json;
    EventDispatcher *disp;
} DaemonSensorSinkCtx;

static int daemon_dispatch_enqueue(void *ctx, const char *task_id,
                                   const char *prompt,
                                   const DispatchBudget *budget,
                                   long long *queue_id_out, char *err,
                                   size_t cap) {
    (void)ctx;
    if (err && cap) err[0] = 0;
    if (!task_id || !prompt || !budget) {
        if (err && cap) snprintf(err, cap, "agent queue: invalid task");
        return -1;
    }
    const char *rules[EVENT_DISPATCH_AUTONOMOUS_POLICY_MAX];
    int nrules = event_dispatcher_autonomous_policy(
        rules, EVENT_DISPATCH_AUTONOMOUS_POLICY_MAX);
    AgentQueueAgentSpec spec;
    memset(&spec, 0, sizeof spec);
    spec.prompt = prompt;
    spec.mode = "agent";
    spec.max_steps = budget->max_steps;
    spec.policy = (const char *const *)rules;
    spec.npolicy = nrules;
    spec.allow_tools = 1;
    spec.auto_approve = 0;
    spec.task_id = task_id;
    char mainp[PATH_MAX];
    if (slog_main_path(mainp, sizeof mainp) == 0 && mainp[0])
        spec.parent_session = mainp;
    long long now = (long long)time(NULL);
    long long timeout = budget->max_ms / 1000;
    if (timeout < 1) timeout = 1;
    char *e = NULL;
    long long id = 0;
    int rc = agent_queue_add_agent(&spec, now, 1, timeout, now, &id, 0, NULL,
                                   &e);
    if (rc != 0) {
        if (err && cap)
            snprintf(err, cap, "%s", e && *e ? e : "agent queue add failed");
        free(e);
        return -1;
    }
    free(e);
    if (queue_id_out) *queue_id_out = id;
    return 0;
}

static int daemon_category_is_safety(const char *cat) {
    if (!cat) return 0;
    return !strcmp(cat, "smoke") || !strcmp(cat, "fire") ||
           !strcmp(cat, "water") || !strcmp(cat, "fall") ||
           !strcmp(cat, "intrusion");
}

static void daemon_sensor_sink(const SensorIngestOutcome *o, void *ctx) {
    if (!o) return;
    DaemonSensorSinkCtx *sc = (DaemonSensorSinkCtx *)ctx;
    int json = sc ? sc->json : 0;
    DispatchResult dr;
    memset(&dr, 0, sizeof dr);
    int have_dr = 0;
    char derr[192] = "";
    if (sc && sc->disp) {
        const SensorEvent *root = NULL;
        for (int i = 0; i < o->escalation.window_count; i++) {
            if (!strcmp(o->escalation.window[i].event_id,
                        o->escalation.root_event_id)) {
                root = &o->escalation.window[i];
                break;
            }
        }
        if (!root && o->escalation.window_count > 0)
            root = &o->escalation.window[0];
        DispatchEvent ev;
        memset(&ev, 0, sizeof ev);
        ev.source = EVENT_SRC_SENSOR;
        ev.type = o->escalation.category;
        ev.zone = root ? root->zone : NULL;
        ev.sensor_id = root ? root->sensor_id : NULL;
        char detail[400] = "";
        if (root && root->detail[0])
            snprintf(detail, sizeof detail, "%s", root->detail);
        if (!detail[0] && o->decision.message[0])
            snprintf(detail, sizeof detail, "%s", o->decision.message);
        ev.text = detail;
        ev.safety_critical = daemon_category_is_safety(o->escalation.category);
        ev.wall_ms = kl_real_ms();
        if (event_dispatcher_dispatch(sc->disp, &ev, ev.wall_ms, &dr, derr,
                                      sizeof derr) == 0)
            have_dr = 1;
    }
    kl_mutex_lock(g_print_mu);
    if (json) {
        fputs("{\"format\":\"kepler-schedule-daemon\",\"version\":1,"
              "\"event\":\"sensor_escalation\",\"category\":", stdout);
        json_string(stdout, o->escalation.category);
        printf(",\"severity\":%d,\"escalation_id\":", o->escalation.severity);
        json_string(stdout, o->escalation.escalation_id);
        printf(",\"notify\":%d,\"model_used\":%d,\"message\":",
               o->decision.notify ? 1 : 0, o->model_used ? 1 : 0);
        json_string(stdout, o->decision.message);
        printf(",\"spoken\":%d,\"mic_started\":%d,\"messages\":%d,"
               "\"calls\":%d,\"hook_failures\":%d",
               o->deliberator.spoken, o->deliberator.mic_started,
               o->deliberator.messages, o->deliberator.calls,
               o->deliberator.failures);
        if (have_dr) {
            fputs(",\"dispatch\":", stdout);
            json_string(stdout, dispatch_action_name(dr.plan.action));
            if (dr.suppressed) fputs(",\"dispatch_suppressed\":1", stdout);
            if (dr.queue_id) printf(",\"dispatch_queue_id\":%lld", dr.queue_id);
            if (dr.task_id[0]) {
                fputs(",\"dispatch_task_id\":", stdout);
                json_string(stdout, dr.task_id);
            }
        }
        fputs("}\n", stdout);
    } else {
        printf("sensor escalation: %s (spoken=%d mic=%d msg=%d call=%d failed=%d",
               o->decision.message[0] ? o->decision.message : o->escalation.reason,
               o->deliberator.spoken, o->deliberator.mic_started,
               o->deliberator.messages, o->deliberator.calls,
               o->deliberator.failures);
        if (have_dr) {
            printf(" dispatch=%s", dispatch_action_name(dr.plan.action));
            if (dr.suppressed) printf(" suppressed");
            if (dr.queue_id) printf(" queue=#%lld", dr.queue_id);
            if (dr.task_id[0]) printf(" task=%s", dr.task_id);
        }
        printf(")\n");
    }
    if (o->deliberator.failures > 0)
        fprintf(stderr, "kepler daemon: sensor hooks: %s\n",
                o->deliberator.error[0] ? o->deliberator.error : "action failed");
    if (derr[0])
        fprintf(stderr, "kepler daemon: dispatch: %s\n", derr);
    fflush(stdout);
    fflush(stderr);
    kl_mutex_unlock(g_print_mu);
}

typedef struct {
    SchedSpeakQueue *speakq;
    int json;
    SensorDetectorState det;
    EventDispatcher disp;
    long long last_err_ms;
    char last_err[192];
} DaemonSensorPoller;

static void daemon_poller_note(DaemonSensorPoller *p, const char *msg) {
    if (!p || !msg || !*msg) return;
    long long now = kl_real_ms();
    if (!strcmp(p->last_err, msg) && now - p->last_err_ms < 10000) return;
    snprintf(p->last_err, sizeof p->last_err, "%s", msg);
    p->last_err_ms = now;
    kl_mutex_lock(g_print_mu);
    fprintf(stderr, "kepler daemon: sensors: %s\n", msg);
    fflush(stderr);
    kl_mutex_unlock(g_print_mu);
}

static void daemon_sensor_poll_once(void *ctx) {
    DaemonSensorPoller *p = (DaemonSensorPoller *)ctx;
    if (!p) return;
    char e[256] = "";
    SensorPolicyConfig pcfg;
    if (sensor_policy_load(&pcfg, e, sizeof e) != 0) {
        daemon_poller_note(p, e[0] ? e : "sensor policy load failed");
        return;
    }
    SensorRegistry reg;
    memset(&reg, 0, sizeof reg);
    if (sensors_load(&reg, e, sizeof e) != 0) {
        daemon_poller_note(p, e[0] ? e : "sensor registry load failed");
        return;
    }
    char perr[192] = "";
    if (sensor_detector_poll_presence(&reg, &p->det, kl_real_ms(), perr,
                                      sizeof perr) < 0)
        daemon_poller_note(p, perr[0] ? perr : "presence detector failed");
    char *derr = NULL;
    DaemonSensorSinkCtx sctx = { p->json, &p->disp };
    if (daemon_sensors_drain_with(&reg, &pcfg, kl_real_ms(), p->speakq, NULL,
                                  NULL, NULL, daemon_sensor_sink, &sctx, NULL,
                                  &derr) != 0)
        daemon_poller_note(p, derr && derr[0] ? derr : "sensor drain failed");
    free(derr);
}

static int daemon_ensure_live_sensor(const char *group, const char *kind,
                                     const char *alias, const char *zone,
                                     int *created, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (created) *created = 0;
    SensorRegistry reg;
    memset(&reg, 0, sizeof reg);
    char e[200] = "";
    if (sensors_load(&reg, e, sizeof e) != 0) {
        if (err && cap) snprintf(err, cap, "sensor registry: %s",
                                 e[0] ? e : "load failed");
        return -1;
    }
    if (sensor_detector_find_any(&reg, group) >= 0) return 0;
    SensorInfo s;
    memset(&s, 0, sizeof s);
    snprintf(s.kind, sizeof s.kind, "%s", kind);
    snprintf(s.alias, sizeof s.alias, "%s", alias);
    snprintf(s.zone, sizeof s.zone, "%s", zone);
    if (sensor_add(&reg, &s, e, sizeof e) < 0) {
        if (err && cap) snprintf(err, cap, "sensor registry: %s",
                                 e[0] ? e : "add failed");
        return -1;
    }
    if (sensors_save(&reg, e, sizeof e) != 0) {
        if (err && cap) snprintf(err, cap, "sensor registry: %s",
                                 e[0] ? e : "save failed");
        return -1;
    }
    if (created) *created = 1;
    return 0;
}

#define DAEMON_MIC_RATE 16000
#define DAEMON_MIC_BLOCK 320 // 20 ms

typedef struct {
    volatile int stop;
    KlThread *thread;
    SensorDetectorState st;
    int logged;
} DaemonMicDetector;

static void daemon_mic_log_once(DaemonMicDetector *m, const char *msg) {
    if (!m || m->logged) return;
    m->logged = 1;
    kl_mutex_lock(g_print_mu);
    fprintf(stderr, "kepler daemon: mic detector: %s\n",
            msg && *msg ? msg : "capture failed");
    fflush(stderr);
    kl_mutex_unlock(g_print_mu);
}

static void *daemon_mic_worker(void *arg) {
    DaemonMicDetector *m = (DaemonMicDetector *)arg;
    AudioCapture *cap = NULL;
    SensorRegistry reg;
    memset(&reg, 0, sizeof reg);
    int have_reg = 0;
    long long last_load = 0;
    short buf[DAEMON_MIC_BLOCK];
    while (!m->stop) {
        long long now = kl_real_ms();
        if (now - last_load >= 1000 || !have_reg) {
            char e[200] = "";
            have_reg = sensors_load(&reg, e, sizeof e) == 0;
            last_load = now;
        }
        int usable = have_reg && sensor_detector_find_sensor(&reg, "mic") >= 0;
        if (!usable) {
            if (cap) {
                audio_capture_close(cap);
                cap = NULL;
            }
            kl_sleep_ms(m->stop ? 0 : 200);
            continue;
        }
        if (!cap) {
            cap = audio_capture_open(DAEMON_MIC_RATE);
            if (!cap) {
                const char *ae = audio_error();
                daemon_mic_log_once(m, ae && *ae ? ae : "audio capture unavailable");
                for (int i = 0; i < 10 && !m->stop; i++) kl_sleep_ms(100);
                continue;
            }
        }
        int got = audio_capture_read(cap, buf, DAEMON_MIC_BLOCK, 100);
        if (got < 0) {
            daemon_mic_log_once(m, "audio capture read failed");
            audio_capture_close(cap);
            cap = NULL;
            kl_sleep_ms(m->stop ? 0 : 500);
            continue;
        }
        if (got == 0) continue;
        char e[160] = "";
        if (sensor_detector_feed_pcm(&reg, &m->st, buf, got, DAEMON_MIC_RATE,
                                     kl_real_ms(), e, sizeof e) != 0)
            daemon_mic_log_once(m, e[0] ? e : "event submit failed");
    }
    if (cap) audio_capture_close(cap);
    return NULL;
}

static DaemonMicDetector *daemon_mic_start(void) {
    DaemonMicDetector *m = calloc(1, sizeof *m);
    if (!m) return NULL;
    sensor_detector_state_init(&m->st);
    char e[128] = "";
    m->thread = kl_thread_start(daemon_mic_worker, m, e, sizeof e);
    if (!m->thread) {
        free(m);
        return NULL;
    }
    return m;
}

static void daemon_mic_stop(DaemonMicDetector *m) {
    if (!m) return;
    m->stop = 1;
    if (m->thread) {
        kl_thread_join(m->thread, NULL, 0);
        kl_thread_free(m->thread);
        m->thread = NULL;
    }
    free(m);
}

static int daemon_usage_error(const char *msg, const char *arg) {
    if (arg) cli_err("%s: %s", msg, arg);
    else cli_err("%s", msg);
    fputs("usage: kepler daemon [--interval DURATION] [--speak] "
          "[--camera [--camera-source SOURCE]] [--sensors] [--mic] [--json]\n",
          stderr);
    return 1;
}

static const char *daemon_camera_source(const char *opt) {
    if (opt && *opt) return opt;
    const char *env = getenv("KEPLER_VIDEO_SRC");
    if (env && *env) return env;
#if !defined(_WIN32)
    if (kl_file_readable("/dev/video0")) return "v4l2:/dev/video0";
#endif
    return "synthetic";
}

// Unlock the daemon's at-rest stores once at startup. Headless runs get the
// passphrase from KEPLER_ATREST_PASSPHRASE / KEPLER_ATREST_PASSPHRASE_FILE
// (systemd credential); plaintext-only directories do not require a phrase.
static int daemon_unlock_atrest(const char *sched_path, char **err) {
    int need = kl_atrest_explicit_configured();
    if (!need && sched_path && *sched_path &&
        kl_atrest_file_is_encrypted(sched_path) == 1)
        need = 1;
    char *qpath = NULL;
    if (agent_queue_path(&qpath, NULL) == 0 && qpath) {
        if (kl_atrest_file_is_encrypted(qpath) == 1) need = 1;
        free(qpath);
    }
    if (!need && sched_path && *sched_path) {
        const char *slash = strrchr(sched_path, '/');
        if (slash) {
            char *hpath = kl_asprintf("%.*s/history.jsonl",
                                      (int)(slash - sched_path), sched_path);
            if (hpath) {
                if (kl_atrest_file_is_encrypted(hpath) == 1) need = 1;
                free(hpath);
            }
        }
    }
    if (!need && kl_atrest_file_is_encrypted(sensors_path()) == 1) need = 1;
    if (!need && kl_atrest_file_is_encrypted(fast_memory_path()) == 1) need = 1;
    if (!need && kl_atrest_file_is_encrypted(sensor_policy_path()) == 1)
        need = 1;
    if (!need) {
        char *mpath = NULL, *merr = NULL;
        if (agent_memory_path(&mpath, &merr) == 0 && mpath &&
            kl_atrest_file_is_encrypted(mpath) == 1)
            need = 1;
        free(mpath);
        free(merr);
    }
    if (!need) {
        char mainp[PATH_MAX];
        if (slog_main_path(mainp, sizeof mainp) == 0) {
            if (kl_atrest_file_is_encrypted(mainp) == 1) need = 1;
            static const char *const side[] = {
                ".meta", ".summary", ".kv",
            };
            for (size_t i = 0; !need && i < sizeof side / sizeof side[0];
                 i++) {
                char sp[PATH_MAX];
                if (snprintf(sp, sizeof sp, "%s%s", mainp, side[i]) <
                        (int)sizeof sp &&
                    kl_atrest_file_is_encrypted(sp) == 1)
                    need = 1;
            }
        }
    }
    if (!need) {
        char tabs[PATH_MAX];
        if (chat_tabs_state_path(tabs, sizeof tabs) == 0 &&
            kl_atrest_file_is_encrypted(tabs) == 1)
            need = 1;
    }
    if (!need) return 0;
    char e[256] = "";
    if (kl_atrest_unlock(e, sizeof e) != 0) {
        if (err)
            *err = kl_asprintf("ERROR: %s",
                               e[0] ? e : "cannot unlock encrypted stores");
        return -1;
    }
    return 0;
}

int schedule_daemon_cmd_ex(int argc, char **argv, int json,
                           const PerceptionBackend *camera_backend) {
    long long interval = 30;
    int speak = env_flag_on("KEPLER_SCHEDULE_SPEAK");
    int camera = 0;
    int sensors = 0;
    int mic = 0;
    const char *camera_source_opt = NULL;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--json")) json = 1;
        else if (!strcmp(a, "--speak")) speak = 1;
        else if (!strcmp(a, "--camera")) camera = 1;
        else if (!strcmp(a, "--sensors")) sensors = 1;
        else if (!strcmp(a, "--mic")) {
            mic = 1;
            sensors = 1;
        }
        else if (!strcmp(a, "--camera-source")) {
            if (++i >= argc)
                return daemon_usage_error("--camera-source needs a value", NULL);
            if (!argv[i][0])
                return daemon_usage_error("--camera-source cannot be empty", NULL);
            camera_source_opt = argv[i];
            camera = 1;
        } else if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
            fputs("usage: kepler daemon [--interval DURATION] [--speak] "
                  "[--camera [--camera-source SOURCE]] [--sensors] [--mic] [--json]\n"
                  "\n"
                  "Runs due reminders and queued tasks in a foreground loop\n"
                  "(default interval 30s, min 1s, max 24h). Queued tasks run\n"
                  "on a background worker thread so reminders and watchdog\n"
                  "heartbeats keep flowing; Ctrl-C/SIGTERM interrupts a\n"
                  "running child and leaves its task pending. Only one daemon\n"
                  "can run per schedule directory (daemon.lock); while\n"
                  "running it also holds the queue worker lock (worker.lock)\n"
                  "and recovers tasks left running by a crashed worker. Under\n"
                  "systemd (NOTIFY_SOCKET set) it sends READY=1, WATCHDOG=1\n"
                  "heartbeats honoring WATCHDOG_USEC, and STOPPING=1 on exit.\n"
                  "--speak (or KEPLER_SCHEDULE_SPEAK=1) reads fired reminders\n"
                  "aloud through the native voice on a background queue.\n"
                  "--camera starts the background perception worker (YuNet/SFace,\n"
                  "1 fps) that owns the camera and publishes presence.json for\n"
                  "chat and speaker-targeted reminders. The video source is\n"
                  "SOURCE (synthetic, v4l2[:DEV], dshow:NAME or ffmpeg:INPUT),\n"
                  "else KEPLER_VIDEO_SRC, else /dev/video0 if readable, else synthetic; no raw frame is saved.\n"
                  "--sensors drains detector events from <sensors>/inbox\n"
                  "(kepler sensor emit plus live camera presence events) through\n"
                  "sentinel -> deliberator using the validated\n"
                  "sensors/policy.json and real TTS/microphone/desktop-\n"
                  "notification hooks, then purges expired fast/episodic events\n"
                  "and consolidates old ones into compact long-term memory\n"
                  "episodes. Detector events are polled about once a second.\n"
                  "--mic (implies --sensors) runs the live microphone detector\n"
                  "(energy VAD): speech submits `speech` events and unusually\n"
                  "loud bursts submit `sound_anomaly` (escalated); it registers\n"
                  "a default `mic` sensor on first use and respects mute/disable.\n"
                  "--camera with --sensors registers a default `camera` sensor if\n"
                  "none exists so presence events flow into the sensor pipeline.\n",
                  stdout);
            return 0;
        } else if (!strcmp(a, "--interval") || !strcmp(a, "-i")) {
            if (++i >= argc) return daemon_usage_error("--interval needs a value", NULL);
            if (parse_duration(argv[i], 0, &interval) != 0 ||
                interval < 1 || interval > 86400)
                return daemon_usage_error("--interval must be between 1s and 24h",
                                          argv[i]);
        } else {
            return daemon_usage_error("unknown option", a);
        }
    }

    char *err = NULL;
    void *lock = agent_schedule_daemon_lock(&err);
    if (!lock) {
        api_err(err);
        free(err);
        return 1;
    }
    // Hold the queue worker lock for the daemon lifetime so explicit one-shot
    // `kepler queue run` workers do not race us. If another worker already
    // owns it, keep serving reminders and report why the queue is disabled.
    void *qlock = agent_queue_worker_lock(&err);
    if (!qlock) {
        const char *qs = err ? err : "unknown error";
        if (!strncmp(qs, "ERROR: ", 7)) qs += 7;
        fprintf(stderr, "kepler daemon: queue disabled: %s\n", qs);
        free(err);
        err = NULL;
    }
    char *path = NULL;
    if (agent_schedule_path(&path, &err) != 0) {
        api_err(err);
        free(err);
        if (qlock) kl_file_unlock(qlock);
        kl_file_unlock(lock);
        return 1;
    }
    if (daemon_unlock_atrest(path, &err) != 0) {
        api_err(err);
        free(err);
        free(path);
        if (qlock) kl_file_unlock(qlock);
        kl_file_unlock(lock);
        return 1;
    }
    SchedSpeakQueue *speakq = NULL;
    if (speak || sensors) {
        speakq = schedule_speak_queue_new(16);
        if (!speakq) {
            cli_err("cannot start the speech queue");
            free(path);
            if (qlock) kl_file_unlock(qlock);
            kl_file_unlock(lock);
            return 1;
        }
    }
    // Install the stop handlers before the camera worker starts publishing
    // presence: a SIGTERM arriving right after the first snapshot must be
    // handled (clean shutdown) instead of killing the daemon by default.
    g_sched_stop = 0;
    g_queue_cancel = 0;
    sched_sync();
    kl_mutex_lock(g_queue_mu);
    g_queue_tick = 0;
    g_queue_stop = 0;
    g_queue_rc = 0;
    kl_mutex_unlock(g_queue_mu);
    if (kl_signal_set_stop(sched_stop_handler) != 0) {
        cli_err("cannot install signal handlers");
        schedule_speak_queue_free(speakq);
        free(path);
        if (qlock) kl_file_unlock(qlock);
        kl_file_unlock(lock);
        return 1;
    }

    if (sensors) {
        char derr[256] = "";
        int created = 0;
        if (camera &&
            daemon_ensure_live_sensor("camera", "camera", "live-camera",
                                      "default", &created, derr,
                                      sizeof derr) != 0)
            fprintf(stderr, "kepler daemon: camera sensor: %s\n", derr);
        if (mic &&
            daemon_ensure_live_sensor("mic", "mic", "live-mic",
                                      "default", &created, derr,
                                      sizeof derr) != 0)
            fprintf(stderr, "kepler daemon: mic sensor: %s\n", derr);
    }
    const char *camera_source = camera ? daemon_camera_source(camera_source_opt)
                                       : NULL;
    PerceptionWorker *camera_worker = NULL;
    if (camera) {
        PerceptionWorkerConfig ccfg;
        perception_worker_config_defaults(&ccfg);
        ccfg.source = camera_source;
        char cerr[400] = "";
        camera_worker = perception_worker_start(&ccfg, camera_backend, cerr,
                                                sizeof cerr);
        if (!camera_worker) {
            cli_err("camera: %s",
                    cerr[0] ? cerr : "perception worker failed to start");
            schedule_speak_queue_free(speakq);
            free(path);
            if (qlock) kl_file_unlock(qlock);
            kl_file_unlock(lock);
            return 1;
        }
    }
    DaemonChatState *chat_state = NULL;
    {
        char cserr[256] = "";
        chat_state = daemon_chat_state_start(NULL, cserr, sizeof cserr);
        if (!chat_state)
            fprintf(stderr, "kepler daemon: chat state socket disabled: %s\n",
                    cserr[0] ? cserr : "cannot start the local socket");
        g_chat_state = chat_state;
    }
    int old_local_mode = slog_local_mode();
    slog_set_local_mode(1);
    long pid = kl_process_id();
    if (json) {
        printf("{\"format\":\"kepler-schedule-daemon\",\"version\":1,"
               "\"event\":\"started\",\"interval\":%lld,\"pid\":%ld,\"path\":",
               interval, pid);
        json_string(stdout, path ? path : "");
        if (camera_worker) {
            fputs(",\"camera\":true,\"camera_source\":", stdout);
            json_string(stdout, camera_source);
        }
        if (sensors) fputs(",\"sensors\":true", stdout);
        if (mic) fputs(",\"mic\":true", stdout);
        fputs("}\n", stdout);
    } else {
        printf("schedule daemon: watching %s every %llds (pid %ld)",
               path ? path : "?", interval, pid);
        if (camera_worker) printf("; camera %s", camera_source);
        if (sensors) printf("; sensors on");
        if (mic) printf("; mic live");
        fputs("; Ctrl-C to stop\n", stdout);
    }
    fflush(stdout);
    if (getenv("NOTIFY_SOCKET")) {
        char nerr[256] = "";
        if (sd_notify_send("READY=1", nerr, sizeof nerr) != 0)
            fprintf(stderr, "kepler daemon: cannot send READY=1 to "
                            "NOTIFY_SOCKET: %s\n",
                    nerr[0] ? nerr : "send failed");
    }

    KlThread *qthr = NULL;
    DaemonQueueArg qarg = { json };
    int qstarted = 0;
    if (qlock) {
        agent_queue_set_cancel_flag(&g_queue_cancel);
        qthr = kl_thread_start(daemon_queue_worker, &qarg, NULL, 0);
        if (qthr) {
            qstarted = 1;
        } else {
            agent_queue_set_cancel_flag(NULL);
            fprintf(stderr, "kepler daemon: queue worker thread failed\n");
        }
    }

    DaemonSensorPoller poller;
    memset(&poller, 0, sizeof poller);
    poller.speakq = speakq;
    poller.json = json;
    if (sensors) {
        sensor_detector_state_init(&poller.det);
        EventDispatcherConfig dcfg;
        event_dispatcher_config_default(&dcfg);
        (void)event_dispatcher_config_from_env(&dcfg);
        EventDispatcherOps dops = { daemon_dispatch_enqueue, NULL };
        event_dispatcher_init(&poller.disp, &dcfg, &dops, NULL);
    }
    DaemonMicDetector *mic_det = (sensors && mic) ? daemon_mic_start() : NULL;
    if (sensors && mic && !mic_det)
        fprintf(stderr, "kepler daemon: mic detector thread failed\n");
    int rc = 0;
    while (!g_sched_stop) {
        if (camera_worker && !perception_worker_running(camera_worker)) {
            char cerr[256];
            snprintf(cerr, sizeof cerr, "%s", perception_worker_error(camera_worker));
            if (!cerr[0]) snprintf(cerr, sizeof cerr, "perception worker exited");
            sched_sync();
            kl_mutex_lock(g_print_mu);
            fprintf(stderr, "kepler daemon: camera stopped: %s\n", cerr);
            if (json) {
                fputs("{\"format\":\"kepler-schedule-daemon\",\"version\":1,"
                      "\"event\":\"camera_stopped\",\"error\":", stdout);
                json_string(stdout, cerr);
                fputs("}\n", stdout);
            }
            fflush(stderr);
            fflush(stdout);
            kl_mutex_unlock(g_print_mu);
            perception_worker_stop(camera_worker);
            camera_worker = NULL;
        }
        long long now = (long long)time(NULL);
        char *out = NULL;
        AgentScheduleRunStats st;
        if (agent_schedule_run_ex(now, &st, json,
                                  speakq ? schedule_speak_queue_callback : NULL,
                                  speakq, &out, &err) != 0) {
            api_err(err);
            free(err);
            err = NULL;
            free(out);
            rc = 1;
            break;
        }
        free(err);
        err = NULL;
        if ((st.fired > 0 || st.deferred > 0 || st.expired > 0) && out)
            print_stdout_locked(out);
        free(out);
        int qrc = 0;
        kl_mutex_lock(g_queue_mu);
        if (g_queue_rc) {
            qrc = 1;
        } else if (qstarted && !g_sched_stop) {
            g_queue_tick = 1;
            kl_cond_broadcast(g_queue_cv);
        }
        kl_mutex_unlock(g_queue_mu);
        if (qrc) {
            rc = 1;
            break;
        }
        if (sensors && !g_sched_stop) {
            char *serr = NULL;
            DaemonSensorSinkCtx sctx = { json, &poller.disp };
            if (schedule_daemon_sensors_tick_ex(kl_real_ms(), speakq, NULL,
                                                NULL, NULL, daemon_sensor_sink,
                                                &sctx, NULL, &serr) != 0) {
                sched_sync();
                kl_mutex_lock(g_print_mu);
                fprintf(stderr, "kepler daemon: sensors: %s\n",
                        serr ? serr : "sensor tick failed");
                fflush(stderr);
                kl_mutex_unlock(g_print_mu);
            }
            free(serr);
        }
        if (!g_sched_stop) {
            sd_notify_send("WATCHDOG=1", NULL, 0);
            if (sensors)
                daemon_sleep_ex(interval, daemon_sensor_poll_once, &poller);
            else
                daemon_sleep(interval);
        }
    }
    daemon_mic_stop(mic_det);
    if (qstarted) {
        kl_mutex_lock(g_queue_mu);
        g_queue_stop = 1;
        g_queue_cancel = 1;
        kl_cond_broadcast(g_queue_cv);
        kl_mutex_unlock(g_queue_mu);
        kl_thread_join(qthr, NULL, 0);
        kl_thread_free(qthr);
        qthr = NULL;
        agent_queue_set_cancel_flag(NULL);
        if (g_queue_rc) rc = 1;
    } else if (qlock) {
        agent_queue_set_cancel_flag(NULL);
    }
    if (camera_worker) perception_worker_stop(camera_worker);
    schedule_speak_queue_free(speakq);
    g_chat_state = NULL;
    daemon_chat_state_stop(chat_state);
    slog_set_local_mode(old_local_mode);
    sd_notify_send("STOPPING=1", NULL, 0);
    free(path);
    free(err);
    if (qlock) kl_file_unlock(qlock);
    kl_file_unlock(lock);
    return rc;
}

int schedule_daemon_cmd(int argc, char **argv, int json) {
    return schedule_daemon_cmd_ex(argc, argv, json, NULL);
}
