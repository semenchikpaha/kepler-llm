// test_session_log — the append-only chat journal, without a model or TTY.
//
// The journal keeps the full conversation on disk while the transcript stays
// bounded in memory. This checks the round-trip: every byte of role/text that
// goes in comes back, including quotes, backslashes, control characters and
// multi-byte UTF-8, and records are addressable by index for paging.
#define _POSIX_C_SOURCE 200809L

#include "session_log.h"
#include "test_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <sys/stat.h>
#endif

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
    char *td = test_mkdtemp("kllm-slog");
    if (!td) { perror("temp dir"); return 1; }

    char dir[512];
    snprintf(dir, sizeof dir, "%s/nested/a/sessions", td);
    SessionLog *l = slog_open(dir);
    check(l != NULL, "journal opens in a fresh nested directory");
    if (!l) { free(td); return 1; }

    KlFileInfo fi;
    check(kl_file_info(slog_path(l), &fi) == 0 && fi.regular,
          "journal file exists");
#if !defined(_WIN32)
    struct stat st;
    check(stat(slog_path(l), &st) == 0 && (st.st_mode & 0777) == 0600,
          "journal file is private (0600)");
#endif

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

    char saved[600];
    snprintf(saved, sizeof saved, "%s", slog_path(l));
    slog_close(l);

    // /sessions reads a file without opening it for writing.
    int peek_n = 0;
    char *peek_first = NULL;
    check(slog_peek(saved, &peek_n, &peek_first) == 0 && peek_n == n + 2 &&
          peek_first && !strcmp(peek_first, "plain"),
          "peek counts records and returns the first text");
    free(peek_first);

    // /resume reopens the same file and keeps appending after it.
    SessionLog *lr = slog_open_path(saved);
    check(lr != NULL && slog_count(lr) == n + 2, "open_path rebuilds the index");
    if (lr) {
        char *a = NULL, *b = NULL;
        int read_ok = slog_read(lr, n + 1, &a, &b) == 0 && a && b && !strcmp(b, "after big");
        free(a);
        free(b);
        int app_ok = slog_append(lr, "user", "resumed") == 0;
        a = b = NULL;
        int tail_ok = slog_read(lr, n + 2, &a, &b) == 0 && a && b && !strcmp(b, "resumed");
        free(a);
        free(b);
        check(read_ok && app_ok && tail_ok && slog_count(lr) == n + 3,
              "open_path keeps offsets and appends");
        slog_close(lr);
    }

    // A crash between write() and the newline leaves a torn tail. The index
    // must stop before it, and open_path must cut it so the next append is a
    // whole record again.
    char torn[600];
    snprintf(torn, sizeof torn, "%s/torn.jsonl", dir);
    FILE *tf = fopen(torn, "w");
    if (tf) {
        fputs("{\"role\":\"user\",\"content\":\"one\"}\n", tf);
        fputs("{\"role\":\"assistant\",\"content\":\"torn", tf);
        fclose(tf);
        int tn = 0;
        char *first = NULL;
        check(slog_peek(torn, &tn, &first) == 0 && tn == 1,
              "peek ignores a torn final line");
        free(first);
        SessionLog *lt = slog_open_path(torn);
        int fix_ok = 0;
        if (lt) {
            char *x = NULL, *y = NULL;
            fix_ok = slog_count(lt) == 1 &&
                     slog_append(lt, "assistant", "two") == 0 &&
                     slog_read(lt, 1, &x, &y) == 0 && x && y && !strcmp(y, "two");
            free(x);
            free(y);
            slog_close(lt);
        }
        check(fix_ok, "open_path truncates a torn tail before appending");
    }

    // A fresh journal in the same directory gets its own name.
    SessionLog *l2 = slog_open(dir);
    check(l2 && strcmp(slog_path(l2), "") != 0, "a second session opens too");
    slog_close(l2);

    if (test_rmtree(td) != 0) { /* best effort */ }
    free(td);

    printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
