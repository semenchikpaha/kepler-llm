// chat_tui.c — terminal raw mode, line editor loop, command palette and
// transcript UI helpers.
//
// Frontend-private: shared declarations live in chat_internal.h, the engine
// stays in kepler.h.
#include "chat_internal.h"
#include "agent_attach.h"
#include "../src/agent_tools_internal.h"
#include "oneshot.h"
#include <ctype.h>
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
    { "/keys",     "show every key binding", NULL, "все привязки клавиш" },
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
    { "/restart",  "restart chat with the current model", NULL, "перезапустить чат" },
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

#define PAL_FILES_MAX 200
static CuiCmd g_pal[NCMDS + PAL_FILES_MAX];
static int g_pal_n;
static int g_pal_open;
static int g_pal_file_mode;
static size_t g_pal_tok_start, g_pal_tok_end;
static char *g_pal_files[PAL_FILES_MAX];
static int g_pal_files_n;

static void pal_free_files(void) {
    for (int i = 0; i < g_pal_files_n; i++) free(g_pal_files[i]);
    g_pal_files_n = 0;
    g_pal_file_mode = 0;
}

// The word under the cursor is an @reference when it starts at a word
// boundary with '@'. Returns its byte span in the line and the filter needle
// typed so far (after '@', up to the cursor).
static int attach_token_at(const LineEdit *e, size_t *start, size_t *end,
                           const char **needle, size_t *nlen) {
    const char *b = e->buf ? e->buf : "";
    size_t len = e->len < e->cap ? e->len : e->cap;
    size_t pos = e->pos <= len ? e->pos : len;
    size_t s = pos;
    while (s > 0 && !isspace((unsigned char)b[s - 1])) s--;
    if (s >= pos || b[s] != '@') return 0;
    if (s > 0 && !isspace((unsigned char)b[s - 1])) return 0;
    size_t t = pos;
    while (t < len && !isspace((unsigned char)b[t])) t++;
    *start = s;
    *end = t;
    *needle = b + s + 1;
    *nlen = pos > s + 1 ? pos - (s + 1) : 0;
    return 1;
}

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

    // An @reference in the input opens the attachment picker regardless of
    // whether the palette was explicitly requested.
    size_t ts = 0, te = 0, tn = 0;
    const char *tneedle = NULL;
    if (attach_token_at(e, &ts, &te, &tneedle, &tn)) {
        char needle[1024] = "";
        if (tn >= sizeof needle) tn = sizeof needle - 1;
        memcpy(needle, tneedle, tn);
        needle[tn] = 0;
        pal_free_files();
        char cwd[PATH_MAX] = "";
        if (kl_platform_cwd(cwd, sizeof cwd) != 0) cwd[0] = 0;
        g_pal_files_n = agent_attach_list_files(cwd, needle, g_pal_files,
                                                PAL_FILES_MAX);
        g_pal_file_mode = 1;
        g_pal_tok_start = ts;
        g_pal_tok_end = te;
        g_pal_n = g_pal_files_n;
        if (g_pal_n <= 0) {
            g_pal_open = 0;
            pal_free_files();
            if (ui_on()) cui_clear_palette(g_cui);
            return;
        }
        for (int i = 0; i < g_pal_files_n; i++) {
            g_pal[i].name = g_pal_files[i];
            g_pal[i].desc = trc("attach file", "вложить файл");
            g_pal[i].detail = NULL;
            g_pal[i].desc_ru = "файл";
        }
        if (*psel >= g_pal_n) *psel = g_pal_n - 1;
        if (*psel < 0) *psel = 0;
        g_pal_open = 1;
        if (ui_on())
            cui_set_menu(g_cui, trc("Attach file", "Вложить файл"),
                         g_pal, g_pal_n, *psel);
        return;
    }
    pal_free_files();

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

