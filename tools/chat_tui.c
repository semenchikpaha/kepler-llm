// chat_tui.c — terminal raw mode, line editor loop, command palette and
// transcript UI helpers.
//
// Frontend-private: shared declarations live in chat_internal.h, the engine
// stays in kepler.h.
#include "chat_internal.h"
#include "oneshot.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <time.h>

// ---- terminal line editing -------------------------------------------------
// The REPL needs a raw line editor: in canonical mode the kernel echoes arrow
// keys as ESC[.. and turns every newline inside a paste into a submitted line.
// Here we read bytes ourselves, draw the line, and understand arrows, Home/End,
// Delete and bracketed paste. ISIG stays on, so Ctrl-C still interrupts both
// editing and generation through the normal signal handler.

int g_raw_on;
void (*g_tui_idle)(void);

void term_restore(void) {
    if (g_cui && cui_on(g_cui)) cui_stop(g_cui);
    if (!g_raw_on) { mouse_force_off(); return; }
    mouse_force_off();
    static const char off[] = "\x1b[?2004l\x1b[>4m";
    (void)kl_stdout_write(off, sizeof off - 1);
    kl_term_raw_leave();
    g_raw_on = 0;
}

int term_raw(void) {
    if (!kl_term_raw_enter(NULL, 0)) return 0;
    // Bracketed paste keeps a pasted article one message; modifyOtherKeys
    // makes Shift/Ctrl+Enter distinguishable from plain Enter on terminals
    // that support it (others simply keep Ctrl+J as the line break).
    static const char on[] = "\x1b[?2004h\x1b[>4;2m";
    (void)kl_stdout_write(on, sizeof on - 1);
    g_raw_on = 1;
    mouse_force_off();          // drop stale capture from an earlier session
    return 1;
}

int term_width(void) {
    int cols = 0, rows = 0;
    if (kl_term_size(&cols, &rows) == 0 && cols > 0) return cols;
    const char *c = getenv("COLUMNS");
    int v = c ? atoi(c) : 0;
    return v > 0 ? v : 80;
}

int term_rows(void) {
    int cols = 0, rows = 0;
    if (kl_term_size(&cols, &rows) == 0 && rows > 0) return rows;
    const char *l = getenv("LINES");
    int v = l ? atoi(l) : 0;
    return v > 0 ? v : 24;
}

void ui_thinking_start(void) { if (ui_on()) cui_set_busy(g_cui, 1); }
void ui_thinking_stop(void)  { if (ui_on()) cui_set_busy(g_cui, 0); }
void ui_busy_text(const char *text) {
    if (ui_on()) cui_set_busy_text(g_cui, text);
}
void ui_voice_hint(const char *text) {
    if (!ui_on()) return;
    if (!text || !*text) { cui_set_hint(g_cui, NULL); return; }
    char buf[160];
    snprintf(buf, sizeof buf, "ð¤ %s", text);
    cui_set_hint(g_cui, buf);
}
void ui_footer_update(long gen, double tps) {
    if (ui_on()) cui_set_progress(g_cui, gen, tps);
}

void ui_write_out(const char *s, size_t n) {
    ui_stream(CUI_ASSIST, s, n);
}

void ui_stream(CuiStyle st, const char *s, size_t n) {
    if (ui_on()) {
        cui_append(g_cui, st, s, n);
    } else if (st == CUI_THINK) {
        if (g_headless) { fwrite(s, 1, n, stderr); fflush(stderr); }
        else if (oneshot_quiet_on()) oneshot_note(s, n);
        else { fwrite(s, 1, n, stderr); fflush(stderr); }
    } else if (g_headless) {
        fwrite(s, 1, n, stderr);
        fflush(stderr);
    } else if (oneshot_quiet_on() || oneshot_json_on()) {
        oneshot_answer_add(s, n);
    } else {
        fwrite(s, 1, n, stdout);
        fflush(stdout);
    }
}

