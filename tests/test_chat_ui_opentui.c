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
#include "../third_party/opentui/opentui.h"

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

static int encode_key(const char *text, uint32_t code, uint8_t mods,
                      uint8_t flags, uint8_t action, uint8_t *out, size_t cap) {
    ot_input_event ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = OT_INPUT_KEY;
    ev.action = action;
    ev.modifiers = mods;
    ev.flags = flags;
    ev.code = code;
    ev.text_offset = 0;
    ev.text_len = text ? (uint32_t)strlen(text) : 0;
    return cui_ot_input_encode(&ev, (const uint8_t *)text, ev.text_len, out, cap);
}

static void expect_bytes(const char *what, const uint8_t *got, int n,
                         const char *want, int want_n) {
    int ok = n == want_n && (n == 0 || memcmp(got, want, (size_t)n) == 0);
    if (!ok) printf("  got %d bytes [%.*s], want %d bytes [%.*s]\n",
                    n, n > 0 ? n : 0, n > 0 ? (const char *)got : "",
                    want_n, want_n > 0 ? want_n : 0,
                    want_n > 0 ? want : "");
    check(ok, what);
}

static void test_input_encode(void) {
    uint8_t out[128];
    int n;

    n = encode_key("a", 'a', 0, OT_INPUT_KEY_TYPED, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: plain typed byte", out, n, "a", 1);
    n = encode_key("\xd0\xbf", 0x43F, 0, OT_INPUT_KEY_TYPED, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: UTF-8 text passes through", out, n, "\xd0\xbf", 2);
    n = encode_key("A", 'a', OT_INPUT_MOD_SHIFT, OT_INPUT_KEY_TYPED, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: shifted text uses the text field", out, n, "A", 1);
    n = encode_key("p", 'p', OT_INPUT_MOD_CTRL, OT_INPUT_KEY_KITTY, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: Kitty Ctrl+P becomes 0x10, not 'p'", out, n, "\x10", 1);
    n = encode_key("c", 'c', OT_INPUT_MOD_CTRL, OT_INPUT_KEY_KITTY, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: Kitty Ctrl+C becomes 0x03", out, n, "\x03", 1);
    n = encode_key(NULL, OT_INPUT_KEY_ESCAPE, 0, 0, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: Escape", out, n, "\x1b", 1);
    n = encode_key(NULL, OT_INPUT_KEY_ENTER, 0, 0, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: Enter submits with CR", out, n, "\r", 1);
    n = encode_key(NULL, OT_INPUT_KEY_ENTER, OT_INPUT_MOD_SHIFT, 0, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: Shift+Enter inserts a newline", out, n, "\n", 1);
    n = encode_key(NULL, OT_INPUT_KEY_ENTER, OT_INPUT_MOD_CTRL, OT_INPUT_KEY_KITTY, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: Ctrl+Enter inserts a newline", out, n, "\n", 1);
    n = encode_key(NULL, OT_INPUT_KEY_ENTER, OT_INPUT_MOD_ALT, 0, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: Alt+Enter is an escaped newline", out, n, "\x1b\r", 2);
    {
        ot_input_event ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = OT_INPUT_KEY;
        ev.action = OT_INPUT_KEY_PRESS;
        ev.code = OT_INPUT_KEY_ENTER;
        ev.raw_offset = 0;
        ev.raw_len = 1;
        n = cui_ot_input_encode(&ev, (const uint8_t *)"\n", 1, out, sizeof out);
        expect_bytes("input: raw LF (Ctrl+J) stays a line break", out, n, "\n", 1);
        ev.raw_len = 0;
        n = cui_ot_input_encode(&ev, NULL, 0, out, sizeof out);
        expect_bytes("input: raw CR path submits", out, n, "\r", 1);
    }
    n = encode_key(NULL, OT_INPUT_KEY_TAB, 0, 0, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: Tab", out, n, "\t", 1);
    n = encode_key(NULL, OT_INPUT_KEY_TAB, OT_INPUT_MOD_SHIFT, 0, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: Shift+Tab becomes ESC[Z", out, n, "\x1b[Z", 3);
    n = encode_key(NULL, OT_INPUT_KEY_BACKSPACE, 0, 0, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: Backspace", out, n, "\x7f", 1);
    n = encode_key(NULL, OT_INPUT_KEY_BACKSPACE, OT_INPUT_MOD_CTRL, 0, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: Ctrl+Backspace uses 0x08", out, n, "\x08", 1);

    n = encode_key(NULL, OT_INPUT_KEY_UP, 0, 0, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: Up arrow", out, n, "\x1b[A", 3);
    n = encode_key(NULL, OT_INPUT_KEY_LEFT, OT_INPUT_MOD_CTRL, 0, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: Ctrl+Left arrow keeps the modifier", out, n, "\x1b[1;5D", 6);
    n = encode_key(NULL, OT_INPUT_KEY_DOWN, OT_INPUT_MOD_SHIFT, 0, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: Shift+Down arrow keeps the modifier", out, n, "\x1b[1;2B", 6);
    n = encode_key(NULL, OT_INPUT_KEY_PAGE_UP, 0, 0, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: PageUp stays ESC[5~ for read_key", out, n, "\x1b[5~", 4);
    n = encode_key(NULL, OT_INPUT_KEY_PAGE_DOWN, 0, 0, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: PageDown stays ESC[6~ for read_key", out, n, "\x1b[6~", 4);
    n = encode_key(NULL, OT_INPUT_KEY_HOME, 0, 0, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: Home", out, n, "\x1b[H", 3);
    n = encode_key(NULL, OT_INPUT_KEY_END, OT_INPUT_MOD_CTRL, 0, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: Ctrl+End", out, n, "\x1b[1;5F", 6);
    n = encode_key(NULL, OT_INPUT_KEY_DELETE, 0, 0, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: Delete", out, n, "\x1b[3~", 4);
    n = encode_key(NULL, OT_INPUT_KEY_INSERT, 0, 0, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: Insert", out, n, "\x1b[2~", 4);
    n = encode_key(NULL, OT_INPUT_KEY_F1, 0, 0, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: F1", out, n, "\x1bOP", 3);
    n = encode_key(NULL, OT_INPUT_KEY_F1 + 4, 0, 0, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: F5", out, n, "\x1b[15~", 5);
    n = encode_key(NULL, OT_INPUT_KEY_F1 + 4, OT_INPUT_MOD_SHIFT, 0, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: Shift+F5", out, n, "\x1b[15;2~", 7);
    n = encode_key(NULL, 'x', OT_INPUT_MOD_ALT, 0, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: Alt+x", out, n, "\x1bx", 2);
    n = encode_key("x", 'x', OT_INPUT_MOD_ALT | OT_INPUT_MOD_CTRL, OT_INPUT_KEY_KITTY, OT_INPUT_KEY_PRESS, out, sizeof out);
    expect_bytes("input: Alt+Ctrl+X is ESC + 0x18", out, n, "\x1b\x18", 2);
    n = encode_key("a", 'a', OT_INPUT_MOD_SUPER, OT_INPUT_KEY_KITTY, OT_INPUT_KEY_PRESS, out, sizeof out);
    check(n == 0, "input: Super combos are ignored");
    n = encode_key("a", 'a', 0, 0, OT_INPUT_KEY_RELEASE, out, sizeof out);
    check(n == 0, "input: key release is ignored");
    n = encode_key(NULL, OT_INPUT_KEY_UP, 0, 0, OT_INPUT_KEY_REPEAT, out, sizeof out);
    expect_bytes("input: key repeat acts as a press", out, n, "\x1b[A", 3);

    {
        ot_input_event ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = OT_INPUT_MOUSE;
        ev.action = OT_INPUT_MOUSE_DOWN;
        ev.code = 0;
        ev.x = 9; ev.y = 4;
        n = cui_ot_input_encode(&ev, NULL, 0, out, sizeof out);
        expect_bytes("input: mouse press is SGR with 1-based cells", out, n, "\x1b[<0;10;5M", 10);
        ev.action = OT_INPUT_MOUSE_UP;
        n = cui_ot_input_encode(&ev, NULL, 0, out, sizeof out);
        expect_bytes("input: mouse release uses 'm'", out, n, "\x1b[<0;10;5m", 10);
        ev.action = OT_INPUT_MOUSE_DRAG;
        ev.x = 10;
        n = cui_ot_input_encode(&ev, NULL, 0, out, sizeof out);
        expect_bytes("input: mouse drag keeps motion bit 32", out, n, "\x1b[<32;11;5M", 11);
        ev.action = OT_INPUT_MOUSE_MOVE;
        ev.code = OT_INPUT_MOUSE_BUTTON_NONE;
        n = cui_ot_input_encode(&ev, NULL, 0, out, sizeof out);
        expect_bytes("input: buttonless motion uses button 35", out, n, "\x1b[<35;11;5M", 11);
        ev.action = OT_INPUT_MOUSE_SCROLL;
        ev.code = 0;
        n = cui_ot_input_encode(&ev, NULL, 0, out, sizeof out);
        expect_bytes("input: wheel up is button 64", out, n, "\x1b[<64;11;5M", 11);
        ev.code = 1;
        ev.modifiers = OT_INPUT_MOD_CTRL;
        n = cui_ot_input_encode(&ev, NULL, 0, out, sizeof out);
        expect_bytes("input: Ctrl+wheel down is button 81", out, n, "\x1b[<81;11;5M", 11);
        ev.kind = OT_INPUT_FOCUS;
        ev.action = OT_INPUT_FOCUS_IN;
        n = cui_ot_input_encode(&ev, NULL, 0, out, sizeof out);
        check(n == 0, "input: focus events are ignored");
        ev.kind = OT_INPUT_REPLY;
        ev.code = OT_INPUT_REPLY_CSI;
        n = cui_ot_input_encode(&ev, NULL, 0, out, sizeof out);
        check(n == 0, "input: protocol replies are ignored");
    }

    {
        const char *t = "hello\nworld";
        ot_input_event ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = OT_INPUT_PASTE;
        ev.flags = OT_INPUT_PASTE_START | OT_INPUT_PASTE_END;
        ev.text_offset = 0;
        ev.text_len = (uint32_t)strlen(t);
        n = cui_ot_input_encode(&ev, (const uint8_t *)t, ev.text_len, out, sizeof out);
        char want[64];
        int wn = snprintf(want, sizeof want, "\x1b[200~%s\x1b[201~", t);
        expect_bytes("input: bracketed paste is re-wrapped for LineEdit", out, n, want, wn);
        ev.flags = 0;
        n = cui_ot_input_encode(&ev, (const uint8_t *)t, ev.text_len, out, sizeof out);
        expect_bytes("input: paste continuation carries only its text", out, n, t, (int)strlen(t));
        ev.text_offset = 20;
        ev.text_len = 5;
        n = cui_ot_input_encode(&ev, (const uint8_t *)t, (size_t)strlen(t), out, sizeof out);
        check(n == -1, "input: out-of-bounds event span is rejected");
    }
    n = encode_key("abc", 'a', 0, OT_INPUT_KEY_TEXT_TRUNCATED, OT_INPUT_KEY_PRESS, out, 2);
    check(n == -1, "input: too-small output buffer is rejected");
}

static void test_unavailable(void) {
    set_env("KEPLER_TUI_OPENTUI", NULL);
    set_env("KEPLER_OPENTUI_LIB", NULL);
    CuiOt *default_backend = cui_ot_new();
    set_env("KEPLER_TUI_OPENTUI", "auto");
    CuiOt *auto_backend = cui_ot_new();
    check((default_backend != NULL) == (auto_backend != NULL),
          "backend: default auto-detect matches explicit auto");
    cui_ot_free(default_backend);
    cui_ot_free(auto_backend);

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
static size_t lib_feed(CuiOt *b, const void *bytes, size_t len, uint64_t *now,
                       uint64_t *deadline, uint8_t *out, size_t cap) {
    *now += 1000000ULL;
    if (cui_ot_input_feed(b, (const uint8_t *)bytes, len, *now, deadline) != 1)
        return (size_t)-1;
    return cui_ot_input_take(b, out, cap);
}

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

    // Input bridge: raw terminal bytes -> OpenTUI events -> legacy sequences.
    check(cui_ot_input_on(b) == 1, "input/backend: parser is available after first frame");
    uint8_t ib[256];
    uint64_t now = 1000000000ULL, dl = 0;
    size_t ig = lib_feed(b, "ab", 2, &now, &dl, ib, sizeof ib);
    check(ig == 2 && !memcmp(ib, "ab", 2), "input/backend: plain keys pass through");
    ig = lib_feed(b, "\x03", 1, &now, &dl, ib, sizeof ib);
    check(ig == 1 && ib[0] == 0x03, "input/backend: Ctrl+C becomes 0x03");
    ig = lib_feed(b, "\x1b[112;5u", 8, &now, &dl, ib, sizeof ib);
    check(ig == 1 && ib[0] == 0x10, "input/backend: Kitty Ctrl+P becomes 0x10");
    ig = lib_feed(b, "\x1b[A", 3, &now, &dl, ib, sizeof ib);
    check(ig == 3 && !memcmp(ib, "\x1b[A", 3), "input/backend: arrow key stays ESC[A");
    ig = lib_feed(b, "\x1b[Z", 3, &now, &dl, ib, sizeof ib);
    check(ig == 3 && !memcmp(ib, "\x1b[Z", 3), "input/backend: Shift+Tab stays ESC[Z");
    ig = lib_feed(b, "\x1b[<0;10;5M", 10, &now, &dl, ib, sizeof ib);
    check(ig == 10 && !memcmp(ib, "\x1b[<0;10;5M", 10),
          "input/backend: mouse press round-trips as SGR");
    {
        const char *paste = "\x1b[200~hi\x1b[201~";
        const char *want = "\x1b[200~hi\x1b[201~";
        ig = lib_feed(b, paste, strlen(paste), &now, &dl, ib, sizeof ib);
        check(ig == strlen(want) && !memcmp(ib, want, ig),
              "input/backend: bracketed paste is re-wrapped");
    }
    // A lone ESC is held until the parser deadline and then emitted.
    ig = lib_feed(b, "\x1b", 1, &now, &dl, ib, sizeof ib);
    check(ig == 0 && dl > now, "input/backend: lone ESC waits for its deadline");
    now = dl + 1000000ULL;
    check(cui_ot_input_feed(b, NULL, 0, now, &dl) == 1, "input/backend: timeout feed succeeds");
    ig = cui_ot_input_take(b, ib, sizeof ib);
    check(ig == 1 && ib[0] == 0x1b && dl == 0,
          "input/backend: lone ESC is emitted after the deadline");

    cui_ot_free(b);
    set_env("KEPLER_TUI_OPENTUI", NULL);
    set_env("KEPLER_OPENTUI_LIB", NULL);
}
#endif

int main(void) {
    test_parser();
    test_input_encode();
    test_unavailable();
#if !defined(_WIN32)
    test_real_library();
#endif
    printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
