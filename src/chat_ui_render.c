// chat_ui_render.c — frame buffer, transcript layout and painting.
#define _DEFAULT_SOURCE
#include "chat_ui_internal.h"
#include "clocksub.h"
#include "kl_util.h"
#include "kl_platform.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define C_RESET  "\x1b[0m"
#define C_DIM    "\x1b[2m"
#define C_BOLD   "\x1b[1m"
#define C_ACCENT "\x1b[38;5;75m"
#define C_ACC2   "\x1b[38;5;111m"
#define C_ACC3   "\x1b[38;5;147m"
#define C_GREEN  "\x1b[38;5;114m"
#define C_RED    "\x1b[38;5;203m"
#define C_GRAY   "\x1b[38;5;245m"
#define C_BORDER "\x1b[38;5;240m"
#define C_BG1    "\x1b[48;5;235m"
#define C_BG2    "\x1b[48;5;237m"
#define C_SEL    "\x1b[48;5;238m\x1b[38;5;231m\x1b[1m"
#define C_REV    "\x1b[7m"

// ---- small helpers --------------------------------------------------------

static void get_size(ChatUI *u) {
    int cols = 0, rows = 0;
    if (kl_term_size(&cols, &rows) == 0 && cols > 0 && rows > 0) {
        u->w = cols;
        u->h = rows;
    } else {
        u->w = 80;
        u->h = 24;
    }
    if (u->w < 20) u->w = 20;
    if (u->h < 8) u->h = 8;
}

// UTF-8: return consumed bytes and the code point. Invalid bytes count as one
// byte of width one so the renderer always makes progress.
static size_t u8_next(const char *s, size_t n, unsigned *cp) {
    const unsigned char *p = (const unsigned char *)s;
    if (n == 0) { *cp = 0; return 0; }
    if (p[0] < 0x80) { *cp = p[0]; return 1; }
    if ((p[0] & 0xE0) == 0xC0 && n >= 2) {
        *cp = ((unsigned)(p[0] & 0x1F) << 6) | (p[1] & 0x3F);
        return 2;
    }
    if ((p[0] & 0xF0) == 0xE0 && n >= 3) {
        *cp = ((unsigned)(p[0] & 0x0F) << 12) |
              ((unsigned)(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
        return 3;
    }
    if ((p[0] & 0xF8) == 0xF0 && n >= 4) {
        *cp = ((unsigned)(p[0] & 0x07) << 18) |
              ((unsigned)(p[1] & 0x3F) << 12) |
              ((unsigned)(p[2] & 0x3F) << 6) | (p[3] & 0x3F);
        return 4;
    }
    *cp = p[0];
    return 1;
}

static int cp_width(unsigned cp) {
    if (cp == 0) return 0;
    if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) return 0;
    if (cp >= 0x300 && cp <= 0x36F) return 0;             // combining marks
    if ((cp >= 0x1100 && cp <= 0x115F) ||
        (cp >= 0x2E80 && cp <= 0xA4CF && cp != 0x303F) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) ||
        (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE10 && cp <= 0xFE19) ||
        (cp >= 0xFE30 && cp <= 0xFE6F) ||
        (cp >= 0xFF00 && cp <= 0xFF60) ||
        (cp >= 0xFFE0 && cp <= 0xFFE6) ||
        (cp >= 0x1F300 && cp <= 0x1F64F) ||
        (cp >= 0x1F900 && cp <= 0x1F9FF) ||
        (cp >= 0x20000 && cp <= 0x3FFFD)) return 2;
    return 1;
}

static int text_cols(const char *s, size_t n) {
    int col = 0;
    size_t i = 0;
    while (i < n) {
        unsigned cp;
        size_t adv = u8_next(s + i, n - i, &cp);
        if (!adv) break;
        col += cp_width(cp);
        i += adv;
    }
    return col;
}

// ---- frame buffer ---------------------------------------------------------

typedef struct {
    char *p;
    size_t n, cap;
} Out;

static int o_reserve(Out *o, size_t extra) {
    if (o->n + extra + 1 <= o->cap) return 1;
    size_t cap = o->cap ? o->cap : 4096;
    while (cap < o->n + extra + 1) cap *= 2;
    char *p = realloc(o->p, cap);
    if (!p) return 0;
    o->p = p;
    o->cap = cap;
    return 1;
}

static void o_add(Out *o, const char *s, size_t n) {
    if (!o_reserve(o, n)) return;
    memcpy(o->p + o->n, s, n);
    o->n += n;
    o->p[o->n] = 0;
}

static void o_puts(Out *o, const char *s) { o_add(o, s, strlen(s)); }

static void o_printf(Out *o, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n <= 0) { va_end(ap2); return; }
    if (o_reserve(o, (size_t)n)) {
        vsnprintf(o->p + o->n, o->cap - o->n, fmt, ap2);
        o->n += (size_t)n;
    }
    va_end(ap2);
}

static void o_spaces(Out *o, int n) {
    static const char sp[] = "                                                                ";
    while (n > 0) {
        int k = n > (int)sizeof sp - 1 ? (int)sizeof sp - 1 : n;
        o_add(o, sp, (size_t)k);
        n -= k;
    }
}

// Append UTF-8 text truncated to `cols` terminal columns.
static void o_text(Out *o, const char *s, size_t n, int cols) {
    size_t i = 0;
    int col = 0;
    while (i < n && col < cols) {
        unsigned cp;
        size_t adv = u8_next(s + i, n - i, &cp);
        if (!adv) break;
        int w = cp_width(cp);
        if (col + w > cols) break;
        o_add(o, s + i, adv);
        col += w;
        i += adv;
    }
}

static void row_begin(Out *o, int row) {
    o_printf(o, "\x1b[%d;1H\x1b[K", row);
}

static int light_theme_enabled(void) {
    const char *theme = getenv("KEPLER_TUI_THEME");
    return theme && (!strcmp(theme, "light") || !strcmp(theme, "LIGHT"));
}

static int light_palette_index(int index, int background) {
    if (background) {
        if (index == 235 || index == 237) return 255;
        if (index == 238) return 254;
    } else {
        if (index == 75) return 25;
        if (index == 111) return 31;
        if (index == 147) return 54;
        if (index == 114) return 28;
        if (index == 203) return 160;
        if (index == 245) return 240;
        if (index == 240) return 250;
        if (index == 231) return 16;
    }
    return index;
}

static void theme_sgr(Out *dst, const char *seq, size_t len) {
    int params[64], n = 0, value = 0, have = 0;
    for (size_t i = 2; i + 1 < len; i++) {
        if (seq[i] >= '0' && seq[i] <= '9') {
            value = value * 10 + seq[i] - '0';
            have = 1;
        } else if (seq[i] == ';') {
            if (n >= (int)(sizeof params / sizeof params[0]) - 1) {
                o_add(dst, seq, len);
                return;
            }
            params[n++] = have ? value : 0;
            value = 0;
            have = 0;
        } else {
            o_add(dst, seq, len);
            return;
        }
    }
    if (have || n) params[n++] = have ? value : 0;
    for (int i = 0; i + 2 < n; i++) {
        if ((params[i] == 38 || params[i] == 48) && params[i + 1] == 5) {
            params[i + 2] = light_palette_index(params[i + 2], params[i] == 48);
            i += 2;
        } else if ((params[i] == 38 || params[i] == 48) && params[i + 1] == 2) {
            i += 4;
        }
    }
    o_puts(dst, "\x1b[");
    int first = 1;
    for (int i = 0; i < n; i++) {
        int replacements[7], nr = 1;
        replacements[0] = params[i];
        if (params[i] == 0) {
            replacements[1] = 38; replacements[2] = 5; replacements[3] = 16;
            replacements[4] = 48; replacements[5] = 5;
            replacements[6] = 255;
            nr = 7;
        } else if (params[i] == 39) {
            replacements[0] = 38; replacements[1] = 5; replacements[2] = 16;
            nr = 3;
        } else if (params[i] == 49) {
            replacements[0] = 48; replacements[1] = 5; replacements[2] = 255;
            nr = 3;
        }
        for (int j = 0; j < nr; j++) {
            if (!first) o_puts(dst, ";");
            o_printf(dst, "%d", replacements[j]);
            first = 0;
        }
    }
    o_puts(dst, "m");
}

static void apply_light_theme(const Out *src, Out *dst) {
    o_puts(dst, "\x1b[38;5;16;48;5;255m");
    size_t i = 0;
    while (i < src->n) {
        if (src->p[i] == '\x1b' && i + 2 < src->n && src->p[i + 1] == '[') {
            size_t end = i + 2;
            while (end < src->n && src->p[end] >= 0x20 && src->p[end] <= 0x3F)
                end++;
            if (end < src->n && src->p[end] == 'm') {
                theme_sgr(dst, src->p + i, end - i + 1);
                i = end + 1;
                continue;
            }
        }
        o_add(dst, src->p + i, 1);
        i++;
    }
}

static void compact_label(const char *src, char *dst, size_t cap, int max_cols) {
    size_t len = strlen(src), i = 0, out = 0;
    int cols = 0;
    while (i < len) {
        unsigned cp;
        size_t adv = u8_next(src + i, len - i, &cp);
        if (!adv) break;
        int cw = cp_width(cp);
        if (cols + cw > max_cols) {
            if (cap - out > sizeof "\xe2\x80\xa6") {
                memcpy(dst + out, "\xe2\x80\xa6", sizeof "\xe2\x80\xa6");
                out += sizeof "\xe2\x80\xa6" - 1;
            }
            break;
        }
        if (cap - out <= adv) break;
        memcpy(dst + out, src + i, adv);
        out += adv;
        i += adv;
        cols += cw;
    }
    if (!cap) return;
    if (!out) dst[out++] = '?';
    dst[out < cap ? out : cap - 1] = 0;
}

// ---- layout ---------------------------------------------------------------

typedef struct {
    const char *s;
    size_t n;
    CuiStyle st;
    int first;
    int md_kind;              // Markdown row kind; see draw_vline()
    int blk;                 // source block index, -1 for generated rows
    int kind;                // CUI_CARD line kind (1 top, 2 top cont, 3 body, 4 earlier, 5 foot)
    char *own;               // allocated text freed after render, or NULL
} VLine;