// One line of a tool card. The UI groups it with the running transcript;
// without a TTY it keeps the old two-space indented output.
void ui_tool_line(const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    char *buf = n > 0 ? malloc((size_t)n + 1) : NULL;
    if (buf) vsnprintf(buf, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    if (ui_on()) cui_note(g_cui, CUI_TOOL, "%s", buf ? buf : "");
    else if (g_headless) {
        fputs("  ", stderr); fputs(buf ? buf : "", stderr);
        fputc('\n', stderr); fflush(stderr);
    } else {
        fputs("  ", stdout); fputs(buf ? buf : "", stdout);
        fputc('\n', stdout); fflush(stdout);
    }
    free(buf);
}

void ui_user_message(const char *s) {
    if (ui_on()) cui_note(g_cui, CUI_USER, "%s", s);
}

unsigned char g_in[4096];
size_t g_in_n, g_in_i;

// SGR mouse reporting (ESC[?1000h + 1006h). Enabled only in raw mode and only
// while the config asks for it; a click or wheel event is returned as
// KEY_MOUSE with the button/x/y globals filled in.
#define KEY_MOUSE (-3)
#define KEY_SHIFT_TAB (-4)
#define KEY_CTRL_P (-5)
#define KEY_PGUP (-6)
#define KEY_PGDN (-7)
static int g_mouse_on;
int g_mouse_b, g_mouse_x, g_mouse_y, g_mouse_release;
int g_mouse_drag, g_mouse_drag_x, g_mouse_drag_y;
CuiHit g_mouse_drag_hit;
int g_mouse_drag_item;

void mouse_set(int on) {
    if (!g_raw_on || g_mouse_on == on) return;
    // 1000 = press/release/wheel, 1002 = drag motion while a button is held,
    // 1006 = SGR coordinates. Drag events let the UI select and copy text even
    // though terminal-native selection is captured.
    const char *seq = on ? "\x1b[?1000h\x1b[?1002h\x1b[?1006h"
                         : "\x1b[?1000l\x1b[?1002l\x1b[?1006l";
    (void)kl_stdout_write(seq, strlen(seq));
    g_mouse_on = on;
}

// A crashed or killed previous session can leave SGR mouse reporting enabled,
// which blocks native drag-selection in the terminal. Always send the disable
// sequence when entering raw mode and on the way out, even if this process
// believes capture is already off.
void mouse_force_off(void) {
    if (!kl_term_is_tty(KL_STDIO_OUT)) return;
    static const char off[] = "\x1b[?1000l\x1b[?1002l\x1b[?1003l\x1b[?1006l\x1b[?1015l";
    (void)kl_stdout_write(off, sizeof off - 1);
    g_mouse_on = 0;
}

// ---- clipboard for mouse selection ---------------------------------------
static int clipboard_cmd(const char *const argv[], const char *text, size_t n) {
    KlProcessSpec spec = { 0 };
    spec.argv = argv;
    spec.timeout_ms = 5000;
    spec.max_output = 1;
    spec.process_group = 1;
    spec.discard_stderr = 1;
    spec.stdin_data = text;
    spec.stdin_len = n;
    KlProcessResult res = { 0 };
    char perr[128] = "";
    if (kl_process_run_capture(&spec, &res, perr, sizeof perr) != 0) return -1;
    int ok = !res.cancelled && !res.timed_out && !res.term_signal &&
             res.exit_code == 0;
    kl_process_result_free(&res);
    return ok ? 0 : -1;
}

static void osc52_copy(const char *text, size_t n) {
    if (!kl_term_is_tty(KL_STDIO_OUT)) return;
    static const char b64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t cap = ((n + 2) / 3) * 4 + 1;
    char *out = malloc(cap);
    if (!out) return;
    size_t j = 0;
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = (unsigned char)text[i] << 16;
        if (i + 1 < n) v |= (unsigned char)text[i + 1] << 8;
        if (i + 2 < n) v |= (unsigned char)text[i + 2];
        out[j++] = b64[(v >> 18) & 63];
        out[j++] = b64[(v >> 12) & 63];
        out[j++] = i + 1 < n ? b64[(v >> 6) & 63] : '=';
        out[j++] = i + 2 < n ? b64[v & 63] : '=';
    }
    out[j] = 0;
    char head[] = "\x1b]52;c;";
    (void)kl_stdout_write(head, sizeof head - 1);
    (void)kl_stdout_write(out, j);
    char tail = '\a';
    (void)kl_stdout_write(&tail, 1);
    free(out);
}

static void clipboard_copy(const char *text, size_t n) {
    if (!text || !n) return;
    if (n > 128 * 1024) n = 128 * 1024;
    const char *way = getenv("WAYLAND_DISPLAY");
    const char *x11 = getenv("DISPLAY");
    int copied = 0;
    if (way && *way) {
        static const char *const av[] = { "wl-copy", NULL };
        if (clipboard_cmd(av, text, n) == 0) copied = 1;
    }
    if (!copied && x11 && *x11) {
        static const char *const av1[] = { "xclip", "-selection", "clipboard", NULL };
        static const char *const av2[] = { "xsel", "--clipboard", "--input", NULL };
        if (clipboard_cmd(av1, text, n) != 0)
            clipboard_cmd(av2, text, n);
    }
    // OSC 52 works inside the terminal itself and is harmless alongside the
    // desktop helpers; it is the fallback when neither helper is installed.
    osc52_copy(text, n);
}

// Shared mouse handling for the transcript viewport. Returns 1 when the event
// was consumed (drag update/copy/release), 0 when the caller should handle a
// click through cui_hit().
int mouse_drag_event(void) {
    int motion = (g_mouse_b & 32) != 0;
    if (g_mouse_drag) {
        if (motion) {
            if (ui_on()) cui_select_update(g_cui, g_mouse_x, g_mouse_y);
            return 1;
        }
        if (g_mouse_release) {
            g_mouse_drag = 0;
            int same = g_mouse_x == g_mouse_drag_x && g_mouse_y == g_mouse_drag_y;
            if (same) {
                if (ui_on()) cui_select_clear(g_cui);
                if (g_mouse_drag_hit == CUI_HIT_CARD && g_mouse_drag_item >= 0 && ui_on())
                    cui_toggle_card(g_cui, g_mouse_drag_item);
            } else if (ui_on()) {
                cui_select_end(g_cui, g_mouse_x, g_mouse_y);
                size_t n = 0;
                char *sel = cui_selection_text(g_cui, &n);
                if (sel && n > 0) clipboard_copy(sel, n);
                free(sel);
            }
            return 1;
        }
        return 1;                       // ignore odd events during a drag
    }
    if (motion || g_mouse_release) return 1;
    return 0;
}

