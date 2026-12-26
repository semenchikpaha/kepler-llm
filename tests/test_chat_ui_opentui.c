// test_chat_ui_opentui — ANSI frame parser and optional OpenTUI backend.
//
// The parser checks are pure data: a frame in the renderer's escape language is
// rebuilt into styled runs with the original column geometry (including wide
// glyphs and SGR resets). The backend checks expect graceful fallback when no
// libopentui is installed. Point KEPLER_OPENTUI_TEST_LIB at a real shared
// library to additionally render and resize frames through OpenTUI; the test
// captures the emitted terminal bytes and verifies they come from OpenTUI.
#define _DEFAULT_SOURCE
#include "../src/chat_ui_opentui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
#include <unistd.h>
#endif

static int failures = 0;

static void check(int cond, const char *what) {
    printf("%-62s %s\n", what, cond ? "OK" : "FAIL");
    if (!cond) failures++;
}

static void set_env(const char *key, const char *val) {
#if defined(_WIN32)
    _putenv_s(key, val ? val : "");
#else
    if (val) setenv(key, val, 1);
    else unsetenv(key);
#endif
}

// Flatten the runs of one row into `out`, returning the byte count. The text is
// UTF-8, so bytes differ from display columns when a wide glyph is present.
static size_t row_text(const CuiOtRow *row, char *out, size_t cap) {
    size_t n = 0;
    for (size_t i = 0; i < row->n; i++) {
        size_t len = row->runs[i].len;
        if (n + len + 1 > cap) len = cap > n + 1 ? cap - n - 1 : 0;
        memcpy(out + n, row->runs[i].text, len);
        n += len;
    }
    if (cap) out[n < cap ? n : cap - 1] = 0;
    return n;
}