typedef struct {
    VLine *v;
    int n, cap;
} VLines;

static void vl_push(VLines *vl, const char *s, size_t n, CuiStyle st, int first) {
    if (vl->n == vl->cap) {
        int cap = vl->cap ? vl->cap * 2 : 256;
        VLine *p = realloc(vl->v, sizeof *p * (size_t)cap);
        if (!p) return;
        vl->v = p;
        vl->cap = cap;
    }
    vl->v[vl->n].s = s;
    vl->v[vl->n].n = n;
    vl->v[vl->n].st = st;
    vl->v[vl->n].first = first;
    vl->v[vl->n].md_kind = 0;
    vl->v[vl->n].blk = -1;
    vl->v[vl->n].kind = 0;
    vl->v[vl->n].own = NULL;
    vl->n++;
}

static VLine *vl_push2(VLines *vl, const char *s, size_t n, CuiStyle st,
                       int kind, int blk, char *own) {
    if (vl->n == vl->cap) {
        int cap = vl->cap ? vl->cap * 2 : 256;
        VLine *p = realloc(vl->v, sizeof *p * (size_t)cap);
        if (!p) { free(own); return NULL; }
        vl->v = p;
        vl->cap = cap;
    }
    VLine *v = &vl->v[vl->n++];
    v->s = s; v->n = n; v->st = st; v->first = 1;
    v->md_kind = 0;
    v->blk = blk; v->kind = kind; v->own = own;
    return v;
}

static int style_indent(CuiStyle st) {
    if (st == CUI_CARD) return 0;
    return 2;
}

// Blank separators are reserved for the main conversation turns. Notes,
// stats and errors stay attached to the answer they belong to, so several
// status lines do not push the transcript off a small terminal.
static int block_gap(CuiStyle prev, CuiStyle cur) {
    (void)prev;
    return cur == CUI_USER || cur == CUI_ASSIST || cur == CUI_CARD;
}

// Wrap a logical line. Prose prefers word breaks; code preserves leading
// whitespace and wraps at the viewport edge.
static void wrap_md_line(const char *p, size_t len, int tw, VLines *vl,
                         CuiStyle st, int *first, int md_kind, int code) {
    if (tw < 4) tw = 4;
    if (!len) {
        int before = vl->n;
        vl_push(vl, "", 0, st, *first);
        if (vl->n > before) vl->v[vl->n - 1].md_kind = md_kind;
        *first = 0;
        return;
    }
    size_t off = 0;
    while (off < len) {
        size_t i = off, last_space = SIZE_MAX;
        int col = 0;
        while (i < len) {
            unsigned cp;
            size_t adv = u8_next(p + i, len - i, &cp);
            if (!adv) break;
            int cw = cp_width(cp);
            if (col + cw > tw && col > 0) break;
            if (!code && cp == ' ') last_space = i;
            col += cw;
            i += adv;
            if (col >= tw) break;
        }
        size_t end = i;
        if (!code && i < len && last_space != SIZE_MAX && last_space > off)
            end = last_space;
        if (end <= off) end = off + 1;
        int before = vl->n;
        vl_push(vl, p + off, end - off, st, *first);
        if (vl->n > before) vl->v[vl->n - 1].md_kind = md_kind;
        *first = 0;
        off = end;
        if (!code)
            while (off < len && p[off] == ' ') off++;
    }
}

// A fence line starts with at least three backticks after leading
// whitespace. An opening fence may carry an info string (the language); a
// closing fence must be only backticks (plus trailing spaces). An inline
// "```code```" line has a second backtick run and never opens a block.
static int fence_line(const char *p, size_t n, size_t *ticks,
                      const char **info, size_t *info_n) {
    size_t i = 0;
    while (i < n && (p[i] == ' ' || p[i] == '\t')) i++;
    size_t start = i;
    while (i < n && p[i] == '`') i++;
    if (i - start < 3) return 0;
    size_t rest = i;
    while (rest < n && (p[rest] == ' ' || p[rest] == '\t')) rest++;
    *ticks = i - start;
    if (info) *info = p + rest;
    if (info_n) *info_n = n - rest;
    return 1;
}

static int info_has_tick(const char *info, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (info[i] == '`') return 1;
    return 0;
}

// Render the common Markdown constructs without interpreting or modifying the
// stored transcript. This stays safe for streamed, partial responses.
static void wrap_block(const Block *b, int width, VLines *vl) {
    int tw = width - style_indent(b->st);
    if (tw < 4) tw = 4;
    const char *p = b->s;
    const char *end = b->s + b->len;
    int first = 1, in_code = 0;
    size_t open_ticks = 0;

    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
        size_t ticks = 0, info_n = 0;
        const char *info = NULL;
        int is_fence = fence_line(p, ll, &ticks, &info, &info_n);
        int opens = is_fence && !in_code && !info_has_tick(info, info_n);
        int closes = is_fence && in_code && !info_n && ticks >= open_ticks;
        if (b->st == CUI_ASSIST && (opens || closes)) {
            if (opens) {
                const char *label = info_n ? info : "code";
                size_t label_n = info_n ? info_n : 4;
                int before = vl->n;
                vl_push(vl, label, label_n, b->st, first);
                if (vl->n > before) vl->v[vl->n - 1].md_kind = 4;
                first = 0;
                in_code = 1;
                open_ticks = ticks;
            } else {
                int before = vl->n;
                vl_push(vl, "", 0, b->st, first);
                if (vl->n > before) vl->v[vl->n - 1].md_kind = 5;
                first = 0;
                in_code = 0;
                open_ticks = 0;
            }
        } else if (b->st == CUI_ASSIST && in_code) {
            wrap_md_line(p, ll, tw - 2, vl, b->st, &first, 1, 1);
        } else {
            const char *text = p;
            size_t text_n = ll;
            int md_kind = 0;
            if (b->st == CUI_ASSIST) {
                size_t hashes = 0;
                while (hashes < ll && hashes < 6 && p[hashes] == '#') hashes++;
                if (hashes && hashes < ll && p[hashes] == ' ') {
                    text += hashes + 1;
                    text_n -= hashes + 1;
                    md_kind = 2;
                } else if (ll >= 2 && (p[0] == '-' || p[0] == '*' ||
                                       p[0] == '+') && p[1] == ' ') {
                    text += 2;
                    text_n -= 2;
                    md_kind = 3;
                }
            }
            wrap_md_line(text, text_n, tw - (md_kind == 2 || md_kind == 3 ? 2 : 0),
                         vl, b->st, &first, md_kind, 0);
        }
        if (!nl) break;
        p = nl + 1;
    }
}

// Wrap text into CUI_CARD rows; kind_first is used for the first visual
// row, kind_rest for its continuations.
static void wrap_kind(const char *p, size_t len, int tw, VLines *vl,
                      int blk, int kind_first, int kind_rest) {
    if (tw < 4) tw = 4;
    const char *end = p + len;
    int first = 1;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (ll == 0) {
            vl_push2(vl, "", 0, CUI_CARD, first ? kind_first : kind_rest, blk, NULL);
            first = 0;
        } else {
            size_t off = 0;
            while (off < ll) {
                size_t i = off, col = 0, last_space = SIZE_MAX;
                while (i < ll) {
                    unsigned cp;
                    size_t adv = u8_next(p + i, ll - i, &cp);
                    if (!adv) break;
                    int w = cp_width(cp);
                    if (col + (size_t)w > (size_t)tw && col > 0) break;
                    if (cp == ' ') last_space = i;
                    col += (size_t)w;
                    i += adv;
                    if (col >= (size_t)tw) break;
                }
                const char *seg;
                size_t segn;
                if (i < ll && last_space != SIZE_MAX && last_space > off) {
                    seg = p + off;
                    segn = last_space - off;
                    off = last_space;
                    while (off < ll && p[off] == ' ') off++;
                } else {
                    seg = p + off;
                    segn = i > off ? i - off : 1;
                    off += segn;
                }
                vl_push2(vl, seg, segn, CUI_CARD,
                         first ? kind_first : kind_rest, blk, NULL);
                first = 0;
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
}

static void wrap_card(const ChatUI *u, const Block *b, int blk, int width,
                      VLines *vl) {
    int topw = width - 5;
    if (topw < 4) topw = 4;
    const char *head = b->head ? b->head : "";
    wrap_kind(head, strlen(head), topw, vl, blk, 1, 2);

    // Split the output into logical lines and count them; a trailing newline
    // does not create an extra empty row.
    const char *body = b->s ? b->s : "";
    size_t bl = b->len;
    int total = 0;
    {
        size_t i = 0;
        while (i < bl) {
            size_t j = i;
            while (j < bl && body[j] != '\n') j++;
            total++;
            i = j < bl ? j + 1 : bl;
            if (i == bl && j < bl) break;      // trailing newline
        }
    }
    int idx = 0;
    size_t i = 0;
    int bodyw = width - 2;
    if (bodyw < 4) bodyw = 4;
    while (i < bl) {
        size_t j = i;
        while (j < bl && body[j] != '\n') j++;
        if (b->expanded)
            wrap_kind(body + i, j - i, bodyw, vl, blk, 3, 3);
        idx++;
        if (j >= bl) break;
        i = j + 1;
        if (i >= bl) break;
    }
    char foot[160];
    if (u->lang_ru) {
        if (total > 0)
            snprintf(foot, sizeof foot, "%s · %d строк · %s",
                     b->ok ? "✓ готово" : "✗ ошибка", total,
                     b->expanded ? "свернуть" : "показать лог");
        else
            snprintf(foot, sizeof foot, "%s · %s",
                     b->ok ? "✓ готово" : "✗ ошибка",
                     b->expanded ? "свернуть" : "пустой вывод");
    } else if (total > 0) {
        snprintf(foot, sizeof foot, "%s · %d lines · %s",
                 b->ok ? "✓ ok" : "✗ failed", total,
                 b->expanded ? "collapse" : "show log");
    } else {
        snprintf(foot, sizeof foot, "%s · %s",
                 b->ok ? "✓ ok" : "✗ failed",
                 b->expanded ? "collapse" : "no output");
    }
    char *own = strdup(foot);
    int fw = width - 3;
    if (own) {
        int before = vl->n;
        wrap_kind(own, strlen(own), fw < 4 ? 4 : fw, vl, blk, 5, 5);
        if (vl->n > before) vl->v[before].own = own;
        else free(own);
    }
}

static void draw_inline_markdown(Out *o, const char *s, size_t n, int width,
                                 const char *base);

typedef struct {
    size_t start, end, visual;
    int set;
} InputVisualRow;

static void input_row_save(InputVisualRow rows[4], int row, int visible,
                           int count, size_t start, size_t end, size_t visual) {
    if (row < visible || row >= visible + count) return;
    InputVisualRow *out = &rows[row - visible];
    out->start = start;
    out->end = end;
    out->visual = visual;
    out->set = 1;
}

static int code_keyword(const char *s, size_t n) {
    static const char *const words[] = {
        "int", "char", "void", "bool", "return", "if", "else", "for",
        "while", "switch", "case", "break", "continue", "struct", "enum",
        "typedef", "const", "static", "unsigned", "long", "short", "size_t",
        "true", "false", "NULL", "null", "def", "class", "import", "from",
        "async", "await", "let", "var", "function", "public", "private",
    };
    for (size_t i = 0; i < sizeof words / sizeof words[0]; i++)
        if (strlen(words[i]) == n && !memcmp(s, words[i], n)) return 1;
    return 0;
}

static void draw_code_text(Out *o, const char *s, size_t n, int width) {
    size_t i = 0;
    int cols = 0;
    while (i < n && cols < width) {
        size_t end = i;
        const char *color = C_BG2;
        unsigned char ch = (unsigned char)s[i];
        if ((ch == '/' && i + 1 < n && s[i + 1] == '/') || ch == '#') {
            end = n;
            color = C_BG2 C_DIM;
        } else if (ch == '"' || ch == '\'') {
            char quote = (char)ch;
            end = i + 1;
            while (end < n) {
                if (s[end] == '\\' && end + 1 < n) { end += 2; continue; }
                if (s[end++] == quote) break;
            }
            color = C_BG2 C_GREEN;
        } else if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch == '_') {
            end = i + 1;
            while (end < n) {
                unsigned char c = (unsigned char)s[end];
                if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                      (c >= '0' && c <= '9') || c == '_')) break;
                end++;
            }
            if (code_keyword(s + i, end - i)) color = C_BG2 C_ACCENT C_BOLD;
        } else if (ch >= '0' && ch <= '9') {
            end = i + 1;
            while (end < n) {
                unsigned char c = (unsigned char)s[end];
                if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                      (c >= 'A' && c <= 'Z') || c == '.' || c == '_')) break;
                end++;
            }
            color = C_BG2 C_ACC3;
        } else {
            unsigned cp;
            size_t adv = u8_next(s + i, n - i, &cp);
            end = i + (adv ? adv : 1);
        }
        int token_cols = text_cols(s + i, end - i);
        o_puts(o, color);
        o_text(o, s + i, end - i, width - cols);
        o_puts(o, C_RESET C_BG2);
        cols += token_cols;
        i = end;
    }
}