static int ot_input_active(void) {
    return ui_on() && g_cui && cui_input_ot_on(g_cui);
}

// Pull more terminal bytes into g_in. When the OpenTUI backend is active the
// raw bytes go through ot_session_input_feed() first and the translated legacy
// sequences are appended; otherwise stdin is read directly. Unread bytes in
// g_in are compacted to the front, so callers with a partial sequence keep it.
// Returns 1 when bytes are queued, 0 on timeout, -1 on error, -2 when
// interrupted and INPUT_EOF when stdin closed.
#define INPUT_EOF (-3)
static int input_fill(int wait_ms) {
    if (g_in_i > 0) {
        if (g_in_i < g_in_n)
            memmove(g_in, g_in + g_in_i, g_in_n - g_in_i);
        g_in_n -= g_in_i;
        g_in_i = 0;
    }
    if (g_in_n >= sizeof g_in) return 1;

    if (ot_input_active()) {
        uint64_t start = (uint64_t)kl_platform_mono_ns();
        int fell_back = 0;
        for (;;) {
            uint64_t now = (uint64_t)kl_platform_mono_ns();
            uint64_t deadline = 0;
            if (!cui_input_ot_feed(g_cui, NULL, 0, now, &deadline)) {
                fell_back = 1;
                break;
            }
            size_t got = cui_input_ot_take(g_cui, g_in + g_in_n,
                                           sizeof g_in - g_in_n);
            if (got > 0) {
                g_in_n += got;
                return 1;
            }
            if (deadline && now >= deadline) continue;  // flush due timeout
            int poll_ms;
            if (wait_ms == 0) {
                poll_ms = 0;
            } else {
                if (wait_ms > 0) {
                    uint64_t elapsed = (now > start ? now - start : 0) / 1000000ULL;
                    if (elapsed >= (uint64_t)wait_ms) return 0;
                    uint64_t rem = (uint64_t)wait_ms - elapsed;
                    poll_ms = rem > 1000000ULL ? 1000000 : (int)rem;
                } else {
                    poll_ms = -1;
                }
                if (deadline) {
                    // now < deadline here: wake up in time to resolve it.
                    uint64_t dms = (deadline - now + 999999ULL) / 1000000ULL;
                    if (poll_ms < 0 || dms < (uint64_t)poll_ms)
                        poll_ms = (int)dms;
                    if (poll_ms < 1) poll_ms = 1;
                }
            }
            int pr = kl_stdin_poll(poll_ms);
            if (pr == 0) {
                if (wait_ms == 0) return 0;
                if (wait_ms > 0) {
                    uint64_t now2 = (uint64_t)kl_platform_mono_ns();
                    if ((now2 > start ? now2 - start : 0) / 1000000ULL >=
                        (uint64_t)wait_ms)
                        return 0;
                }
                continue;
            }
            if (pr == -2) return -2;
            if (pr < 0) return -1;
            unsigned char raw[2048];
            size_t room = sizeof g_in - g_in_n;
            size_t want = room < sizeof raw ? room : sizeof raw;
            if (want == 0) return 1;
            int intr = 0;
            long n = kl_stdin_read(raw, want, &intr);
            if (n < 0) return intr ? -2 : -1;
            if (n == 0) return INPUT_EOF;
            uint64_t t = (uint64_t)kl_platform_mono_ns();
            if (!cui_input_ot_feed(g_cui, raw, (size_t)n, t, &deadline)) {
                // Backend failed after the bytes were read: keep them raw.
                memcpy(g_in + g_in_n, raw, (size_t)n);
                g_in_n += (size_t)n;
                return 1;
            }
            got = cui_input_ot_take(g_cui, g_in + g_in_n,
                                    sizeof g_in - g_in_n);
            if (got > 0) {
                g_in_n += got;
                return 1;
            }
            if (wait_ms == 0) return 0;
            if (wait_ms > 0) {
                uint64_t now2 = (uint64_t)kl_platform_mono_ns();
                if ((now2 > start ? now2 - start : 0) / 1000000ULL >=
                    (uint64_t)wait_ms)
                    return 0;
            }
        }
        if (!fell_back) return 0;
    }

    // Legacy stdin path (also used after an OpenTUI input failure).
    int pr = kl_stdin_poll(wait_ms < 0 ? -1 : wait_ms);
    if (pr <= 0) return pr;
    int intr = 0;
    size_t room = sizeof g_in - g_in_n;
    size_t want = room < 4096 ? room : 4096;
    if (!want) return 1;
    long n = kl_stdin_read(g_in + g_in_n, want, &intr);
    if (n > 0) { g_in_n += (size_t)n; return 1; }
    if (n == 0) return INPUT_EOF;
    return intr ? -2 : -1;
}

// True when the ESC just read is a bare keypress: no bytes are buffered after
// it and no follow-up arrives within ms. CSI/Alt keys must stay together for
// LineEdit's own sequence handling.
static int esc_is_lone(int ms) {
    if (g_in_i < g_in_n) return 0;
    // OpenTUI only emits a lone ESC after its own follow-up timeout, so an ESC
    // at the end of the translated stream is already known to be Escape.
    if (ot_input_active()) return 1;
    return kl_stdin_poll(ms) == 0;
}