// 1 = returned a command to run, 2 = filled the line and needs an argument,
// 3 = replaced an @reference in place.
static int pal_exec(LineEdit *e, int sel, char **cmd) {
    if (g_pal_file_mode) {
        if (sel < 0 || sel >= g_pal_n || !g_pal_files[sel]) return 0;
        const char *path = g_pal_files[sel];
        const char *b = e->buf ? e->buf : "";
        size_t len = e->len;
        size_t ts = g_pal_tok_start <= len ? g_pal_tok_start : len;
        size_t te = g_pal_tok_end <= len ? g_pal_tok_end : len;
        if (te < ts) te = ts;
        size_t pl = strlen(path);
        char *nb = malloc(ts + 1 + pl + (len - te) + 1);
        if (!nb) return 0;
        memcpy(nb, b, ts);
        nb[ts] = '@';
        memcpy(nb + ts + 1, path, pl);
        memcpy(nb + ts + 1 + pl, b + te, len - te);
        nb[ts + 1 + pl + (len - te)] = 0;
        line_set(e, nb);
        free(nb);
        e->pos = ts + 1 + pl;
        return 3;
    }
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

// ---- prompt keymap --------------------------------------------------------
// One registry decides which action a key means in the current focus: the
// input line, the command palette or the shell/commands panel. Key handlers in
// read_message_tty() dispatch on these actions instead of checking raw bytes.
// A leader chord (Ctrl+X, then a key) and the per-layer scopes live in the
// reusable src/chat_keymap.c registry.
enum {
    ACT_NONE = 0,
    ACT_PANEL_TOGGLE,
    ACT_PALETTE_TOGGLE,
    ACT_MODE_CYCLE,
    ACT_PAGE_UP,
    ACT_PAGE_DOWN,
    ACT_CANCEL,
    ACT_MOUSE_TOGGLE,
    ACT_DICTATE,
    ACT_SPEAK,
    ACT_PALETTE_UP,
    ACT_PALETTE_DOWN,
    ACT_PALETTE_REFRESH,
    ACT_PALETTE_ENTER,
    ACT_PALETTE_COMPLETE,
    ACT_PALETTE_CLOSE,
    ACT_PANEL_TAB,
    ACT_PANEL_BACKTAB,
    ACT_PANEL_ENTER,
    ACT_PANEL_UP,
    ACT_PANEL_DOWN,
    ACT_PANEL_STOP,
    ACT_PANEL_CLOSE,
    ACT_INTERRUPT
};

static Keymap *g_prompt_keymap;

static Keymap *prompt_keymap(void) {
    if (g_prompt_keymap) return g_prompt_keymap;
    Keymap *km = km_new();
    if (!km) return NULL;
    int app = km_add_layer(km, "app", KM_SCOPE_GLOBAL, 0);
    int input = km_add_layer(km, "input", KM_SCOPE_INPUT, 10);
    int lead = km_add_layer(km, "leader", KM_SCOPE_ANY, 20);
    int pal = km_add_layer(km, "palette", KM_SCOPE_PALETTE, 50);
    int panel = km_add_layer(km, "panel", KM_SCOPE_PANEL, 60);
    km_set_timeout(km, 1000);
    km_set_leader(km, km_make_key('x', KM_MOD_CTRL));

    km_bind_named(km, app, ACT_PANEL_TOGGLE, "panel.toggle",
                  km_make_key('b', KM_MOD_CTRL));
    km_bind_named(km, app, ACT_PALETTE_TOGGLE, "palette.toggle",
                  km_make_key('p', KM_MOD_CTRL));
    km_bind_named(km, app, ACT_CANCEL, "prompt.cancel",
                  km_make_key('c', KM_MOD_CTRL));
    km_bind_named(km, app, ACT_PAGE_UP, "history.page-up",
                  km_make_key(KM_K_PGUP, 0));
    km_bind_named(km, app, ACT_PAGE_DOWN, "history.page-down",
                  km_make_key(KM_K_PGDN, 0));

    km_bind_named(km, input, ACT_MODE_CYCLE, "mode.cycle",
                  km_make_key(KM_K_TAB, KM_MOD_SHIFT));
    km_bind_named(km, input, ACT_INTERRUPT, "turn.interrupt",
                  km_make_key(KM_K_ESC, 0));
    km_bind_named(km, input, ACT_MOUSE_TOGGLE, "mouse.toggle",
                  km_make_key('o', KM_MOD_CTRL));
    km_bind_named(km, input, ACT_DICTATE, "voice.dictate",
                  km_make_key('g', KM_MOD_CTRL));
    km_bind_named(km, input, ACT_SPEAK, "voice.speak-last",
                  km_make_key('t', KM_MOD_CTRL));

    km_bind_leader_named(km, lead, ACT_PANEL_TOGGLE, "leader.panel",
                         km_make_key('b', 0));
    km_bind_leader_named(km, lead, ACT_PALETTE_TOGGLE, "leader.palette",
                         km_make_key('p', 0));
    km_bind_leader_named(km, lead, ACT_MODE_CYCLE, "leader.mode",
                         km_make_key('m', 0));
    km_bind_leader_named(km, lead, ACT_SPEAK, "leader.speak",
                         km_make_key('t', 0));

    km_bind_named(km, pal, ACT_PALETTE_UP, "palette.up",
                  km_make_key(KM_K_UP, 0));
    km_bind_named(km, pal, ACT_PALETTE_DOWN, "palette.down",
                  km_make_key(KM_K_DOWN, 0));
    km_bind_named(km, pal, ACT_PALETTE_REFRESH, "palette.left",
                  km_make_key(KM_K_LEFT, 0));
    km_bind_named(km, pal, ACT_PALETTE_REFRESH, "palette.right",
                  km_make_key(KM_K_RIGHT, 0));
    km_bind_named(km, pal, ACT_PALETTE_COMPLETE, "palette.complete",
                  km_make_key(KM_K_TAB, 0));
    km_bind_named(km, pal, ACT_PALETTE_ENTER, "palette.accept",
                  km_make_key(KM_K_ENTER, 0));
    km_bind_named(km, pal, ACT_PALETTE_CLOSE, "palette.close",
                  km_make_key(KM_K_ESC, 0));

    km_bind_named(km, panel, ACT_PANEL_TAB, "panel.next-tab",
                  km_make_key(KM_K_TAB, 0));
    km_bind_named(km, panel, ACT_PANEL_BACKTAB, "panel.prev-tab",
                  km_make_key(KM_K_TAB, KM_MOD_SHIFT));
    km_bind_named(km, panel, ACT_PANEL_ENTER, "panel.enter",
                  km_make_key(KM_K_ENTER, 0));
    km_bind_named(km, panel, ACT_PANEL_UP, "panel.up",
                  km_make_key(KM_K_UP, 0));
    km_bind_named(km, panel, ACT_PANEL_DOWN, "panel.down",
                  km_make_key(KM_K_DOWN, 0));
    km_bind_named(km, panel, ACT_PANEL_STOP, "panel.stop",
                  km_make_key('d', KM_MOD_CTRL));
    km_bind_named(km, panel, ACT_PANEL_TAB, "panel.right",
                  km_make_key(KM_K_RIGHT, 0));
    km_bind_named(km, panel, ACT_PANEL_BACKTAB, "panel.left",
                  km_make_key(KM_K_LEFT, 0));
    km_bind_named(km, panel, ACT_PANEL_CLOSE, "panel.close",
                  km_make_key(KM_K_ESC, 0));

    g_prompt_keymap = km;
    return km;
}

// Print the prompt keymap layers and their bindings (the /keys command).
// The diagnostics come from the registry itself, so the listing cannot drift
// from the handlers in read_message_tty().
void keymap_command(void) {
    Keymap *km = prompt_keymap();
    if (!km) return;
    size_t need = km_describe_buf(km, KM_SCOPE_ANY, NULL, 0);
    char *buf = malloc(need + 1);
    if (!buf) return;
    km_describe_buf(km, KM_SCOPE_ANY, buf, need + 1);
    chat_log("keymap layers (higher priority wins, leader ctrl+x):\n%s", buf);
    free(buf);
}

// Raw read_key() codes returned by read_key_within() in place of a timeout.
#define KEY_WAIT_TIMEOUT (-100)

// read_key() with an optional wall-clock bound. A negative timeout keeps the
// blocking behaviour; otherwise KEY_WAIT_TIMEOUT is returned once the deadline
// passes. While a keymap sequence is pending, refill_keys() must not sleep
// forever waiting for a key that may never come.
static int read_key_within(unsigned char *c, int timeout_ms) {
    if (timeout_ms < 0) return read_key(c);
    uint64_t deadline = (uint64_t)kl_platform_mono_ms() + (uint64_t)timeout_ms;
    for (;;) {
        if (g_in_i < g_in_n) return read_key(c);
        uint64_t now = (uint64_t)kl_platform_mono_ms();
        if (now >= deadline) return KEY_WAIT_TIMEOUT;
        uint64_t rem = deadline - now;
        int pr = input_fill(rem > 1000000ULL ? 1000000 : (int)rem);
        if (pr == 1) return read_key(c);
        if (pr == 0) continue;
        if (pr == INPUT_EOF) return 0;
        if (pr == -2) {
            if (g_intr) return -2;
            if (g_winch) { g_winch = 0; if (g_cui) cui_resized(g_cui); }
            continue;
        }
        return -1;
    }
}

// Normalize one raw byte from LineEdit's perspective into a keymap key. The
// original byte is still passed to le_feed() when no binding claims it, so
// Enter vs Ctrl+J and all text input behave exactly as before.
static KmKey raw_key(unsigned char ch) {
    if (ch == 0x09) return km_make_key(KM_K_TAB, 0);
    if (ch == 0x0d || ch == 0x0a) return km_make_key(KM_K_ENTER, 0);
    if (ch == 0x1b) return km_make_key(KM_K_ESC, 0);
    if (ch == 0x7f || ch == 0x08) return km_make_key(KM_K_BACKSPACE, 0);
    if (ch >= 0x01 && ch <= 0x1a)
        return km_make_key((uint32_t)('a' + ch - 1), KM_MOD_CTRL);
    return km_make_key(ch, 0);
}

static KmKey csi_final_key(unsigned char final) {
    switch (final) {
    case 'A': return km_make_key(KM_K_UP, 0);
    case 'B': return km_make_key(KM_K_DOWN, 0);
    case 'C': return km_make_key(KM_K_RIGHT, 0);
    case 'D': return km_make_key(KM_K_LEFT, 0);
    case 'H': return km_make_key(KM_K_HOME, 0);
    case 'F': return km_make_key(KM_K_END, 0);
    default:  return km_make_key(KM_K_ESC, 0);
    }
}

// While a palette or panel has focus, a lone ESC and an arrow key both start
// with 0x1b. Peek at the follow-up bytes just long enough to tell them apart;
// LineEdit never needs these sequences in this state.
static KmKey read_escape_key(void) {
    unsigned char b = 0;
    if (key_timeout(&b, 25) != 1) return km_make_key(KM_K_ESC, 0);
    if (b == 'O') {
        if (key_timeout(&b, 25) == 1) return csi_final_key(b);
        return km_make_key(KM_K_ESC, 0);
    }
    if (b != '[') return km_make_key(KM_K_ESC, 0);
    for (;;) {
        if (key_timeout(&b, 25) != 1) return km_make_key(KM_K_ESC, 0);
        if (b >= 0x40 && b <= 0x7e) return csi_final_key(b);
    }
}

char *read_message_tty(Chat *c, const char *prompt) {
    (void)prompt;
    LineEdit e;
    le_init(&e);
    Keymap *km = prompt_keymap();
    if (!km) { le_free(&e); return NULL; }
    int pal = 0, psel = 0;
    int dict_parts = 0;      // Ctrl+G insertions in the current input line
    double last_ctrl_g = -1e9;
    if (ui_on()) {
        cui_set_input(g_cui, "", 0, 0);
        cui_clear_palette(g_cui);
    }
    km_reset(km);
    for (;;) {
        int in_pal = pal != 0;
        int in_panel = ui_on() && cui_panel_on(g_cui);
        uint32_t scopes = KM_SCOPE_INPUT;
        if (in_pal) scopes |= KM_SCOPE_PALETTE;
        if (in_panel) scopes |= KM_SCOPE_PANEL;
        km_set_scope(km, scopes);

        int act = 0, have_act = 0;
        unsigned char ch = 0;

        // Resolve an expired pending sequence before waiting for another key.
        if (km_pending(km)) {
            uint64_t now = (uint64_t)kl_platform_mono_ms();
            if (now >= km_pending_deadline(km) &&
                km_tick(km, now, &act) == KM_RESULT_BOUND)
                have_act = 1;
        }
        if (!have_act) {
            int wait = -1;
            if (km_pending(km)) {
                uint64_t now = (uint64_t)kl_platform_mono_ms();
                uint64_t deadline = km_pending_deadline(km);
                uint64_t rem = now < deadline ? deadline - now : 1;
                wait = rem > 1000000ULL ? 1000000 : (int)rem;
            }
            int r = read_key_within(&ch, wait);
            if (r == KEY_WAIT_TIMEOUT) {
                if (km_tick(km, (uint64_t)kl_platform_mono_ms(), &act) ==
                    KM_RESULT_BOUND)
                    have_act = 1;
                else
                    continue;
            } else if (r == KEY_MOUSE) {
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
                } else if (hit == CUI_HIT_NEW_TAB) {
                    if (ui_on()) cui_select_clear(g_cui);
                    chat_tabs_command(c, "new");
                } else if (hit == CUI_HIT_UPDATE) {
                    if (!g_mouse_release) update_command(c, 0, 1);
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
                    if (ui_on()) cui_panel_activate(g_cui, item);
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
            } else if (r == 0 || (r < 0 && r != -2)) {
                le_free(&e);
                return NULL;
            } else {
                KmKey k = km_make_key(0, 0);
                if (r == -2) {
                    k = km_make_key('c', KM_MOD_CTRL);
                } else if (r == KEY_SHIFT_TAB) {
                    k = km_make_key(KM_K_TAB, KM_MOD_SHIFT);
                } else if (r == KEY_CTRL_P) {
                    k = km_make_key('p', KM_MOD_CTRL);
                } else if (r == KEY_PGUP) {
                    k = km_make_key(KM_K_PGUP, 0);
                } else if (r == KEY_PGDN) {
                    k = km_make_key(KM_K_PGDN, 0);
                } else if (ch == 0x1b) {
                    if (in_pal || in_panel) {
                        k = read_escape_key();
                    } else if (chat_async_busy(c) && esc_is_lone(35)) {
                        k = km_make_key(KM_K_ESC, 0);
                    } else {
                        km_reset(km);     // ESC goes to LineEdit; drop a pending chord
                        goto editor;      // CSI/Alt sequence for LineEdit
                    }
                } else {
                    k = raw_key(ch);
                }
                int fr = km_feed(km, k, (uint64_t)kl_platform_mono_ms(), &act);
                if (fr == KM_RESULT_PENDING) continue;
                if (fr == KM_RESULT_BOUND) {
                    have_act = 1;
                } else if (r != 1) {
                    continue;             // unbound special token: swallow
                }
                // An unbound raw byte falls through to the line editor.
            }
        }
        if (have_act) {
            switch (act) {
            case ACT_PANEL_TOGGLE:
                if (ui_on()) cui_panel_toggle(g_cui, -1);
                continue;
            case ACT_PALETTE_TOGGLE:
                pal = !pal;
                psel = 0;
                if (pal) pal_refresh(&e, 1, &psel);
                else if (ui_on()) cui_clear_palette(g_cui);
                continue;
            case ACT_MODE_CYCLE:
                cycle_mode(c);
                pal = 0;
                if (ui_on()) cui_clear_palette(g_cui);
                continue;
            case ACT_PAGE_UP:
            case ACT_PAGE_DOWN: {
                int dir = act == ACT_PAGE_UP ? -1 : 1;
                if (ui_on()) {
                    cui_page(g_cui, dir);
                    history_after_scroll(c, dir);
                }
                continue;
            }
            case ACT_CANCEL:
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
            case ACT_MOUSE_TOGGLE:
                c->cfg.mouse = !c->cfg.mouse;
                mouse_set(c->cfg.mouse);
                continue;
            case ACT_DICTATE: {
                double t = now_ms();
                if (t - last_ctrl_g < VOICE_KEY_QUIET_MIN) {
                    last_ctrl_g = t;         // bounce after a stop: swallow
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
                    ChatVoiceSpeaker spk;
                    chat_voice_last_speaker(&spk);
                    chat_set_voice_speaker(c, &spk);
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
            case ACT_SPEAK:
                speak_last(c);
                continue;
            case ACT_PALETTE_UP:
            case ACT_PALETTE_DOWN:
                if (act == ACT_PALETTE_UP && psel > 0) psel--;
                else if (act == ACT_PALETTE_DOWN && psel + 1 < g_pal_n) psel++;
                pal_refresh(&e, 1, &psel);
                continue;
            case ACT_PALETTE_REFRESH:
                pal_refresh(&e, 1, &psel);
                continue;
            case ACT_PALETTE_CLOSE:
                pal = 0;
                if (ui_on()) cui_clear_palette(g_cui);
                continue;
            case ACT_PALETTE_ENTER: {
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
                if (a == 2 || a == 3) continue;
                // a == 0: an unlisted command is submitted as typed.
                goto editor;
            }
            case ACT_PALETTE_COMPLETE:
                if (g_pal_file_mode) {
                    char *cmd = NULL;
                    pal_exec(&e, psel, &cmd);
                } else if (psel >= 0 && psel < g_pal_n) {
                    line_set(&e, g_pal[psel].name);
                }
                pal = 0;
                if (ui_on()) {
                    cui_clear_palette(g_cui);
                    cui_set_input(g_cui, e.buf ? e.buf : "", e.len, e.pos);
                }
                continue;
            case ACT_PANEL_TAB:
                cui_panel_key(g_cui, CUI_PK_TAB);
                continue;
            case ACT_PANEL_BACKTAB:
                cui_panel_key(g_cui, CUI_PK_BACKTAB);
                continue;
            case ACT_PANEL_ENTER:
                cui_panel_key(g_cui, CUI_PK_ENTER);
                continue;
            case ACT_PANEL_UP:
                cui_panel_key(g_cui, CUI_PK_UP);
                continue;
            case ACT_PANEL_DOWN:
                cui_panel_key(g_cui, CUI_PK_DOWN);
                continue;
            case ACT_PANEL_STOP:
                if (ui_on() && cui_panel_key(g_cui, CUI_PK_STOP))
                    agent_queue_cancel_subagent();
                continue;
            case ACT_PANEL_CLOSE:
                cui_panel_key(g_cui, CUI_PK_ESC);
                continue;
            case ACT_INTERRUPT:
                if (chat_async_turn_busy(c)) {
                    chat_async_cancel(c);
                    chat_log("[%s]\n", trc("stopping…", "останавливаю…"));
                } else {
                    chat_log("[%s]\n", trc("model loading cannot be cancelled; /status for details",
                                             "загрузку модели нельзя отменить; /status — подробнее"));
                }
                continue;
            default:
                continue;
            }
        }
editor:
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