static void test_parser(void) {
    const int cols = 10, rows = 3;
    const char *frame =
        "\x1b[?25l\x1b[2J"
        "\x1b[1;1H\x1b[K\x1b[48;5;235m\x1b[1m  kepler\x1b[0m"
        "\x1b[1;10H\x1b[38;5;75m!"
        "\x1b[2;1H\x1b[K\x1b[38;5;231mA\xe7\x95\x8c" "B"
        "\x1b[3;1H\x1b[K\x1b[7mrev\x1b[27mx"
        "\x1b[3;5H\x1b[?25h";
    CuiOtRow r[3];
    memset(r, 0, sizeof r);
    int show = 0, cr = 0, cc = 0;
    int rc = cui_ot_parse_frame(frame, strlen(frame), cols, rows, r, &show, &cr, &cc);
    check(rc == 0, "parser: frame parses");
    check(show == 1 && cr == 3 && cc == 5, "parser: cursor visibility and position");
    check(r[0].n == 3, "parser: style changes split row 1 into runs");
    char buf[64];
    size_t n = row_text(&r[0], buf, sizeof buf);
    check(n == 10 && !strcmp(buf, "  kepler !"), "parser: row 1 keeps its columns");
    check(r[0].n == 3 &&
          r[0].runs[0].bg_kind == 1 && r[0].runs[0].bg[0] == 235 &&
          r[0].runs[0].attrs == 1 && r[0].runs[0].len == 8,
          "parser: background, bold and text length of run 0");
    check(r[0].n == 3 && r[0].runs[1].fg_kind == 0 && r[0].runs[1].bg_kind == 0 &&
          r[0].runs[1].attrs == 0 && r[0].runs[1].text[0] == ' ',
          "parser: SGR reset returns to default colors");
    check(r[0].n == 3 && r[0].runs[2].fg_kind == 1 && r[0].runs[2].fg[0] == 75 &&
          !strcmp(r[0].runs[2].text, "!"),
          "parser: indexed foreground color");

    n = row_text(&r[1], buf, sizeof buf);
    check(n == 11 && !strcmp(buf, "A\xe7\x95\x8c" "B      "),
          "parser: wide glyph occupies two columns");
    check(r[1].n == 2 && r[1].runs[0].fg_kind == 1 &&
          r[1].runs[0].fg[0] == 231 && r[1].runs[0].len == 5,
          "parser: wide row run keeps UTF-8 and style");

    n = row_text(&r[2], buf, sizeof buf);
    check(n == 10 && !strcmp(buf, "revx      "),
          "parser: reverse attribute row text");
    check(r[2].n == 3 && r[2].runs[0].attrs == 32 &&
          r[2].runs[1].attrs == 0 && !strcmp(r[2].runs[1].text, "x") &&
          r[2].runs[2].attrs == 0 && r[2].runs[2].fg_kind == 0,
          "parser: SGR 7 and 27 toggle inverse");
    cui_ot_rows_free(r, rows);

    // Clear-to-end-of-line and clear-screen must blank old cells.
    const char *clear =
        "\x1b[1;1Hstale\x1b[2J"
        "\x1b[1;1Habcdef\x1b[1;3H\x1b[K"
        "\x1b[2;1Hok";
    memset(r, 0, sizeof r);
    rc = cui_ot_parse_frame(clear, strlen(clear), 8, 2, r, &show, &cr, &cc);
    check(rc == 0 && show == 0, "parser: hidden cursor is reported");
    row_text(&r[0], buf, sizeof buf);
    check(rc == 0 && !strcmp(buf, "ab      "), "parser: ESC[K clears to end of line");
    row_text(&r[1], buf, sizeof buf);
    check(rc == 0 && !strcmp(buf, "ok      "), "parser: ESC[2J clears old screen content");
    if (rc == 0) cui_ot_rows_free(r, 2);

    // Truecolor SGR and malformed/oversized input are handled defensively.
    const char *rgb = "\x1b[1;1H\x1b[38;2;1;2;3m\x1b[48;2;4;5;6mZ\xff";
    memset(r, 0, sizeof r);
    rc = cui_ot_parse_frame(rgb, strlen(rgb), 4, 1, r, &show, &cr, &cc);
    check(rc == 0 && r[0].n >= 1 && r[0].runs[0].fg_kind == 2 &&
          r[0].runs[0].fg[0] == 1 && r[0].runs[0].fg[1] == 2 &&
          r[0].runs[0].fg[2] == 3 && r[0].runs[0].bg_kind == 2 &&
          r[0].runs[0].bg[2] == 6,
          "parser: truecolor foreground and background");
    n = row_text(&r[0], buf, sizeof buf);
    check(rc == 0 && buf[0] == 'Z' && n >= 3 &&
          (unsigned char)buf[1] == 0xEF && (unsigned char)buf[2] == 0xBF,
          "parser: invalid UTF-8 is replaced, not copied raw");
    if (rc == 0) cui_ot_rows_free(r, 1);
    check(cui_ot_parse_frame(frame, strlen(frame), 0, rows, r, &show, &cr, &cc) != 0,
          "parser: rejects zero columns");
}

static void test_unavailable(void) {
    set_env("KEPLER_TUI_OPENTUI", NULL);
    set_env("KEPLER_OPENTUI_LIB", NULL);
    check(cui_ot_new() == NULL, "backend: disabled by default");

    set_env("KEPLER_TUI_OPENTUI", "0");
    check(cui_ot_new() == NULL, "backend: 0 disables");

    set_env("KEPLER_TUI_OPENTUI", "off");
    check(cui_ot_new() == NULL, "backend: off disables");

    set_env("KEPLER_TUI_OPENTUI", "auto");
    set_env("KEPLER_OPENTUI_LIB", "/nonexistent/kepler-opentui/libopentui.so");
    check(cui_ot_new() == NULL, "backend: auto without a library returns NULL");

    set_env("KEPLER_TUI_OPENTUI", "1");
    set_env("KEPLER_OPENTUI_LIB", "/nonexistent/kepler-opentui/libopentui.so");
    check(cui_ot_new() == NULL, "backend: missing required library returns NULL");

    set_env("KEPLER_TUI_OPENTUI", NULL);
    set_env("KEPLER_OPENTUI_LIB", NULL);
}