// Short follow-up read for escape sequences; a lone Esc must not block.
int key_timeout(unsigned char *c, int ms) {
    if (g_in_i < g_in_n) { *c = g_in[g_in_i++]; return 1; }
    int pr = input_fill(ms);
    if (pr == INPUT_EOF) return 0;
    if (pr <= 0) return pr;
    return read_key(c);
}

// 1 = data, 0 = EOF, -1 = error, -2 = interrupted by Ctrl-C.
static int refill_keys(void) {
    for (;;) {
        if (g_in_i < g_in_n) return 1;
        // Wait with a timeout so background tabs keep running and their
        // markers stay fresh while the prompt is idle.
        int pr = input_fill(g_tui_idle ? 200 : -1);
        if (pr == 1) return 1;
        if (pr == 0) {
            if (!g_tui_idle) return 0;
            g_tui_idle();
            continue;
        }
        if (pr == INPUT_EOF) return 0;
        if (pr == -2) {
            if (g_intr) return -2;
            if (g_winch) { g_winch = 0; if (g_cui) cui_resized(g_cui); }
            continue;
        }
        return -1;
    }
}

// Decode the few CSI sequences the UI needs before the line editor sees
// them: Shift+Tab (ESC[Z, or modifyOtherKeys ESC[27;2;9~) and Ctrl+P
// (ESC[27;5;112~ / ESC[112;5u). Everything else stays with LineEdit.
static int csi_key(const unsigned char *p, size_t n, char final) {
    if (final == 'Z' && n == 0) return KEY_SHIFT_TAB;
    int v[3] = { 0, 0, 0 }, vi = 0;
    for (size_t i = 0; i < n; i++) {
        if (p[i] >= '0' && p[i] <= '9') v[vi] = v[vi] * 10 + (p[i] - '0');
        else if (p[i] == ';') { if (++vi > 2) return 0; }
        else return 0;
    }
    if (final == '~' && vi == 0) {
        if (v[0] == 5) return KEY_PGUP;
        if (v[0] == 6) return KEY_PGDN;
    }
    if (final == '~' && vi == 2 && v[0] == 27) {
        if (v[2] == 112 && (v[1] == 5 || v[1] == 6)) return KEY_CTRL_P;
        if (v[2] == 9 && v[1] == 2) return KEY_SHIFT_TAB;
    }
    if (final == 'u') {
        int key = v[0], mod = vi >= 1 ? v[1] : 1;
        if (key == 112 && (mod == 5 || mod == 6)) return KEY_CTRL_P;
        if (key == 9 && mod == 2) return KEY_SHIFT_TAB;
    }
    return 0;
}

// 1 = byte, 0 = EOF, -1 = error, -2 = interrupted by Ctrl-C, KEY_MOUSE,
// KEY_SHIFT_TAB, KEY_CTRL_P.
int read_key(unsigned char *c) {
    int r = refill_keys();
    if (r <= 0) return r;
    if (g_in[g_in_i] == 0x1b && g_in_i + 1 < g_in_n && g_in[g_in_i + 1] == '[') {
        // A CSI sequence may be split across reads; give it one short grace
        // period, then let LineEdit's own state machine take over.
        for (int attempt = 0; attempt < 2; attempt++) {
            size_t j = g_in_i + 2;
            while (j < g_in_n && (g_in[j] < 0x40 || g_in[j] > 0x7e)) j++;
            if (j < g_in_n) {
                if (g_in[g_in_i + 2] != '<') {
                    int code = csi_key(g_in + g_in_i + 2, j - (g_in_i + 2),
                                       (char)g_in[j]);
                    if (code) { g_in_i = j + 1; return code; }
                }
                break;
            }
            if (input_fill(10) != 1) break;
        }
    }
    if (g_in[g_in_i] == 0x1b && g_in_i + 2 < g_in_n &&
        g_in[g_in_i + 1] == '[' && g_in[g_in_i + 2] == '<') {
        size_t j = g_in_i + 3;
        int vals[3] = { 0, 0, 0 }, vi = 0, ok = 1;
        while (j < g_in_n && g_in[j] != 'M' && g_in[j] != 'm') {
            unsigned char ch = g_in[j];
            if (ch == ';') { if (++vi > 2) { ok = 0; break; } }
            else if (ch >= '0' && ch <= '9') vals[vi] = vals[vi] * 10 + (ch - '0');
            else { ok = 0; break; }
            j++;
        }
        if (ok && j < g_in_n) {
            g_mouse_b = vals[0];
            g_mouse_x = vals[1];
            g_mouse_y = vals[2];
            g_mouse_release = g_in[j] == 'm';
            g_in_i = j + 1;
            return KEY_MOUSE;
        }
        if (ok && j >= g_in_n) {
            // A report split across reads: keep the prefix and read the rest.
            // input_fill() compacts unread bytes to the front and appends.
            int r = input_fill(-1);
            if (r == 1) return read_key(c);
            if (r == -2 && !g_intr) return read_key(c);
        }
    }
    if (g_in[g_in_i] == 0x10) { g_in_i++; return KEY_CTRL_P; }
    *c = g_in[g_in_i++];
    return 1;
}