static void draw_vline(Out *o, const VLine *l, int width) {
    if (l->md_kind == 1) {
        int cols = text_cols(l->s, l->n);
        o_puts(o, C_BG2 C_BORDER "  \xe2\x94\x82" C_RESET C_BG2 " ");
        draw_code_text(o, l->s, l->n, width - 4);
        o_puts(o, C_RESET C_BG2);
        o_spaces(o, width - 4 - cols);
        o_puts(o, C_RESET);
        return;
    }
    if (l->md_kind == 4 || l->md_kind == 5) {
        o_puts(o, C_BG2 C_BORDER);
        o_puts(o, l->md_kind == 4 ? "  \xe2\x94\x8c\xe2\x94\x80 " : "  \xe2\x94\x94\xe2\x94\x80 ");
        if (l->md_kind == 4) {
            o_puts(o, C_ACCENT C_BOLD);
            o_text(o, l->s, l->n, width - 5);
        }
        o_puts(o, C_RESET C_BG2);
        int used = l->md_kind == 4 ? 5 + text_cols(l->s, l->n) : 5;
        o_spaces(o, width - used);
        o_puts(o, C_RESET);
        return;
    }
    if (l->md_kind == 6) {
        o_puts(o, C_ACCENT C_BOLD "  \xe2\x97\x87 " C_RESET);
        o_text(o, l->s, l->n, width - 4);
        o_puts(o, C_RESET);
        return;
    }
    if (l->md_kind == 7) {
        o_puts(o, C_GREEN C_BOLD "  \xe2\x97\x86 " C_RESET);
        o_text(o, l->s, l->n, width - 4);
        o_puts(o, C_RESET);
        return;
    }
    if (l->md_kind == 2) {
        o_puts(o, C_ACCENT C_BOLD "  ◆ " C_RESET);
        draw_inline_markdown(o, l->s, l->n, width - 4, C_ACCENT C_BOLD);
        o_puts(o, C_RESET);
        return;
    }
    if (l->md_kind == 3) {
        o_puts(o, "  " C_ACCENT "\xe2\x80\xa2 " C_RESET);
        draw_inline_markdown(o, l->s, l->n, width - 4, "");
        o_puts(o, C_RESET);
        return;
    }
    switch (l->st) {
    case CUI_USER:
        o_puts(o, C_ACCENT "\xe2\x94\x83 " C_RESET);
        break;
    case CUI_ASSIST:
        if (l->first) o_puts(o, C_ACCENT "\xe2\x97\x8f " C_RESET);
        else o_puts(o, "  ");
        break;
    case CUI_THINK:
        if (l->first) o_puts(o, C_DIM "\xc2\xb7 " C_RESET);
        else o_puts(o, "  ");
        break;
    case CUI_TOOL:
        if (l->first) o_puts(o, C_GREEN "\xe2\x8f\xba " C_RESET);
        else o_puts(o, "  ");
        break;
    case CUI_CARD: {
        int pc = 2;
        switch (l->kind) {
        case 1: o_puts(o, C_ACCENT "\xe2\x95\xad\xe2\x94\x80 $" C_RESET " "); pc = 5; break;
        case 2: o_puts(o, C_BORDER "\xe2\x94\x82" C_RESET "    "); pc = 5; break;
        case 3: o_puts(o, C_BORDER "\xe2\x94\x82 " C_RESET); pc = 2; break;
        case 4: o_puts(o, C_BORDER "\xe2\x94\x82 " C_RESET C_DIM); pc = 2; break;
        case 5: o_puts(o, C_BORDER "\xe2\x95\xb0\xe2\x94\x80 " C_RESET); pc = 3; break;
        default: o_puts(o, "  "); break;
        }
        int cols = width - pc;
        if (cols < 1) cols = 1;
        o_text(o, l->s, l->n, cols);
        o_puts(o, C_RESET);
        return;
    }
    case CUI_NOTE:
        o_puts(o, "  ");
        break;
    case CUI_STATS:
        o_puts(o, "  " C_DIM);
        break;
    case CUI_ERROR:
        o_puts(o, "  " C_RED);
        break;
    }
    int cols = width - style_indent(l->st);
    if (cols < 1) cols = 1;
    if (l->st == CUI_ASSIST)
        draw_inline_markdown(o, l->s, l->n, cols, "");
    else
        o_text(o, l->s, l->n, cols);
    o_puts(o, C_RESET);
}

// Plain (uncoloured) text of one rendered transcript line, truncated to the
// transcript width. Used by mouse selection and by highlighted rows.
static int line_prefix(const VLine *l, char *out, size_t cap) {
    const char *p = "  ";
    if (l->md_kind == 1) p = "  \xe2\x94\x82 ";
    else if (l->md_kind == 2) p = "  \xe2\x97\x86 ";
    else if (l->md_kind == 3) p = "  \xe2\x80\xa2 ";
    else if (l->md_kind == 4) p = "  \xe2\x94\x8c\xe2\x94\x80 ";
    else if (l->md_kind == 5) p = "  \xe2\x94\x94\xe2\x94\x80 ";
    else if (l->md_kind == 6) p = "  \xe2\x97\x87 ";
    else if (l->md_kind == 7) p = "  \xe2\x97\x86 ";
    else switch (l->st) {
    case CUI_USER: p = "\xe2\x94\x83 "; break;
    case CUI_ASSIST: p = l->first ? "\xe2\x97\x8f " : "  "; break;
    case CUI_THINK: p = l->first ? "\xc2\xb7 " : "  "; break;
    case CUI_TOOL: p = l->first ? "\xe2\x8f\xba " : "  "; break;
    case CUI_CARD:
        switch (l->kind) {
        case 1: p = "\xe2\x95\xad\xe2\x94\x80 $ "; break;
        case 2: p = "\xe2\x94\x82    "; break;
        case 3: p = "\xe2\x94\x82 "; break;
        case 4: p = "\xe2\x94\x82 "; break;
        case 5: p = "\xe2\x95\xb0\xe2\x94\x80 "; break;
        default: p = "  "; break;
        }
        break;
    default: break;
    }
    snprintf(out, cap, "%s", p);
    int cols = 0;
    for (const unsigned char *q = (const unsigned char *)p; *q;) {
        if (*q < 0x80) { q++; cols++; }
        else if ((*q & 0xE0) == 0xC0) { q += 2; cols++; }
        else if ((*q & 0xF0) == 0xE0) { q += 3; cols++; }
        else if ((*q & 0xF8) == 0xF0) { q += 4; cols += 2; }
        else { q++; cols++; }
    }
    return cols;
}

