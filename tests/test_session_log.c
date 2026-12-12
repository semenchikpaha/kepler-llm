// test_session_log — the append-only chat journal, without a model or TTY.
//
// The journal keeps the full conversation on disk while the transcript stays
// bounded in memory. This checks the round-trip: every byte of role/text that
// goes in comes back, including quotes, backslashes, control characters and
// multi-byte UTF-8, and records are addressable by index for paging.
#define _POSIX_C_SOURCE 200809L

#include "session_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures = 0;

static void check(int cond, const char *what) {
    printf("%-58s %s\n", what, cond ? "OK" : "FAIL");
    if (!cond) failures++;
}

typedef struct {
    int n;
    char *seen[64];
} Walk;

static int visit(void *ctx, const char *role, const char *text) {
    Walk *w = ctx;
    if (w->n < 64) {
        size_t r = strlen(role), t = strlen(text);
        char *s = malloc(r + t + 2);
        if (s) {
            memcpy(s, role, r);
            s[r] = ':';
            memcpy(s + r + 1, text, t + 1);
        }
        w->seen[w->n] = s;
    }
    w->n++;
    return 0;
}

int main(void) {
    char td[] = "/tmp/kllm-slog-XXXXXX";
    if (!mkdtemp(td)) { perror("mkdtemp"); return 1; }

    char dir[512];
    snprintf(dir, sizeof dir, "%s/nested/a/sessions", td);
    SessionLog *l = slog_open(dir);
    check(l != NULL, "journal opens in a fresh nested directory");
    if (!l) return 1;

    struct stat st;
    check(stat(slog_path(l), &st) == 0 && (st.st_mode & 0777) == 0600,
          "journal file is private (0600)");

    const char *role[] = {
        "user", "assistant", "tool", "user", "assistant",
        "user", "assistant", "tool",
    };
    const char *text[] = {
        "plain",
        "quote \" and backslash \\ and slash /",
        "line one\nline two\r\nline three",
        "tab\there and control \x01\x02",
        "кириллица и 日本語 и emoji 🚀",
        "",
        "ends with a JSON-looking tail \"}",
        "brace { } and colon : and comma ,",
    };
    int n = (int)(sizeof role / sizeof *role);
    int ok = 1;
    for (int i = 0; i < n; i++) ok &= slog_append(l, role[i], text[i]) == 0;
    check(ok, "all records append");
    check(slog_count(l) == n, "count matches appends");

    int same = 1;
    for (int i = 0; i < n; i++) {
        char *r = NULL, *t = NULL;
        if (slog_read(l, i, &r, &t) != 0 || !r || !t ||
            strcmp(r, role[i]) || strcmp(t, text[i]))
            same = 0;
        free(r);
        free(t);
    }
    check(same, "read returns every role and text byte for byte");

    char *r = NULL, *t = NULL;
    check(slog_read(l, -1, &r, &t) != 0 && slog_read(l, n, &r, &t) != 0,
          "out-of-range index is rejected");

    Walk w = {0};
    check(slog_each(l, 2, 5, visit, &w) == 0 && w.n == 3,
          "each walks the requested range");
    check(w.n == 3 && w.seen[0] && !strcmp(w.seen[0], "tool:line one\nline two\r\nline three"),
          "range starts at the requested record");
    check(w.n == 3 && w.seen[2] && !strcmp(w.seen[2], "assistant:кириллица и 日本語 и emoji 🚀"),
          "multi-byte text survives the round-trip");
    for (int i = 0; i < w.n && i < 64; i++) free(w.seen[i]);

    Walk all = {0};
    check(slog_each(l, 0, -1, visit, &all) == 0 && all.n == n,
          "each with to=-1 visits every record");
    for (int i = 0; i < all.n && i < 64; i++) free(all.seen[i]);

    // A big record between small ones must not shift later offsets.
    char *big = malloc(200000);
    if (big) {
        memset(big, 'x', 199999);
        big[199999] = 0;
        ok = slog_append(l, "tool", big) == 0;
        ok &= slog_append(l, "user", "after big") == 0;
        char *a = NULL, *b = NULL;
        ok &= slog_read(l, n + 1, &a, &b) == 0 && a && b && !strcmp(b, "after big");
        check(ok, "offsets stay correct after a large record");
        free(a);
        free(b);
        free(big);
    }
    check(slog_count(l) == n + 2, "large record counted once");

    slog_close(l);

    // A fresh journal in the same directory gets its own name.
    SessionLog *l2 = slog_open(dir);
    check(l2 && strcmp(slog_path(l2), "") != 0, "a second session opens too");
    slog_close(l2);

    char cmd[600];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", td);
    if (system(cmd) != 0) { /* best effort */ }

    printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