// Byte offset for a visual column in the line buffer (UTF-8 aware).
static size_t pos_for_visual(const char *buf, size_t len, size_t vc) {
    size_t i = 0, col = 0;
    while (i < len && col < vc) {
        unsigned char b = (unsigned char)buf[i];
        if (b == '\n') { i++; col++; continue; }
        i++;
        while (i < len && ((unsigned char)buf[i] & 0xC0) == 0x80) i++;
        col++;
    }
    return i;
}

// Replace the line contents as if typed; used by palette completion.
static void line_set(LineEdit *e, const char *s) {
    e->len = 0;
    e->pos = 0;
    if (e->cap) e->buf[0] = 0;
    for (const char *p = s; *p; p++) le_feed(e, (unsigned char)*p);
}

// ---- command palette ------------------------------------------------------

static const CuiCmd g_cmds[] = {
    { "/help",     "show every command", NULL, "все команды" },
    { "/settings", "open the settings panel", NULL, "панель настроек" },
    { "/status",   "session, worker and engine status", NULL, "статус сессии, воркера и движка" },
    { "/stop",     "interrupt the current generation", NULL, "прервать генерацию" },
    { "/mode",     "switch chat / agent / plan", NULL, "режим chat / agent / plan" },
    { "/session",  "session totals", NULL, "итоги сессии" },
    { "/clear",    "drop the conversation", NULL, "очистить диалог" },
    { "/reset",    "drop the conversation and the cache", NULL, "очистить диалог и кэш" },
    { "/save",     "write the conversation as JSON", NULL, "сохранить диалог в JSON" },
    { "/sessions", "list saved sessions", NULL, "список сохранённых сессий" },
    { "/resume",   "continue a saved session", NULL, "продолжить сохранённую сессию" },
    { "/model",    "pick a model or reload a path", NULL, "выбрать модель или путь" },
    { "/models",   "list local, cloud and engine models", NULL, "список всех моделей" },
    { "/ctx",      "reload with a different context size", NULL, "другой размер контекста" },
    { "/set",      "change one setting and save it", NULL, "изменить и сохранить настройку" },
    { "/policy",   "show or add tool permission rules", NULL, "правила доступа к инструментам" },
    { "/lang",     "interface language: en or ru", NULL, "язык интерфейса: en или ru" },
    { "/update",   "check for and install a newer release", NULL, "проверить и установить новую версию" },
    { "/n",        "max new tokens", NULL, "макс. новых токенов" },
    { "/temp",     "temperature", NULL, "температура" },
    { "/topk",     "top-k", NULL, "top-k" },
    { "/topp",     "top-p", NULL, "top-p" },
    { "/minp",     "min-p", NULL, "min-p" },
    { "/repeat",   "repetition penalty", NULL, "штраф повторов" },
    { "/repeat-n", "penalty window", NULL, "окно штрафа" },
    { "/seed",     "random seed", NULL, "зерно генерации" },
    { "/think",    "thinking prefix on / off", NULL, "размышления вкл/выкл" },
    { "/greedy",   "greedy decoding on / off", NULL, "жадная выборка вкл/выкл" },
    { "/raw",      "send the line without the chat template", NULL, "без chat-шаблона" },
    { "/stats",    "stats line on / off", NULL, "строка статистики вкл/выкл" },
    { "/sys",      "system prompt", NULL, "системный промпт" },
    { "/exit",     "leave", NULL, "выйти" },
    { "/quit",     "leave", NULL, "выйти" },
};
#define NCMDS ((int)(sizeof g_cmds / sizeof g_cmds[0]))

static CuiCmd g_pal[NCMDS];
static int g_pal_n;
static int g_pal_open;

static int cmd_needs_arg(const char *name) {
    static const char *const a[] = {
        "/mode", "/ctx", "/set", "/n", "/temp", "/topk", "/topp",
        "/minp", "/repeat", "/repeat-n", "/seed", "/think", "/greedy",
        "/raw", "/stats", "/sys", "/lang", NULL
    };
    for (int i = 0; a[i]; i++) if (!strcmp(a[i], name)) return 1;
    return 0;
}

// Rebuild the filtered list. force=1 is the Ctrl+P palette: it stays open and
// filters whatever is typed. Without force the palette follows the input: it
// opens on a leading "/word" and closes as soon as that word ends.
static void pal_refresh(LineEdit *e, int force, int *psel) {
    const char *b = e->buf ? e->buf : "";
    size_t len = e->len;
    int show = 0;
    const char *pat = b;
    size_t plen = 0;

    if (len > 0 && !memchr(b, '\n', len) && !memchr(b, ' ', len)) {
        if (b[0] == '/') { show = 1; pat = b + 1; plen = len - 1; }
        else if (force) { show = 1; pat = b; plen = len; }
    } else if (len == 0 && force) {
        show = 1;
    }

    if (!show) {
        g_pal_n = 0;
        g_pal_open = 0;
        if (ui_on()) cui_clear_palette(g_cui);
        return;
    }
    int n = 0;
    for (int i = 0; i < NCMDS; i++) {
        const char *name = g_cmds[i].name;
        if (name[0] == '/') name++;
        if (plen && strncmp(name, pat, plen)) continue;
        g_pal[n++] = g_cmds[i];
    }
    g_pal_n = n;
    g_pal_open = 1;
    if (*psel >= n) *psel = n ? n - 1 : 0;
    if (*psel < 0) *psel = 0;
    if (ui_on()) cui_set_palette(g_cui, g_pal, n, *psel);
}