// Find a closing delimiter after `start`: for ** it is the next "**"; for a
// backtick run it must be a run of exactly the same length (CommonMark), so
// ``a`b`` keeps its inner backtick literal.
static int markdown_has_close(const char *s, size_t n, size_t start,
                              const char *marker, size_t marker_n) {
    if (marker[0] == '`') {
        for (size_t i = start; i < n; ) {
            if (s[i] != '`') { i++; continue; }
            size_t run = 0;
            while (i + run < n && s[i + run] == '`') run++;
            if (run == marker_n) return 1;
            i += run;
        }
        return 0;
    }
    for (size_t i = start; i + marker_n <= n; i++) {
        if (s[i] == '\\') { i++; continue; }
        if (!memcmp(s + i, marker, marker_n)) return 1;
    }
    return 0;
}

static void draw_inline_markdown(Out *o, const char *s, size_t n, int width,
                                 const char *base) {
    size_t i = 0;
    int cols = 0, bold = 0;
    size_t code_run = 0;
    while (i < n && cols < width) {
        int is_star = i + 1 < n && s[i] == '*' && s[i + 1] == '*';
        int is_tick = s[i] == '`';
        // Code spans are literal: only a backtick run of the exact opening
        // length closes one, and markers inside never open bold.
        if (code_run) {
            if (is_tick) {
                size_t run = 0;
                while (i + run < n && s[i + run] == '`') run++;
                if (run == code_run) {
                    code_run = 0;
                    o_puts(o, C_RESET);
                    o_puts(o, base);
                    if (bold) o_puts(o, C_BOLD);
                    i += run;
                    continue;
                }
            }
        } else if (is_star && bold) {
            bold = 0;
            o_puts(o, C_RESET);
            o_puts(o, base);
            i += 2;
            continue;
        } else if (is_star && markdown_has_close(s, n, i + 2, "**", 2)) {
            bold = 1;
            o_puts(o, C_RESET);
            o_puts(o, base);
            o_puts(o, C_BOLD);
            i += 2;
            continue;
        } else if (is_tick) {
            size_t run = 0;
            while (i + run < n && s[i + run] == '`') run++;
            if (markdown_has_close(s, n, i + run, "`", run)) {
                code_run = run;
                o_puts(o, C_BG2 C_ACCENT);
                i += run;
                continue;
            }
        }
        unsigned cp;
        size_t adv = u8_next(s + i, n - i, &cp);
        if (!adv) break;
        int cw = cp_width(cp);
        if (cols + cw > width) break;
        o_add(o, s + i, adv);
        cols += cw;
        i += adv;
    }
    o_puts(o, C_RESET);
}

// Drop the inline Markdown delimiters that draw_inline_markdown hides, so the
// plain text rows (selection, copy, headless tests) match the screen. An
// unterminated or escaped delimiter stays literal, exactly as on screen.
static size_t strip_inline_md(const char *s, size_t n, char *out, size_t cap,
                              int *cols_out, int width) {
    size_t i = 0, o = 0;
    int cols = 0, bold = 0;
    size_t code_run = 0;
    while (i < n && cols < width && o + 8 < cap) {
        int is_star = i + 1 < n && s[i] == '*' && s[i + 1] == '*';
        int is_tick = s[i] == '`';
        if (code_run) {
            if (is_tick) {
                size_t run = 0;
                while (i + run < n && s[i + run] == '`') run++;
                if (run == code_run) {
                    code_run = 0;
                    i += run;
                    continue;
                }
            }
        } else if (is_star && bold) {
            bold = 0;
            i += 2;
            continue;
        } else if (is_star && markdown_has_close(s, n, i + 2, "**", 2)) {
            bold = 1;
            i += 2;
            continue;
        } else if (is_tick) {
            size_t run = 0;
            while (i + run < n && s[i + run] == '`') run++;
            if (markdown_has_close(s, n, i + run, "`", run)) {
                code_run = run;
                i += run;
                continue;
            }
        }
        unsigned cp;
        size_t adv = u8_next(s + i, n - i, &cp);
        if (!adv) break;
        int w = cp_width(cp);
        if (cols + w > width) break;
        if (o + adv + 1 >= cap) break;
        memcpy(out + o, s + i, adv);
        o += adv;
        cols += w;
        i += adv;
    }
    if (cols_out) *cols_out = cols;
    return o;
}

static char *vline_plain(const VLine *l, int width) {
    char *out = malloc(4096);
    if (!out) return NULL;
    size_t n = 0;
    int cols = line_prefix(l, out, 4096);
    n = strlen(out);
    size_t i = 0;
    if (l->st == CUI_ASSIST && (l->md_kind == 0 || l->md_kind == 2 ||
                                l->md_kind == 3)) {
        char *buf = out + n;
        size_t cap = 4096 - n;
        size_t o = strip_inline_md(l->s, l->n, buf, cap, &cols, width);
        n += o;
    } else {
        while (i < l->n && cols < width && n + 8 < 4096) {
            unsigned cp;
            size_t adv = u8_next(l->s + i, l->n - i, &cp);
            if (!adv) break;
            int w = cp_width(cp);
            if (cols + w > width) break;
            if (n + adv + 1 >= 4096) break;
            memcpy(out + n, l->s + i, adv);
            n += adv;
            cols += w;
            i += adv;
        }
    }
    out[n] = 0;
    return out;
}

size_t cui_byte_at_col(const char *s, int col) {
    size_t i = 0;
    int c = 0;
    while (s[i]) {
        unsigned cp;
        size_t adv = u8_next(s + i, strlen(s + i), &cp);
        if (!adv) break;
        int w = cp_width(cp);
        if (c >= col) return i;
        if (c + w > col) return i;
        c += w;
        i += adv;
    }
    return i;
}

size_t cui_byte_after_col(const char *s, int col) {
    size_t i = 0;
    int c = 0;
    while (s[i]) {
        unsigned cp;
        size_t adv = u8_next(s + i, strlen(s + i), &cp);
        if (!adv) break;
        int w = cp_width(cp);
        if (c > col) break;
        c += w;
        i += adv;
    }
    return i;
}

void cui_vis_text_free(ChatUI *u) {
    if (u->vis_text) {
        for (int i = 0; i < u->vis_n; i++) free(u->vis_text[i]);
        free(u->vis_text);
    }
    u->vis_text = NULL;
    u->vis_n = 0;
}

static void sel_range(const ChatUI *u, int row, int *c0, int *c1, int *on) {
    *on = 0;
    if (!u->sel_active || u->vis_n <= 0 || row < 0 || row >= u->vis_n) return;
    int r0 = u->sel_r0, r1 = u->sel_r1, a = u->sel_c0, b = u->sel_c1;
    if (r0 > r1 || (r0 == r1 && a > b)) {
        int t = r0; r0 = r1; r1 = t;
        t = a; a = b; b = t;
    }
    if (row < r0 || row > r1) return;
    int w = u->view_w > 0 ? u->view_w : 1;
    if (r0 == r1) {
        if (a < 0) a = 0;
        if (b >= w) b = w - 1;
        if (a > b) return;
        *c0 = a; *c1 = b; *on = 1;
    } else if (row == r0) {
        if (a < 0) a = 0;
        *c0 = a; *c1 = w - 1; *on = a <= *c1;
    } else if (row == r1) {
        if (b >= w) b = w - 1;
        *c0 = 0; *c1 = b; *on = b >= 0;
    } else {
        *c0 = 0; *c1 = w - 1; *on = 1;
    }
}

// Rewrite one row with the selected display columns in reverse video.
static void draw_sel_row(Out *o, const char *s, int c0, int c1) {
    o_puts(o, C_RESET);
    int col = 0, rev = 0;
    size_t i = 0, len = strlen(s);
    while (i < len) {
        unsigned cp;
        size_t adv = u8_next(s + i, len - i, &cp);
        if (!adv) break;
        int w = cp_width(cp);
        if (col > c1) break;
        if (col >= c0 && col + w - 1 <= c1 && !rev) {
            o_puts(o, C_REV);
            rev = 1;
        } else if (rev && (col < c0 || col > c1)) {
            o_puts(o, C_RESET);
            rev = 0;
        }
        o_add(o, s + i, adv);
        col += w;
        i += adv;
    }
    if (rev) o_puts(o, C_RESET);
    o_puts(o, C_RESET);
}

// ---- start screen ---------------------------------------------------------

static const char *const g_logo[] = {
    "██╗  ██╗ ███████╗ ██████╗  ██╗     ███████╗ ██████╗  ",
    "██║ ██╔╝ ██╔════╝ ██╔══██╗ ██║     ██╔════╝ ██╔══██╗ ",
    "█████╔╝  █████╗   ██████╔╝ ██║     █████╗   ██████╔╝ ",
    "██╔═██╗  ██╔══╝   ██╔═══╝  ██║     ██╔══╝   ██╔══██╗ ",
    "██║  ██╗ ███████╗ ██║      ███████╗ ███████╗ ██║  ██║",
    "╚═╝  ╚═╝ ╚══════╝ ╚═╝      ╚══════╝ ╚══════╝ ╚═╝  ╚═╝",
};
static const char *const g_logo_color[] = {
    C_ACCENT, C_ACCENT, C_ACC2, C_ACC2, C_ACC3, C_ACC3,
};

static void short_ctx(int ctx, char *out, size_t cap) {
    if (ctx >= 1024 && ctx % 1024 == 0) snprintf(out, cap, "%dk", ctx / 1024);
    else if (ctx >= 1000) snprintf(out, cap, "%.1fk", ctx / 1000.0);
    else snprintf(out, cap, "%d", ctx);
}

// Pick a chrome string; the interface has exactly two languages for now.
static const char *L(const ChatUI *u, const char *en, const char *ru) {
    return u->lang_ru ? ru : en;
}

// actual centering needs the terminal width; kept separate for clarity
static void draw_center_row(Out *o, int row, int term_w, const char *s, const char *color) {
    int cols = text_cols(s, strlen(s));
    int x = (term_w - cols) / 2;
    if (x < 0) x = 0;
    o_printf(o, "\x1b[%d;1H\x1b[K", row);
    o_spaces(o, x);
    o_puts(o, color);
    o_text(o, s, strlen(s), term_w - x);
    o_puts(o, C_RESET);
}

// ---- rendering ------------------------------------------------------------