#if !defined(_WIN32)
static void test_real_library(void) {
    const char *lib = getenv("KEPLER_OPENTUI_TEST_LIB");
    if (!lib || !*lib) {
        printf("%-62s SKIP\n", "backend: real libopentui (set KEPLER_OPENTUI_TEST_LIB)");
        return;
    }
    set_env("KEPLER_TUI_OPENTUI", "1");
    set_env("KEPLER_OPENTUI_LIB", lib);
    CuiOt *b = cui_ot_new();
    check(b != NULL, "backend: loads real libopentui");
    if (!b) return;

    const char *frame1 =
        "\x1b[?25l\x1b[1;1H\x1b[48;5;235m\x1b[1m  kepler chat\x1b[0m"
        "\x1b[2;1H\x1b[38;5;75m\xe2\x97\x86 hello\x1b[0m"
        "\x1b[3;1H\x1b[38;5;245m  status row\x1b[0m"
        "\x1b[3;5H\x1b[?25h";
    const char *frame2 =
        "\x1b[?25l\x1b[1;1H\x1b[48;5;235m  kepler chat\x1b[0m"
        "\x1b[2;1H\x1b[38;5;75m\xe2\x97\x86 hello again\x1b[0m"
        "\x1b[3;1H\x1b[?25l";

    FILE *tmp = tmpfile();
    if (!tmp) {
        check(0, "backend: tmpfile for output capture");
        cui_ot_free(b);
        return;
    }
    fflush(stdout);
    int saved = dup(STDOUT_FILENO);
    int tfd = fileno(tmp);
    if (saved < 0 || tfd < 0 || dup2(tfd, STDOUT_FILENO) < 0) {
        if (saved >= 0) close(saved);
        fclose(tmp);
        check(0, "backend: redirect stdout for output capture");
        cui_ot_free(b);
        return;
    }

    int rc1 = cui_ot_present(b, frame1, strlen(frame1), 30, 6);
    long pos1 = lseek(tfd, 0, SEEK_CUR);
    // Same width; the second frame differs in one row and hides the cursor.
    int rc2 = cui_ot_present(b, frame2, strlen(frame2), 30, 6);
    long pos2 = lseek(tfd, 0, SEEK_CUR);
    // Width change uses ot_session_resize_renderer and forces a full repaint.
    int rc3 = cui_ot_present(b, frame2, strlen(frame2), 24, 6);
    long pos3 = lseek(tfd, 0, SEEK_CUR);
    // Height change rebuilds the scene rows.
    int rc4 = cui_ot_present(b, frame2, strlen(frame2), 24, 4);
    long pos4 = lseek(tfd, 0, SEEK_CUR);
    long sz1 = pos1, sz2 = pos2 - pos1, sz3 = pos3 - pos2, sz4 = pos4 - pos3;

    fflush(stdout);
    dup2(saved, STDOUT_FILENO);
    close(saved);

    char out[16384];
    size_t got = 0;
    if (pos4 > 0) {
        fseek(tmp, 0, SEEK_SET);
        got = fread(out, 1, sizeof out - 1, tmp);
    }
    fclose(tmp);
    out[got] = 0;

    check(rc1 == 1, "backend: renders first frame via OpenTUI");
    check(rc2 == 1, "backend: renders a diffed frame via OpenTUI");
    check(rc3 == 1, "backend: resizes renderer on width change");
    check(rc4 == 1, "backend: rebuilds rows on height change");
    check(sz1 > 0 && sz2 > 0 && sz3 > 0 && sz4 > 0, "backend: every frame emits output");
    check(sz2 < sz1, "backend: unchanged cells are diffed away on the next frame");
    check(sz3 > sz2 && sz3 > 200, "backend: width change forces a full repaint");
    check(strstr(out, "\x1b[?2026h") != NULL && strstr(out, "kepler chat") != NULL,
          "backend: output is OpenTUI synchronized-update ANSI");
    check(strstr(out, "\x1b[?25h") != NULL && strstr(out, "\x1b[?25l") != NULL,
          "backend: cursor visibility is restored after each frame");

    cui_ot_free(b);
    set_env("KEPLER_TUI_OPENTUI", NULL);
    set_env("KEPLER_OPENTUI_LIB", NULL);
}
#endif

int main(void) {
    test_parser();
    test_unavailable();
#if !defined(_WIN32)
    test_real_library();
#endif
    printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