// 1 = returned a command to run, 2 = filled the line and needs an argument.
static int pal_exec(LineEdit *e, int sel, char **cmd) {
    // A fully typed command beats the highlighted prefix match: /sessions
    // must not run /session just because that entry sorts first.
    const char *typed = e->buf ? e->buf : "";
    size_t tl = e->len;
    while (tl > 0 && (typed[tl - 1] == ' ' || typed[tl - 1] == '\t')) tl--;
    if (tl > 0 && typed[0] == '/') {
        for (int i = 0; i < NCMDS; i++) {
            if (strlen(g_cmds[i].name) != tl ||
                strncmp(g_cmds[i].name, typed, tl) != 0) continue;
            if (!cmd_needs_arg(g_cmds[i].name)) {
                *cmd = strdup(g_cmds[i].name);
                return *cmd ? 1 : 0;
            }
            line_set(e, g_cmds[i].name);
            le_feed(e, ' ');
            return 2;
        }
    }
    if (sel < 0 || sel >= g_pal_n) return 0;
    const char *name = g_pal[sel].name;
    if (!cmd_needs_arg(name)) {
        *cmd = strdup(name);
        return 1;
    }
    line_set(e, name);
    le_feed(e, ' ');
    return 2;
}

static void cycle_mode(Chat *c) {
    mode_switch(c, (c->mode + 1) % 3);
}

// A terminal has no key-up event; a held key is reported as auto-repeat bytes.
// Push-to-talk therefore keeps recording while Ctrl+G repeats arrive and ends
// the turn after a quiet gap. Before the first repeat (initial repeat delay),
// or for a quick tap, it stops after VOICE_KEY_INITIAL_MS. Once repeats are
// seen the quiet gap follows the observed repeat cadence.
#define VOICE_KEY_INITIAL_MS  1200.0
#define VOICE_KEY_QUIET_MIN   200.0
static double g_voice_last_key_ms;
static double g_voice_repeat_gap_ms;
static int g_voice_have_repeat;

// Polled by the recorder while the microphone is live. Only Ctrl+G bytes are
// consumed; any other typed-ahead input stays untouched for the line editor.
static int voice_stop_poll(void *ctx) {
    (void)ctx;
    if (!g_raw_on) return 0;
    double now = now_ms();
    for (;;) {
        if (g_in_i >= g_in_n) {
            if (input_fill(0) <= 0) break;
        }
        if (g_in[g_in_i] != 0x07) break;
        g_in_i++;
        double gap = now - g_voice_last_key_ms;
        if (gap > 1.0) {
            if (!g_voice_have_repeat || gap < g_voice_repeat_gap_ms) {
                g_voice_repeat_gap_ms = gap;
                g_voice_have_repeat = 1;
            }
        }
        g_voice_last_key_ms = now;
    }
    if (g_intr) return 1;
    double quiet = g_voice_have_repeat
        ? g_voice_repeat_gap_ms * 2.5 + 60.0
        : VOICE_KEY_INITIAL_MS;
    if (quiet < VOICE_KEY_QUIET_MIN) quiet = VOICE_KEY_QUIET_MIN;
    if (quiet > 2000.0) quiet = 2000.0;
    now = now_ms();
    return now - g_voice_last_key_ms >= quiet;
}

// Drop the current input line after a cancellation, resetting the palette,
// dictation counter and on-screen buffer.
static void input_drop_line(LineEdit *e, int *pal, int *dict_parts) {
    le_clear(e);
    le_reset(e);
    *pal = 0;
    *dict_parts = 0;
    if (ui_on()) {
        cui_clear_palette(g_cui);
        cui_set_input(g_cui, "", 0, 0);
    } else {
        fputs("^C\n", stdout);
    }
}