// Right sidebar: conversation title, context usage and MCP server states.
static void draw_sidebar(Out *o, const ChatUI *u, int full_w, int main_w,
                         int side_w, int h) {
    (void)side_w;
    int div = main_w + 1;            // vertical divider column (1-based)
    int x = div + 2;                 // one space after the divider
    int inner = full_w - x + 1;
    if (inner < 4) return;
    for (int r = 1; r <= h; r++) {
        o_printf(o, "\x1b[%d;%dH" C_BORDER "\xe2\x94\x82" C_RESET, r, div);
        o_printf(o, "\x1b[%d;%dH\x1b[K", r, x);
    }
    const char *title = u->title[0] ? u->title
                                    : L(u, "New chat", "Новый чат");
    o_printf(o, "\x1b[1;%dH" C_BOLD C_ACCENT, x);
    o_text(o, title, strlen(title), inner);
    o_puts(o, C_RESET);

    int row = 3;
    if (row + 2 < h) {
        o_printf(o, "\x1b[%d;%dH" C_GRAY, row, x);
        o_puts(o, L(u, "Context", "Контекст"));
        o_puts(o, C_RESET);
        long used = u->ctx_used > 0 ? u->ctx_used : 0;
        char line[96];
        snprintf(line, sizeof line, "%ld %s", used,
                 L(u, "tokens", "токенов"));
        o_printf(o, "\x1b[%d;%dH" C_GRAY "%s" C_RESET, row + 1, x, line);
        int pct = u->ctx > 0 ? (int)(used * 100 / u->ctx) : 0;
        snprintf(line, sizeof line, "%d%% %s", pct, L(u, "used", "занято"));
        o_printf(o, "\x1b[%d;%dH" C_DIM "%s" C_RESET, row + 2, x, line);
    }
    row = 6;
    if (row < h) {
        o_printf(o, "\x1b[%d;%dH" C_BOLD C_ACCENT "\xe2\x96\xbc MCP" C_RESET, row, x);
    }
    row++;
    if (u->nmcp == 0) {
        if (row < h) {
            o_printf(o, "\x1b[%d;%dH" C_DIM "%s" C_RESET, row, x,
                     L(u, "no servers", "нет серверов"));
        }
        return;
    }
    for (int i = 0; i < u->nmcp && row < h; i++, row++) {
        const char *name = u->mcp[i].name ? u->mcp[i].name : "";
        const char *status = u->mcp[i].ok ? L(u, "Connected", "подключён")
                                         : L(u, "Error", "ошибка");
        int sc = text_cols(status, strlen(status));
        int avail = inner - sc - 2;
        if (avail < 4) avail = inner - 2;
        o_printf(o, "\x1b[%d;%dH", row, x);
        o_puts(o, u->mcp[i].ok ? C_GREEN "\xe2\x80\xa2 " C_RESET
                              : C_RED "\xe2\x80\xa2 " C_RESET);
        o_text(o, name, strlen(name), avail);
        int nc = text_cols(name, strlen(name));
        if (nc > avail) nc = avail;
        if (inner - 2 - nc >= sc) {
            int sx = full_w - sc;
            o_printf(o, "\x1b[%d;%dH%s%s%s", row, sx,
                     u->mcp[i].ok ? C_GREEN : C_RED, status, C_RESET);
        }
    }
}

// Wrap the stored transcript for the current viewport and refresh the plain
// text rows used by selection. Returns the flat visual lines (the caller frees
// them) and sets *start_out to the first visible row.
static VLines wrap_transcript_locked(ChatUI *u, int vw, int view_h, int h,
                                     int *start_out) {
    VLines vl = {0};
    for (int i = 0; i < u->nblk; i++) {
        if (i > 0 && block_gap(u->blk[i - 1].st, u->blk[i].st))
            vl_push(&vl, "", 0, CUI_NOTE, 0);
        if (u->blk[i].st == CUI_USER || u->blk[i].st == CUI_ASSIST) {
            const char *role = u->blk[i].st == CUI_USER
                ? L(u, "You", "Вы") : L(u, "Kepler", "Kepler");
            int before = vl.n;
            vl_push(&vl, role, strlen(role), u->blk[i].st, 1);
            if (vl.n > before) {
                vl.v[vl.n - 1].md_kind = u->blk[i].st == CUI_USER ? 6 : 7;
                vl.v[vl.n - 1].blk = i;
            }
        }
        int before = vl.n;
        if (u->blk[i].st == CUI_CARD)
            wrap_card(u, &u->blk[i], i, vw, &vl);
        else
            wrap_block(&u->blk[i], vw, &vl);
        for (int k = before; k < vl.n; k++)
            if (vl.v[k].blk < 0) vl.v[k].blk = i;
    }
    u->total = vl.n;
    int max_scroll = vl.n > view_h ? vl.n - view_h : 0;
    u->max_scroll = max_scroll;
    if (u->scroll < 0) u->scroll = 0;
    if (u->scroll > max_scroll) u->scroll = max_scroll;
    int start = vl.n - view_h - u->scroll;
    if (start < 0) start = 0;
    *start_out = start;

    cui_vis_text_free(u);
    u->view_w = vw;
    u->vis_text = calloc((size_t)view_h, sizeof *u->vis_text);
    if (u->vis_text) {
        u->vis_n = view_h;
        for (int i = 0; i < view_h; i++) {
            int idx = start + i;
            u->vis_text[i] = idx >= 0 && idx < vl.n
                ? vline_plain(&vl.v[idx], vw) : strdup("");
        }
    }

    if (u->row_blk_cap < h) {
        int *p = realloc(u->row_blk, sizeof *p * (size_t)h);
        if (p) { u->row_blk = p; u->row_blk_cap = h; }
    }
    if (u->row_blk)
        for (int r = 0; r < h; r++) u->row_blk[r] = -1;
    for (int i = 0; i < view_h; i++) {
        int idx = start + i;
        if (u->row_blk && idx >= 0 && idx < vl.n)
            u->row_blk[u->view_top + i - 1] = vl.v[idx].blk;
    }
    return vl;
}

// Headless render for tests: wrap the whole transcript at a fixed width
// without a terminal, so the plain rows expose every wrapped line.
static void cui_wrap_headless_locked(ChatUI *u, int vw) {
    VLines vl = {0};
    for (int i = 0; i < u->nblk; i++) {
        if (i > 0 && block_gap(u->blk[i - 1].st, u->blk[i].st))
            vl_push(&vl, "", 0, CUI_NOTE, 0);
        if (u->blk[i].st == CUI_USER || u->blk[i].st == CUI_ASSIST) {
            const char *role = u->blk[i].st == CUI_USER
                ? L(u, "You", "Вы") : L(u, "Kepler", "Kepler");
            int before = vl.n;
            vl_push(&vl, role, strlen(role), u->blk[i].st, 1);
            if (vl.n > before) {
                vl.v[vl.n - 1].md_kind = u->blk[i].st == CUI_USER ? 6 : 7;
                vl.v[vl.n - 1].blk = i;
            }
        }
        int before = vl.n;
        if (u->blk[i].st == CUI_CARD)
            wrap_card(u, &u->blk[i], i, vw, &vl);
        else
            wrap_block(&u->blk[i], vw, &vl);
        for (int k = before; k < vl.n; k++)
            if (vl.v[k].blk < 0) vl.v[k].blk = i;
    }
    u->total = vl.n;
    cui_vis_text_free(u);
    u->view_w = vw;
    u->vis_text = calloc((size_t)vl.n, sizeof *u->vis_text);
    if (u->vis_text) {
        u->vis_n = vl.n;
        for (int i = 0; i < vl.n; i++)
            u->vis_text[i] = vline_plain(&vl.v[i], vw);
    }
    for (int i = 0; i < vl.n; i++) free(vl.v[i].own);
    free(vl.v);
}

int cui_wrap_headless(ChatUI *u) {
    if (!u) return 0;
    kl_mutex_lock(u->mtx);
    cui_wrap_headless_locked(u, 79);
    int n = u->vis_n;
    kl_mutex_unlock(u->mtx);
    return n;
}

const char *cui_visible_row(const ChatUI *u, int row) {
    if (!u || row < 0 || row >= u->vis_n || !u->vis_text || !u->vis_text[row])
        return "";
    return u->vis_text[row];
}