char *read_message_tty(Chat *c, const char *prompt) {
    (void)prompt;
    LineEdit e;
    le_init(&e);
    int pal = 0, psel = 0;
    int dict_parts = 0;      // Ctrl+G insertions in the current input line
    double last_ctrl_g = -1e9;
    if (ui_on()) {
        cui_set_input(g_cui, "", 0, 0);
        cui_clear_palette(g_cui);
    }
    for (;;) {
        unsigned char ch;
        int r = read_key(&ch);

        if (r == KEY_MOUSE) {
            if (g_mouse_b & 64) {
                cui_hit(g_cui, g_mouse_x, g_mouse_y, g_mouse_b,
                        g_mouse_release, NULL);
                history_after_scroll(c, (g_mouse_b & 3) == 0 ? -1 : 1);
                continue;
            }
            if (mouse_drag_event()) continue;
            int item = -1;
            CuiHit hit = cui_hit(g_cui, g_mouse_x, g_mouse_y, g_mouse_b,
                                 g_mouse_release, &item);
            if ((g_mouse_b & 3) == 0 && ui_on() &&
                (hit == CUI_HIT_VIEW || hit == CUI_HIT_CARD)) {
                g_mouse_drag = 1;
                g_mouse_drag_x = g_mouse_x;
                g_mouse_drag_y = g_mouse_y;
                g_mouse_drag_hit = hit;
                g_mouse_drag_item = item;
                cui_select_begin(g_cui, g_mouse_x, g_mouse_y);
                continue;
            }
            if (hit == CUI_HIT_SETTINGS) {
                if (ui_on()) cui_select_clear(g_cui);
                open_settings(c);
                if (c->async) chat_hands_free_sync(c);
            } else if (hit == CUI_HIT_UPDATE) {
                update_command(c, 0, 1);
            } else if (hit == CUI_HIT_CARD) {
                if (item >= 0) cui_toggle_card(g_cui, item);
            } else if (hit == CUI_HIT_JUMP) {
                cui_jump_latest(g_cui);
            } else if (hit == CUI_HIT_SHELL) {
                if (ui_on()) cui_select_clear(g_cui);
                cui_panel_toggle(g_cui, -1);
            } else if (hit == CUI_HIT_PANEL_TAB) {
                cui_panel_tab(g_cui, item);
            } else if (hit == CUI_HIT_PANEL_ROW) {
                if (item >= 0) cui_toggle_card(g_cui, item);
                cui_panel_toggle(g_cui, 0);
                cui_jump_latest(g_cui);
            } else if (hit == CUI_HIT_PALETTE) {
                char *cmd = NULL;
                psel = item;
                int a = pal_exec(&e, psel, &cmd);
                if (a == 1) {
                    if (ui_on()) cui_clear_palette(g_cui);
                    le_free(&e);
                    return cmd;
                }
                pal = 0;
                if (ui_on()) cui_clear_palette(g_cui);
            } else if (hit == CUI_HIT_INPUT) {
                size_t vc = item > 0 ? (size_t)item : 0;
                e.pos = pos_for_visual(e.buf ? e.buf : "", e.len, vc);
            }
            if (ui_on()) cui_set_input(g_cui, e.buf ? e.buf : "", e.len, e.pos);
            continue;
        }
        if (r == 1 && ch == 0x02) {          // Ctrl+B: shell/commands panel
            if (ui_on()) cui_panel_toggle(g_cui, -1);
            continue;
        }
        if (ui_on() && cui_panel_on(g_cui) && r == 1) {
            if (ch == '\t') { cui_panel_key(g_cui, CUI_PK_TAB); continue; }
            if (ch == '\r' || ch == '\n') { cui_panel_key(g_cui, CUI_PK_ENTER); continue; }
            if (ch == 0x1b) {
                unsigned char k2 = 0, k3 = 0;
                if (key_timeout(&k2, 25) == 1 && k2 == '[' &&
                    key_timeout(&k3, 25) == 1) {
                    if (k3 == 'A') { cui_panel_key(g_cui, CUI_PK_UP); continue; }
                    if (k3 == 'B') { cui_panel_key(g_cui, CUI_PK_DOWN); continue; }
                    if (k3 == 'C') { cui_panel_key(g_cui, CUI_PK_TAB); continue; }
                    if (k3 == 'D') { cui_panel_key(g_cui, CUI_PK_BACKTAB); continue; }
                }
                cui_panel_key(g_cui, CUI_PK_ESC);
                continue;
            }
        }
        if (ui_on() && cui_panel_on(g_cui) && r == KEY_SHIFT_TAB) {
            cui_panel_key(g_cui, CUI_PK_BACKTAB);
            continue;
        }
        if (r == KEY_SHIFT_TAB) {
            cycle_mode(c);
            pal = 0;
            if (ui_on()) cui_clear_palette(g_cui);
            continue;
        }
        if (r == KEY_CTRL_P) {
            pal = !pal;
            psel = 0;
            if (pal) pal_refresh(&e, 1, &psel);
            else if (ui_on()) cui_clear_palette(g_cui);
            continue;
        }
        if (r == KEY_PGUP || r == KEY_PGDN) {
            int dir = r == KEY_PGUP ? -1 : 1;
            if (ui_on()) {
                cui_page(g_cui, dir);
                history_after_scroll(c, dir);
            }
            continue;
        }
        if (r == -2) {                       // Ctrl-C while editing: drop line
            if (c->async && c->cfg.hands_free) {
                // In hands-free Ctrl+C leaves voice mode (stops listening,
                // speech and a running turn) and returns to the text prompt.
                c->cfg.hands_free = 0;
                chat_hands_free_stop(c);
                if (chat_async_turn_busy(c)) chat_async_cancel(c);
                chat_speak_stop();
                g_intr = 0;
                chat_log("[hands-free: off]\n");
                input_drop_line(&e, &pal, &dict_parts);
                continue;
            }
            if (chat_async_busy(c)) {
                if (chat_async_turn_busy(c)) {
                    chat_async_cancel(c);
                    chat_log("[%s]\n", trc("stopping…", "останавливаю…"));
                } else {
                    g_intr = 0;
                    chat_log("[%s]\n", trc("model loading cannot be cancelled; /status for details",
                                             "загрузку модели нельзя отменить; /status — подробнее"));
                }
                continue;
            }
            g_intr = 0;
            input_drop_line(&e, &pal, &dict_parts);
            continue;
        }
        if (r <= 0) { le_free(&e); return NULL; }

        if (ch == 0x0f) {                    // Ctrl+O: toggle mouse capture silently
            c->cfg.mouse = !c->cfg.mouse;
            mouse_set(c->cfg.mouse);
            continue;
        }

        if (ch == 0x07) {                    // Ctrl+G: hold-to-talk
            double t = now_ms();
            if (t - last_ctrl_g < VOICE_KEY_QUIET_MIN) {
                last_ctrl_g = t;             // bounce after a stop: swallow
                continue;
            }
            last_ctrl_g = t;
            // Hold-to-talk records until the key is released (inferred from
            // the end of terminal auto-repeat), with a generous ceiling.
            int max_ms = 60000;
            if (ui_on())
                cui_set_hint(g_cui, trc("release Ctrl+G to stop",
                                        "отпустите Ctrl+G — стоп"));
            g_voice_last_key_ms = t;
            g_voice_repeat_gap_ms = 0.0;
            g_voice_have_repeat = 0;
            void *vp = chat_voice_preview_begin(&e, ui_on() ? g_cui : NULL);
            char *spoken = chat_voice_record_stream(max_ms, &c->cfg,
                                                    voice_stop_poll, NULL,
                                                    chat_voice_preview_show, vp);
            chat_voice_preview_end(vp);
            last_ctrl_g = now_ms();
            int got_text = spoken != NULL;
            if (spoken) {
                for (const char *p = spoken; *p; p++)
                    le_feed(&e, (unsigned char)(*p == '\n' ? ' ' : *p));
                free(spoken);
                dict_parts++;
            }
            if (ui_on()) {
                cui_set_hint(g_cui, NULL);
                cui_set_input(g_cui, e.buf ? e.buf : "", e.len, e.pos);
            }
            if (got_text) {
                // Holding the line in agent/plan keeps a long request whole:
                // Enter is the only thing that sends it, and the status line
                // says how to add the next phrase.
                int hold = c->cfg.dict_hold;
                if (hold < 0) hold = c->mode != MODE_CHAT;
                if (hold)
                    chat_log(trc("[dictation: part %d, Enter sends, Ctrl+G adds more]\n",
                                 "[диктовка: часть %d, Enter — отправить, "
                                 "Ctrl+G — ещё]\n"), dict_parts);
            }
            continue;
        }

        if (ch == 0x14) {                    // Ctrl+T: speak the last answer
            speak_last(c);
            continue;
        }

        // Arrows move the palette selection; Esc closes it.
        if (pal && ch == 0x1b) {
            unsigned char k2 = 0, k3 = 0;
            if (key_timeout(&k2, 25) == 1 && k2 == '[' && key_timeout(&k3, 25) == 1) {
                if (k3 == 'A' && psel > 0) psel--;
                else if (k3 == 'B' && psel + 1 < g_pal_n) psel++;
                pal_refresh(&e, 1, &psel);
                continue;
            }
            pal = 0;
            if (ui_on()) cui_clear_palette(g_cui);
            continue;
        }

        if (pal) {
            if (ch == '\r' || ch == '\n') {
                char *cmd = NULL;
                int a = pal_exec(&e, psel, &cmd);
                if (a == 1) {
                    if (ui_on()) cui_clear_palette(g_cui);
                    le_free(&e);
                    return cmd;
                }
                pal = 0;
                if (ui_on()) {
                    cui_clear_palette(g_cui);
                    cui_set_input(g_cui, e.buf ? e.buf : "", e.len, e.pos);
                }
                // a == 2 completed a command that needs an argument; a == 0
                // is an unlisted command and Enter should submit it as typed.
                if (a == 2) continue;
            }
            else if (ch == '\t') {
                if (psel >= 0 && psel < g_pal_n) line_set(&e, g_pal[psel].name);
                pal = 0;
                if (ui_on()) {
                    cui_clear_palette(g_cui);
                    cui_set_input(g_cui, e.buf ? e.buf : "", e.len, e.pos);
                }
                continue;
            }
        }

        if (r == 1 && ch == 0x1b && chat_async_busy(c) && esc_is_lone(35)) {
            // A lone Esc interrupts a background turn. CSI/Alt sequences are
            // left untouched for the line editor below. Loading is not
            // cancellable.
            if (chat_async_turn_busy(c)) {
                chat_async_cancel(c);
                chat_log("[%s]\n", trc("stopping…", "останавливаю…"));
            } else {
                chat_log("[%s]\n", trc("model loading cannot be cancelled; /status for details",
                                         "загрузку модели нельзя отменить; /status — подробнее"));
            }
            continue;
        }
        if (le_feed(&e, ch)) {
            if (e.submit) {
                char *line = le_take_line(&e);
                if (ui_on()) {
                    cui_clear_palette(g_cui);
                    cui_set_input(g_cui, "", 0, 0);
                } else {
                    fputc('\n', stdout);
                }
                le_free(&e);
                return line;
            }
            if (e.eof) { le_free(&e); return NULL; }
            if (e.cancel) {
                input_drop_line(&e, &pal, &dict_parts);
                continue;
            }
        }
        if (e.clear) {
            e.clear = 0;
            if (ui_on()) cui_clear(g_cui);
            else fputs("\x1b[2J\x1b[H", stdout);
        }
        if (ui_on()) {
            cui_set_input(g_cui, e.buf ? e.buf : "", e.len, e.pos);
            pal_refresh(&e, pal, &psel);
            pal = g_pal_open;
        }
    }
}