void cui_render_locked(ChatUI *u) {
    if (!u->on || u->quiet || u->suspended) return;
    if (u->headless_render) { cui_wrap_headless_locked(u, 79); return; }
    get_size(u);

    int full_w = u->w, h = u->h;
    int resized = u->prev_w && (u->prev_w != full_w || u->prev_h != h);
    u->prev_w = full_w;
    u->prev_h = h;
    int side_w = 0;
    if (full_w >= 96 && h >= 18) {
        side_w = full_w / 4;
        if (side_w < 28) side_w = 28;
        if (side_w > 38) side_w = 38;
        if (full_w - side_w - 1 < 60) side_w = 0;
    }
    int w = full_w - (side_w ? side_w + 1 : 0);
    int view_top = 2;
    int input_rows = h >= 16 ? 3 : 1;
    int view_h = h - input_rows - 5;
    if (view_h < 1) view_h = 1;
    u->view_top = view_top;
    u->view_h = view_h;

    // Flatten the transcript and clamp the scroll offset. The last column of
    // the transcript viewport is the scrollbar, so text wraps one column
    // narrower.
    int vw = w > 24 ? w - 1 : w;
    int start = 0;
    VLines vl = wrap_transcript_locked(u, vw, view_h, h, &start);

    Out o = {0};
    if (resized) o_puts(&o, "\x1b[2J\x1b[H");
    o_puts(&o, "\x1b[?25l");

    // Title row: a thin tinted strip, name on the left, working directory on
    // the right. Filling first gives the bar a little depth without a border.
    {
        u->tab_new_x0 = u->tab_new_x1 = 0;
        row_begin(&o, 1);
        o_puts(&o, C_BG1);
        o_spaces(&o, w);
        o_printf(&o, "\x1b[1;1H");
        o_puts(&o, "  " C_BOLD C_ACCENT "\xe2\x97\x86 kepler" C_RESET C_BG1
                    C_DIM " chat" C_RESET C_BG1);
        const char *brand = "  \xe2\x97\x86 kepler chat";
        int brand_cols = text_cols(brand, strlen(brand));
        int rc = 0;
        if (u->cwd[0]) {
            int wanted = text_cols(u->cwd, strlen(u->cwd));
            int maxc = w - 50;
            if (maxc < 0) maxc = 0;
            rc = wanted < maxc ? wanted : maxc;
        }
        if (u->tabs[0]) {
            int tc = w - rc - brand_cols - 7;
            if (tc > 0) {
                o_puts(&o, C_BG1 C_ACCENT "  [");
                o_text(&o, u->tabs, strlen(u->tabs), tc);
                int shown = text_cols(u->tabs, strlen(u->tabs));
                if (shown > tc) shown = tc;
                o_puts(&o, "]" C_RESET C_BG1 " " C_ACCENT C_BOLD "+");
                o_puts(&o, C_RESET C_BG1);
                u->tab_new_x0 = u->tab_new_x1 = brand_cols + 6 + shown;
            }
        }
        if (!u->tab_new_x0 && w >= brand_cols + 4) {
            o_puts(&o, C_BG1 " " C_ACCENT C_BOLD "+" C_RESET C_BG1);
            u->tab_new_x0 = u->tab_new_x1 = brand_cols + 2;
        }
        if (u->cwd[0] && rc > 0) {
            int x = w - rc - 1;
            if (rc > 0 && x > 18) {
                o_printf(&o, "\x1b[1;%dH" C_DIM, x + 1);
                o_text(&o, u->cwd, strlen(u->cwd), rc);
                o_puts(&o, C_RESET C_BG1);
            }
        }
        o_puts(&o, C_RESET);
    }

    // Transcript viewport.
    for (int i = 0; i < view_h; i++) {
        int row = view_top + i;
        row_begin(&o, row);
        int idx = start + i;
        int sc0 = 0, sc1 = 0, selected = 0;
        sel_range(u, i, &sc0, &sc1, &selected);
        if (selected && u->vis_text && i < u->vis_n && u->vis_text[i])
            draw_sel_row(&o, u->vis_text[i], sc0, sc1);
        else if (idx >= 0 && idx < vl.n)
            draw_vline(&o, &vl.v[idx], vw);
    }
    if (u->nblk > 0 && w > 24) {
        int scrollable = u->max_scroll > 0;
        int thumb = scrollable
            ? (int)((long)view_h * view_h / (vl.n > 0 ? vl.n : 1))
            : view_h;
        if (thumb < 1) thumb = 1;
        if (thumb > view_h) thumb = view_h;
        int track = view_h - thumb;
        long pos = scrollable && track > 0
            ? (long)track * (u->max_scroll - u->scroll) / u->max_scroll : 0;
        for (int i = 0; i < view_h; i++) {
            o_printf(&o, "\x1b[%d;%dH", view_top + i, w);
            if (scrollable && i >= pos && i < pos + thumb)
                o_puts(&o, C_ACCENT "\xe2\x96\x88" C_RESET);
            else
                o_puts(&o, C_BORDER "\xe2\x94\x82" C_RESET);
        }
    }

    // Start screen: no transcript yet and no palette.
    if (u->nblk == 0 && !u->pal_open) {
        int logo_w = text_cols(g_logo[0], strlen(g_logo[0]));
        int logo_n = (int)(sizeof g_logo / sizeof g_logo[0]);
        int need = logo_n + 5;
        if (w >= logo_w + 2 && view_h >= need) {
            int top = view_top + (view_h - need) / 2;
            for (int i = 0; i < logo_n; i++)
                draw_center_row(&o, top + i, w, g_logo[i], g_logo_color[i]);
            draw_center_row(&o, top + logo_n + 1, w,
                            L(u, "local inference · private by default",
                               "локальный инференс · приватность"), C_DIM);
            char ctx[16], meta[256];
            short_ctx(u->ctx, ctx, sizeof ctx);
            snprintf(meta, sizeof meta, "%s  ·  %s ctx",
                     u->model[0] ? u->model : "model", ctx);
            draw_center_row(&o, top + logo_n + 2, w, meta, C_ACCENT);
            draw_center_row(&o, top + logo_n + 4, w,
                            L(u, "type a message  ·  ctrl+p actions",
                               "введите сообщение  ·  ctrl+p действия"),
                            C_GRAY);
        } else {
            draw_center_row(&o, view_top + view_h / 2, w, "kepler", C_BOLD C_ACCENT);
        }
    }

    // Palette/picker overlay: a small bordered panel docked above the input.
    // Rows carry only short labels; the description of the selected row sits
    // in a dedicated footer line, so the list never becomes a wall of text.
    u->pal_top = 0;
    u->pal_vis = 0;
    u->pal_off = 0;
    if (u->pal_open) {
        int chrome = 4;                 // title, rule, detail, bottom
        int vis = u->npcmd < view_h - chrome ? u->npcmd : view_h - chrome;
        int bare = 0;
        if (vis < 1) { vis = view_h; chrome = 0; bare = 1; }
        int off = 0;
        if (u->npcmd > vis) {
            off = u->pal_sel - vis / 2;
            if (off < 0) off = 0;
            if (off > u->npcmd - vis) off = u->npcmd - vis;
        }
        int top = view_top + view_h - (vis + chrome);
        int item_top = top + (bare ? 0 : 1);
        u->pal_top = item_top;
        u->pal_vis = vis;
        u->pal_off = off;

        int namew = 0;
        for (int i = 0; i < vis; i++) {
            int idx = off + i;
            if (idx >= u->npcmd) break;
            int n = text_cols(u->pcmd[idx].name, strlen(u->pcmd[idx].name));
            if (n > namew) namew = n;
        }
        if (namew > 30) namew = 30;

        if (!bare) {
            row_begin(&o, top);
            o_puts(&o, C_BG2 C_BORDER "\xe2\x95\xad\xe2\x94\x80 " C_RESET C_BG2
                       C_BOLD C_ACCENT);
            const char *title = u->pal_title[0] ? u->pal_title
                                                 : L(u, "Commands", "Команды");
            o_text(&o, title, strlen(title), w - 8);
            int used = 5 + text_cols(title, strlen(title));
            o_puts(&o, C_RESET C_BG2 C_BORDER " ");
            int fill = w - used;
            while (fill-- > 0) o_puts(&o, "\xe2\x94\x80");
            o_puts(&o, "\xe2\x95\xae" C_RESET);
        }

        for (int i = 0; i < vis; i++) {
            int idx = off + i;
            int row = item_top + i;
            row_begin(&o, row);
            o_puts(&o, C_BG2);
            if (!bare) o_puts(&o, C_BORDER "\xe2\x94\x82" C_RESET C_BG2);
            int used = 1 + 2 + namew;
            if (idx < u->npcmd) {
                const CuiCmd *c = &u->pcmd[idx];
                int sel = idx == u->pal_sel;
                o_puts(&o, sel ? C_SEL "\xe2\x96\x8c " : "  ");
                o_text(&o, c->name, strlen(c->name), namew);
                int nc = text_cols(c->name, strlen(c->name));
                o_spaces(&o, namew > nc ? namew - nc : 0);
                if (sel) o_puts(&o, C_RESET C_BG2);
                int room = w - 8 - namew;
                const char *desc = u->lang_ru && c->desc_ru ? c->desc_ru : c->desc;
                if (desc && *desc && room > 6) {
                    int dc = text_cols(desc, strlen(desc));
                    int lim = room - 2;
                    if (dc > lim) dc = lim;
                    o_puts(&o, "  " C_DIM);
                    o_text(&o, desc, strlen(desc), lim);
                    o_puts(&o, C_RESET C_BG2);
                    used += 2 + dc;
                }
            } else {
                o_puts(&o, C_DIM "  ");
                const char *none = L(u, "no matches", "нет совпадений");
                o_puts(&o, none);
                o_puts(&o, C_RESET C_BG2);
                used += 2 + text_cols(none, strlen(none));
            }
            if (bare) {
                o_puts(&o, C_RESET);
            } else {
                int fill = w - used - 1;
                while (fill-- > 0) o_puts(&o, " ");
                o_puts(&o, C_BORDER "\xe2\x94\x82" C_RESET);
            }
        }

        if (!bare) {
            row_begin(&o, top + 1 + vis);
            o_puts(&o, C_BG2 C_BORDER "\xe2\x94\x9c");
            int n = w - 2;
            while (n-- > 0) o_puts(&o, "\xe2\x94\x80");
            o_puts(&o, "\xe2\x94\xa4" C_RESET);

            row_begin(&o, top + 2 + vis);
            o_puts(&o, C_BG2 C_BORDER "\xe2\x94\x82 " C_RESET C_BG2 C_DIM);
            const CuiCmd *selc = u->pal_sel >= 0 && u->pal_sel < u->npcmd
                                 ? &u->pcmd[u->pal_sel] : NULL;
            const char *fallback = selc && u->lang_ru && selc->desc_ru
                                   ? selc->desc_ru : (selc ? selc->desc : NULL);
            const char *det = selc ? (selc->detail && *selc->detail
                                        ? selc->detail
                                        : (fallback ? fallback : "")) : "";
            o_text(&o, det, strlen(det), w - 4);
            int dc = text_cols(det, strlen(det));
            if (dc > w - 4) dc = w - 4;
            int fill = w - 3 - dc;
            while (fill-- > 0) o_puts(&o, " ");
            o_puts(&o, C_RESET C_BG2 C_BORDER "\xe2\x94\x82" C_RESET);

            row_begin(&o, top + 3 + vis);
            o_puts(&o, C_BG2 C_BORDER "\xe2\x95\xb0");
            n = w - 2;
            while (n-- > 0) o_puts(&o, "\xe2\x94\x80");
            o_puts(&o, "\xe2\x95\xaf" C_RESET);
        }
    }

    // Shell panel: a compact overlay docked at the bottom of the transcript.
    // Tabs mirror OpenCode (Subagents / Shell / Terminals); the Shell tab lists
    // command cards, and selecting one expands its output log.
    if (u->panel_map_cap < h) {
        int *p = realloc(u->panel_map, sizeof *p * (size_t)h);
        if (p) { u->panel_map = p; u->panel_map_cap = h; }
    }
    if (u->panel_map)
        for (int r = 0; r < h; r++) u->panel_map[r] = -1;
    u->panel_top = 0;
    u->panel_vis = 0;
    for (int t = 0; t < 3; t++) u->panel_tab_x0[t] = u->panel_tab_x1[t] = 0;
    if (u->panel_open && !u->pal_open) {
        int nc = u->panel_tab == 0 ? u->nsub
               : u->panel_tab == 1 ? u->nshell : 0;
        int maxvis = view_h - 3;
        if (maxvis < 1) maxvis = 1;
        int vis = (u->panel_tab == 0 || u->panel_tab == 1) && nc > 0
                  ? (nc < maxvis ? nc : maxvis) : 1;
        int height = vis + 3;
        if (height > view_h) { height = view_h; vis = height > 3 ? height - 3 : 1; }
        int top = view_top + view_h - height;
        if (top < view_top) top = view_top;
        u->panel_top = top;
        u->panel_vis = vis;

        // Tab strip.
        row_begin(&o, top);
        const char *tabs[3] = {
            L(u, "Subagents", "Субагенты"),
            "Shell",
            L(u, "Terminals", "Терминалы"),
        };
        int col = 2;
        for (int t = 0; t < 3; t++) {
            int tw = text_cols(tabs[t], strlen(tabs[t]));
            o_printf(&o, "\x1b[%d;%dH", top, col);
            o_puts(&o, t == u->panel_tab ? C_ACCENT C_BOLD : C_DIM);
            o_text(&o, tabs[t], strlen(tabs[t]), tw);
            o_puts(&o, C_RESET);
            u->panel_tab_x0[t] = col;
            u->panel_tab_x1[t] = col + tw - 1;
            col += tw + 2;
        }
        if (w > col + 6)
            o_printf(&o, "\x1b[%d;%dH" C_DIM "esc" C_RESET, top, w - 3);
        row_begin(&o, top + 1);
        o_puts(&o, C_BORDER);
        for (int k = 0; k < w; k++) o_puts(&o, "\xe2\x94\x80");
        o_puts(&o, C_RESET);

        int sel = u->panel_sel;
        if (u->panel_tab == 0 && nc > 0) {
            if (sel < 0 || sel >= nc) sel = nc - 1;
            u->panel_sel = sel;
            int off = sel >= vis ? sel - vis + 1 : 0;
            for (int i = 0; i < vis; i++) {
                int idx = off + i;
                if (idx >= nc) break;
                int row = top + 2 + i;
                if (u->panel_map && row >= 1 && row <= h)
                    u->panel_map[row - 1] = idx;
                row_begin(&o, row);
                if (idx == sel) {
                    o_puts(&o, C_SEL);
                    o_spaces(&o, w);
                    o_printf(&o, "\x1b[%d;1H" C_SEL, row);
                    o_puts(&o, "\xe2\x96\xb6 ");
                } else {
                    o_puts(&o, "  ");
                }
                const CuiSubagent *s = &u->sub[idx];
                int st = s->status;
                const char *glyph = "\xe2\x97\x8f";
                const char *gc = C_ACCENT;
                if (st == CUI_SUB_DONE) {
                    glyph = "\xe2\x9c\x93";
                    gc = C_GREEN;
                } else if (st == CUI_SUB_FAILED) {
                    glyph = "\xe2\x9c\x97";
                    gc = C_RED;
                } else if (st == CUI_SUB_CANCELLED ||
                           st == CUI_SUB_STOPPING) {
                    glyph = "\xe2\x8a\x98";
                    gc = C_DIM;
                }
                char tag[32];
                double sec = ((st == CUI_SUB_RUNNING ||
                               st == CUI_SUB_STOPPING ? kllm_now_ms()
                                                      : s->t1) - s->t0) / 1000.0;
                if (sec < 0) sec = 0;
                if (st == CUI_SUB_DONE)
                    snprintf(tag, sizeof tag, "done %.1fs", sec);
                else if (st == CUI_SUB_FAILED)
                    snprintf(tag, sizeof tag, "failed %.1fs", sec);
                else if (st == CUI_SUB_CANCELLED)
                    snprintf(tag, sizeof tag, "cancelled");
                else if (st == CUI_SUB_STOPPING)
                    snprintf(tag, sizeof tag, "stopping...");
                else
                    snprintf(tag, sizeof tag, "%.1fs", sec);
                int tc = text_cols(tag, strlen(tag));
                int avail = w - 6 - tc;
                if (avail < 4) avail = 4;
                o_puts(&o, idx == sel ? "\x1b[38;5;231m" : gc);
                o_puts(&o, glyph);
                o_puts(&o, " ");
                o_puts(&o, "\x1b[38;5;231m");
                if (idx == sel) o_puts(&o, C_BOLD);
                const char *lbl = s->label ? s->label : "subagent";
                o_text(&o, lbl, strlen(lbl), avail);
                if (w > tc + 4) {
                    o_printf(&o, "\x1b[%d;%dH" C_DIM, row, w - tc);
                    o_puts(&o, tag);
                }
                o_puts(&o, C_RESET);
            }
        } else if (u->panel_tab == 1 && nc > 0) {
            if (sel < 0 || sel >= nc) sel = nc - 1;
            u->panel_sel = sel;
            int off = sel >= vis ? sel - vis + 1 : 0;
            for (int i = 0; i < vis; i++) {
                int idx = off + i;
                if (idx >= nc) break;
                int row = top + 2 + i;
                row_begin(&o, row);
                if (idx == sel) {
                    o_puts(&o, C_SEL);
                    o_spaces(&o, w);
                    o_printf(&o, "\x1b[%d;1H" C_SEL, row);
                    o_puts(&o, "\xe2\x96\xb6 ");
                } else {
                    o_puts(&o, "  ");
                }
                int avail = w - 10;
                if (avail < 4) avail = 4;
                o_puts(&o, idx == sel ? "\x1b[38;5;231m" : C_ACCENT);
                o_puts(&o, "\xe2\x97\x8f ");
                o_puts(&o, "\x1b[38;5;231m");
                o_puts(&o, C_BOLD);
                const char *cmd = u->shell[idx].cmd ? u->shell[idx].cmd : "";
                o_text(&o, cmd, strlen(cmd), avail);
                char el[32];
                double sec = (kllm_now_ms() - u->shell[idx].t0) / 1000.0;
                snprintf(el, sizeof el, "%.1fs", sec < 0 ? 0 : sec);
                int ec = text_cols(el, strlen(el));
                if (w > ec + 4) {
                    o_printf(&o, "\x1b[%d;%dH" C_DIM, row, w - ec);
                    o_puts(&o, el);
                }
                o_puts(&o, C_RESET);
            }
        } else {
            row_begin(&o, top + 2);
            o_puts(&o, C_DIM "  ");
            const char *msg;
            if (u->panel_tab == 0)
                msg = L(u, "No subagents yet", "Субагентов пока нет");
            else if (u->panel_tab == 2)
                msg = L(u, "No terminals yet", "Терминалов пока нет");
            else
                msg = L(u, "No active shell commands", "Нет активных команд");
            o_text(&o, msg, strlen(msg), w - 4);
            o_puts(&o, C_RESET);
        }
        row_begin(&o, top + height - 1);
        o_puts(&o, C_DIM);
        const char *ph = u->panel_tab == 0
            ? L(u, "  up/down select  enter open  ctrl+d stop  tab tabs  ctrl+b close",
                "  \xe2\x86\x91\xe2\x86\x93 выбор  enter открыть  ctrl+d стоп  tab вкладки  ctrl+b закрыть")
            : L(u, "  up/down select  enter expand  tab tabs  ctrl+b close",
                 "  \xe2\x86\x91\xe2\x86\x93 выбор  enter раскрыть  tab вкладки  ctrl+b закрыть");
        o_text(&o, ph, strlen(ph), w - 2);
        o_puts(&o, C_RESET);
    }

    // The composer grows to three visual rows on normal terminals and remains
    // compact on short screens.
    int row_prompt_top = h - input_rows - 3;
    int row_in = row_prompt_top + 1, row_build = h - 2, row_hint = h - 1, row_bar = h;
    const char *composer_label = L(u, "Message", "Сообщение");

    row_begin(&o, row_prompt_top);
    o_puts(&o, C_BG2 C_BORDER "\xe2\x95\xad\xe2\x94\x80" C_RESET C_BG2
               C_DIM " ");
    o_text(&o, composer_label, strlen(composer_label), w);
    o_puts(&o, " " C_RESET C_BG2 C_BORDER);
    int prompt_label = 4 + text_cols(composer_label, strlen(composer_label));
    int prompt_fill = w - prompt_label - 1;
    while (prompt_fill-- > 0) o_puts(&o, "\xe2\x94\x80");
    o_puts(&o, "\xe2\x95\xae" C_RESET);

    u->in_x0 = 4;
    u->in_y0 = row_in;
    u->in_rows = input_rows;
    int avail = w - 5;
    if (avail < 4) avail = 4;
    u->in_avail = avail;

    int cursor_row = 0, cursor_col = 0, logical_row = 0, col = 0;
    size_t i = 0;
    while (i <= u->inlen) {
        unsigned cp = 0;
        size_t adv = i < u->inlen ? u8_next(u->in + i, u->inlen - i, &cp) : 0;
        if (adv && cp != '\n' && col > 0 && col + cp_width(cp) > avail) {
            logical_row++;
            col = 0;
        }
        if (i == u->inpos) {
            cursor_row = logical_row;
            cursor_col = col;
        }
        if (!adv) break;
        if (cp == '\n') {
            logical_row++;
            col = 0;
        } else {
            col += cp_width(cp);
        }
        i += adv;
    }

    int visible_row = cursor_row - input_rows + 1;
    if (visible_row < 0) visible_row = 0;
    InputVisualRow input_visual[4] = {{0}};
    int line_no = 0, line_col = 0;
    size_t line_start = 0, line_visual = 0, visual_col = 0;
    i = 0;
    while (i < u->inlen) {
        unsigned cp;
        size_t adv = u8_next(u->in + i, u->inlen - i, &cp);
        if (!adv) break;
        if (cp != '\n' && line_col > 0 && line_col + cp_width(cp) > avail) {
            input_row_save(input_visual, line_no, visible_row, input_rows,
                           line_start, i, line_visual);
            line_no++;
            line_start = i;
            line_visual = visual_col;
            line_col = 0;
        }
        if (cp == '\n') {
            input_row_save(input_visual, line_no, visible_row, input_rows,
                           line_start, i, line_visual);
            line_no++;
            visual_col++;
            line_start = i + adv;
            line_visual = visual_col;
            line_col = 0;
        } else {
            line_col += cp_width(cp);
            visual_col += (size_t)cp_width(cp);
        }
        i += adv;
    }
    input_row_save(input_visual, line_no, visible_row, input_rows,
                   line_start, u->inlen, line_visual);
    u->in_start = input_visual[0].visual;
    for (int r = 0; r < input_rows; r++) {
        int row = row_in + r;
        InputVisualRow *line = &input_visual[r];
        u->in_row_start[r] = line->set ? line->visual : visual_col;
        row_begin(&o, row);
        o_puts(&o, C_BG2);
        o_spaces(&o, w);
        o_printf(&o, "\x1b[%d;1H" C_BG2 C_BORDER "\xe2\x94\x82" C_RESET C_BG2, row);
        o_printf(&o, "\x1b[%d;2H", row);
        if (line_no == 0 && r == 0 && u->inlen == 0) {
            o_puts(&o, " " C_ACCENT "\xe2\x9d\xaf " C_RESET C_BG2);
            const char *ph = L(u, "Ask anything…  \"/help for commands\"",
                                   "Спросите что угодно…  \"/help — команды\"");
            o_puts(&o, C_DIM);
            o_text(&o, ph, strlen(ph), avail);
            o_puts(&o, C_RESET C_BG2);
        } else {
            o_puts(&o, r == 0 && visible_row == 0
                       ? " " C_ACCENT "\xe2\x9d\xaf " C_RESET C_BG2 : "   ");
            if (line->set) {
                o_text(&o, u->in + line->start, line->end - line->start, avail);
                int text_width = text_cols(u->in + line->start,
                                           line->end - line->start);
                o_spaces(&o, avail - text_width);
            } else {
                o_spaces(&o, avail);
            }
        }
        o_printf(&o, "\x1b[%d;%dH" C_BG2 C_BORDER "\xe2\x94\x82" C_RESET, row, w);
    }
    u->cur_row = row_in + cursor_row - visible_row;
    u->cur_col = u->in_x0 + cursor_col + 1;
    if (u->cur_col >= w) u->cur_col = w - 1;

    // Keep model identity and live context compact beside the composer.
    row_begin(&o, row_build);
    o_puts(&o, C_BG2 C_BORDER "\xe2\x95\xb0");
    for (int i = 0; i < w - 2; i++) o_puts(&o, "\xe2\x94\x80");
    o_puts(&o, "\xe2\x95\xaf" C_RESET);
    {
        char left[96], right[320] = "", model[64];
        int pct = u->ctx > 0 ? (int)((long)u->ctx_used * 100 / u->ctx) : 0;
        compact_label(u->model[0] ? u->model : "model", model, sizeof model, 28);
        snprintf(left, sizeof left, "%s", model);
        if (u->ask[0]) {
            snprintf(right, sizeof right, "%s", u->ask);
        } else if (u->busy) {
            static const char *const fr[] = {
                "\xe2\xa0\x8b", "\xe2\xa0\x99", "\xe2\xa0\xb9", "\xe2\xa0\xb8",
                "\xe2\xa0\xbc", "\xe2\xa0\xb4", "\xe2\xa0\xa6", "\xe2\xa0\xa7",
                "\xe2\xa0\x87", "\xe2\xa0\x8f"
            };
            double el = (kllm_now_ms() - u->busy_t0) / 1000.0;
            const char *sp = fr[(int)(el * 12) % 10];
            if (u->gen > 0)
                snprintf(right, sizeof right, "%s %.1f t/s", sp, u->tps);
            else
                snprintf(right, sizeof right, "%s %s", sp,
                         u->busy_text[0] ? u->busy_text
                                         : L(u, "thinking…", "думаю…"));
        } else if (u->ctx > 0 && u->ctx_used > 0) {
            snprintf(right, sizeof right, "%d%% ctx", pct);
        }
        int rx = 0;
        if (right[0]) {
            int rc = text_cols(right, strlen(right));
            rx = w - rc - 2;
            if (rx < 14) { right[0] = 0; rx = 0; }
        }
        int lavail = (rx > 0 ? rx - 4 : w - 4);
        if (lavail < 0) lavail = 0;
        o_printf(&o, "\x1b[%d;3H" C_BG2 C_DIM, row_build);
        o_text(&o, left, strlen(left), lavail);
        o_puts(&o, C_RESET C_BG2);
        if (right[0]) {
            o_printf(&o, "\x1b[%d;%dH", row_build, rx + 1);
            o_puts(&o, C_BG2);
            o_puts(&o, u->ask[0] ? C_ACCENT : C_DIM);
            o_text(&o, right, strlen(right), w - rx - 1);
            o_puts(&o, C_RESET C_BG2);
        }
    }

    // Keep controls discoverable without leaving a permanent keymap in view.
    u->jump_x0 = u->jump_x1 = 0;
    row_begin(&o, row_hint);
    if (u->scroll > 0) {
        o_puts(&o, C_DIM "  ↑ ");
        o_printf(&o, L(u, "%d lines", "%d строк"), (int)u->scroll);
        o_puts(&o, C_RESET);
    }
    {
        if (u->scroll > 0) {
            const char *jl = L(u, "Jump to latest ↓", "К последним ↓");
            int jc = text_cols(jl, strlen(jl));
            int jx = w - jc - 2;
            if (jx > 12) {
                o_printf(&o, "\x1b[%d;%dH" C_ACCENT C_BOLD, row_hint, jx + 1);
                o_text(&o, jl, strlen(jl), jc);
                o_puts(&o, C_RESET);
                u->jump_x0 = jx + 1;
                u->jump_x1 = jx + jc;
            }
        } else {
            const char *hint = u->pal_open
                ? L(u, "↑↓ move   enter select   esc close",
                        "↑↓ выбор   enter выбрать   esc закрыть")
                : u->hint[0] ? u->hint
                : L(u, "ctrl+p actions",
                        "ctrl+p действия");
            int hc = text_cols(hint, strlen(hint));
            int x = w - hc - 1;
            if (x < 1) x = 1;
            o_printf(&o, "\x1b[%d;%dH" C_DIM, row_hint, x + 1);
            o_text(&o, hint, strlen(hint), w - x);
            o_puts(&o, C_RESET);
        }
    }

    // Bottom bar: stable navigation at the left, live activity at the right.
    row_begin(&o, row_bar);
    o_puts(&o, C_BG1);
    o_spaces(&o, w);
    o_printf(&o, "\x1b[%d;1H", row_bar);
    {
        const char *slabel = L(u, "settings", "настройки");
        o_puts(&o, "  " C_ACCENT "⊙ " C_BG1 C_BOLD);
        o_puts(&o, slabel);
        o_puts(&o, C_RESET C_BG1);
        u->set_x0 = 3;
        u->set_x1 = 4 + text_cols(slabel, strlen(slabel));
    }
    if (u->set_x1 > w) u->set_x1 = w;
    u->shell_x0 = u->shell_x1 = 0;
    {
        char badge[80] = "", mid[80] = "";
        int ncards = u->nshell;
        int bc = 0;
        if (u->update[0]) {
            snprintf(badge, sizeof badge, "\xe2\x86\x91 %s", u->update);
            bc = text_cols(badge, strlen(badge));
        }
        if (ncards > 0)
            snprintf(mid, sizeof mid, L(u, "\xe2\x97\x8f %d running",
                                             "\xe2\x97\x8f %d выполняется"),
                     ncards);
        int mc = text_cols(mid, strlen(mid));
        u->upd_x0 = u->upd_x1 = 0;
        int mx = w - bc - mc - 4;
        if (mx > 18) {
            o_printf(&o, "\x1b[%d;%dH" C_ACCENT, row_bar, mx + 1);
            o_puts(&o, mid);
            o_puts(&o, C_RESET C_BG1);
            if (ncards > 0) {
                u->shell_x0 = mx + 1;
                u->shell_x1 = mx + mc;
            }
        }
        if (bc && w - bc > 12) {
            int ux = w - bc - 2;
            o_printf(&o, "\x1b[%d;%dH" C_BOLD C_GREEN "%s" C_RESET C_BG1,
                     row_bar, ux + 1, badge);
            u->upd_x0 = ux + 1;
            u->upd_x1 = ux + bc;
        }
    }
    o_puts(&o, C_RESET);

    if (side_w > 0) draw_sidebar(&o, u, full_w, w, side_w, h);

    u->show_cursor = !u->busy && !u->ask[0];
    if (u->show_cursor) {
        int col = u->cur_col;
        if (col < 1) col = 1;
        if (col > w) col = w;
        o_printf(&o, "\x1b[%d;%dH\x1b[?25h", u->cur_row, col);
    }

    if (o.n) {
        Out themed = {0};
        const Out *frame = &o;
        if (light_theme_enabled()) {
            apply_light_theme(&o, &themed);
            if (themed.p) frame = &themed;
        }
        int handled = u->ot && cui_ot_present(u->ot, frame->p ? frame->p : "",
                                              frame->n, full_w, h);
        if (!handled) kl_stdout_write(frame->p ? frame->p : "", frame->n);
        free(themed.p);
    }
    free(o.p);
    for (int i = 0; i < vl.n; i++) free(vl.v[i].own);
    free(vl.v);
}

void cui_render(ChatUI *u) {
    if (!u || !u->on) return;
    kl_mutex_lock(u->mtx);
    cui_render_locked(u);
    kl_mutex_unlock(u->mtx);
}

