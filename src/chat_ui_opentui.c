// chat_ui_opentui.c — optional OpenTUI render backend for the full-screen UI.
//
// The existing renderer still lays out and styles every cell of a frame and
// produces the same ANSI stream as before. This backend parses that stream into
// styled rows, turns each row into a text node of an OpenTUI scene, and lets
// OpenTUI paint and diff the frame for the terminal (remote renderer, no
// terminal setup). OpenTUI's C ABI is loaded at runtime with dlopen/LoadLibrary
// and matched against the vendored header revision; when the library is absent
// or any call fails, the caller writes the raw ANSI frame as before.
#define _DEFAULT_SOURCE
#include "chat_ui_opentui.h"
#include "kl_platform.h"
#include "../third_party/opentui/opentui.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- ANSI frame parser ----------------------------------------------------

typedef struct {
    uint8_t fg_kind;          // 0 default, 1 indexed, 2 RGB
    uint8_t bg_kind;
    uint8_t fg[3];            // [0] = index for kind 1, else R,G,B
    uint8_t bg[3];
    uint8_t attrs;            // OT_ATTR_* bits
} PStyle;

typedef struct {
    char b[16];               // UTF-8 bytes of the glyph plus combining marks
    uint8_t len;
    uint8_t width;            // 1 or 2 for a glyph cell
    uint8_t cont;             // 1 = second cell of a wide glyph (emit nothing)
    PStyle st;
} PCell;

static size_t utf8_next(const unsigned char *p, size_t n, unsigned *cp) {
    if (n == 0) { *cp = 0; return 0; }
    if (p[0] < 0x80) { *cp = p[0]; return 1; }
    if ((p[0] & 0xE0) == 0xC0 && n >= 2 && (p[1] & 0xC0) == 0x80) {
        unsigned v = ((unsigned)(p[0] & 0x1F) << 6) | (p[1] & 0x3F);
        if (v >= 0x80) { *cp = v; return 2; }
    } else if ((p[0] & 0xF0) == 0xE0 && n >= 3 &&
               (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
        unsigned v = ((unsigned)(p[0] & 0x0F) << 12) |
                     ((unsigned)(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
        if (v >= 0x800 && !(v >= 0xD800 && v <= 0xDFFF)) { *cp = v; return 3; }
    } else if ((p[0] & 0xF8) == 0xF0 && n >= 4 &&
               (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 &&
               (p[3] & 0xC0) == 0x80) {
        unsigned v = ((unsigned)(p[0] & 0x07) << 18) |
                     ((unsigned)(p[1] & 0x3F) << 12) |
                     ((unsigned)(p[2] & 0x3F) << 6) | (p[3] & 0x3F);
        if (v >= 0x10000 && v <= 0x10FFFF) { *cp = v; return 4; }
    }
    return 0;
}

// Same display width table as chat_ui_render.c so wrapped rows keep their
// column geometry after the round trip through the frame parser.
static int cp_width(unsigned cp) {
    if (cp == 0) return 0;
    if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) return 0;
    if (cp >= 0x300 && cp <= 0x36F) return 0;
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

static void cell_blank(PCell *c) {
    memset(c, 0, sizeof *c);
}

// Restore a single cell to an empty default-styled cell.
static void cell_reset(PCell *row, int cols, int x) {
    if (x >= 0 && x < cols) cell_blank(&row[x]);
}

static void row_put(PCell *row, int cols, int col, const char *bytes, int n,
                    int width, PStyle st) {
    if (col < 0 || col >= cols) return;
    // Drop the orphaned half of a wide glyph we are overwriting.
    if (row[col].cont) cell_reset(row, cols, col - 1);
    else if (row[col].width == 2) cell_reset(row, cols, col + 1);
    if (width == 2) {
        if (col + 1 >= cols) return;
        if (row[col + 1].cont) cell_reset(row, cols, col + 1);
        else if (row[col + 1].width == 2) cell_reset(row, cols, col + 2);
    }
    PCell *c = &row[col];
    memset(c, 0, sizeof *c);
    if (n > (int)sizeof c->b) n = (int)sizeof c->b;
    memcpy(c->b, bytes, (size_t)n);
    c->len = (uint8_t)n;
    c->width = (uint8_t)width;
    c->st = st;
    if (width == 2) {
        PCell *n2 = &row[col + 1];
        memset(n2, 0, sizeof *n2);
        n2->cont = 1;
        n2->width = 0;
        n2->st = st;
    }
}

// Attach a combining mark to the base glyph just before the cursor.
static void row_combine(PCell *row, int cols, int col, const char *bytes, int n) {
    int x = col - 1;
    while (x >= 0 && row[x].cont) x--;
    if (x < 0 || x >= cols) return;
    PCell *c = &row[x];
    if (c->len == 0 || (int)c->len + n > (int)sizeof c->b) return;
    memcpy(c->b + c->len, bytes, (size_t)n);
    c->len = (uint8_t)(c->len + n);
}

static int csi_params(const char *par, int *vals, int maxn) {
    int n = 0;
    const char *p = par;
    if (!*p) return 0;
    while (n < maxn) {
        int any = 0;
        long v = 0;
        while (*p >= '0' && *p <= '9') {
            any = 1;
            v = v * 10 + (*p - '0');
            if (v > 1000000) v = 1000000;
            p++;
        }
        vals[n++] = any ? (int)v : 0;
        if (*p != ';') break;
        p++;
    }
    return n;
}

static void sgr_apply(PStyle *st, const int *vals, int n) {
    for (int i = 0; i < n; i++) {
        int p = vals[i];
        if (p == 38 || p == 48) {
            uint8_t *kind = p == 38 ? &st->fg_kind : &st->bg_kind;
            uint8_t *c = p == 38 ? st->fg : st->bg;
            if (i + 1 < n && vals[i + 1] == 5 && i + 2 < n) {
                *kind = 1;
                c[0] = (uint8_t)(vals[i + 2] & 0xFF);
                c[1] = c[2] = 0;
                i += 2;
            } else if (i + 1 < n && vals[i + 1] == 2 && i + 4 < n) {
                *kind = 2;
                c[0] = (uint8_t)(vals[i + 2] & 0xFF);
                c[1] = (uint8_t)(vals[i + 3] & 0xFF);
                c[2] = (uint8_t)(vals[i + 4] & 0xFF);
                i += 4;
            } else {
                i = n;
            }
        } else if (p == 0) {
            memset(st, 0, sizeof *st);
        } else if (p == 1) st->attrs |= 1;
        else if (p == 2) st->attrs |= 2;
        else if (p == 3) st->attrs |= 4;
        else if (p == 4) st->attrs |= 8;
        else if (p == 5 || p == 6) st->attrs |= 16;
        else if (p == 7) st->attrs |= 32;
        else if (p == 8) st->attrs |= 64;
        else if (p == 9) st->attrs |= 128;
        else if (p == 21 || p == 22) st->attrs &= (uint8_t)~(1u | 2u);
        else if (p == 23) st->attrs &= (uint8_t)~4u;
        else if (p == 24) st->attrs &= (uint8_t)~8u;
        else if (p == 25) st->attrs &= (uint8_t)~16u;
        else if (p == 27) st->attrs &= (uint8_t)~32u;
        else if (p == 28) st->attrs &= (uint8_t)~64u;
        else if (p == 29) st->attrs &= (uint8_t)~128u;
        else if (p >= 30 && p <= 37) {
            st->fg_kind = 1;
            st->fg[0] = (uint8_t)(p - 30);
            st->fg[1] = st->fg[2] = 0;
        } else if (p == 39) {
            st->fg_kind = 0;
            st->fg[0] = st->fg[1] = st->fg[2] = 0;
        } else if (p >= 40 && p <= 47) {
            st->bg_kind = 1;
            st->bg[0] = (uint8_t)(p - 40);
            st->bg[1] = st->bg[2] = 0;
        } else if (p == 49) {
            st->bg_kind = 0;
            st->bg[0] = st->bg[1] = st->bg[2] = 0;
        } else if (p >= 90 && p <= 97) {
            st->fg_kind = 1;
            st->fg[0] = (uint8_t)(p - 90 + 8);
            st->fg[1] = st->fg[2] = 0;
        } else if (p >= 100 && p <= 107) {
            st->bg_kind = 1;
            st->bg[0] = (uint8_t)(p - 100 + 8);
            st->bg[1] = st->bg[2] = 0;
        }
    }
}

static void grid_clear_all(PCell *cells, int cols, int rows) {
    memset(cells, 0, sizeof *cells * (size_t)cols * (size_t)rows);
}

// Fill [c0, c1) of one row with empty default cells.
static void row_clear(PCell *row, int cols, int c0, int c1) {
    if (c0 < 0) c0 = 0;
    if (c1 > cols) c1 = cols;
    if (c0 < c1) memset(&row[c0], 0, sizeof *row * (size_t)(c1 - c0));
}

static void parse_csi(PCell *cells, int cols, int rows, int *prow, int *pcol,
                      int *pshow, PStyle *st, int priv, char fin,
                      const char *par) {
    int vals[32];
    int nv = csi_params(par, vals, (int)(sizeof vals / sizeof vals[0]));
    int row = *prow, col = *pcol;

    if (fin == 'H' || fin == 'f') {
        int r = nv >= 1 && vals[0] ? vals[0] : 1;
        int c = nv >= 2 && vals[1] ? vals[1] : 1;
        row = r - 1;
        col = c - 1;
        if (row < 0) row = 0;
        if (row >= rows) row = rows - 1;
        if (col < 0) col = 0;
        if (col >= cols) col = cols - 1;
    } else if (fin == 'm') {
        if (nv == 0) { int zero = 0; sgr_apply(st, &zero, 1); }
        else sgr_apply(st, vals, nv);
    } else if (fin == 'J') {
        int mode = nv >= 1 ? vals[0] : 0;
        if (mode == 2 || mode == 3) {
            grid_clear_all(cells, cols, rows);
        } else if (mode == 0) {
            row_clear(cells + (size_t)row * cols, cols, col, cols);
            for (int r = row + 1; r < rows; r++)
                row_clear(cells + (size_t)r * cols, cols, 0, cols);
        } else if (mode == 1) {
            for (int r = 0; r < row; r++)
                row_clear(cells + (size_t)r * cols, cols, 0, cols);
            row_clear(cells + (size_t)row * cols, cols, 0, col + 1);
        }
    } else if (fin == 'K') {
        int mode = nv >= 1 ? vals[0] : 0;
        PCell *rw = cells + (size_t)row * cols;
        if (mode == 0) row_clear(rw, cols, col, cols);
        else if (mode == 1) row_clear(rw, cols, 0, col + 1);
        else if (mode == 2) row_clear(rw, cols, 0, cols);
    } else if ((fin == 'h' || fin == 'l') && priv) {
        for (int i = 0; i < nv; i++)
            if (vals[i] == 25) *pshow = fin == 'h';
    }
    *prow = row;
    *pcol = col;
}

static int run_style_eq(const CuiOtRun *r, const PStyle *st) {
    return r->fg_kind == st->fg_kind && r->bg_kind == st->bg_kind &&
           r->attrs == st->attrs &&
           !memcmp(r->fg, st->fg, sizeof r->fg) &&
           !memcmp(r->bg, st->bg, sizeof r->bg);
}

static int run_add(CuiOtRow *row, const char *bytes, size_t len, const PStyle *st) {
    if (len == 0) return 0;
    CuiOtRun *last = row->n ? &row->runs[row->n - 1] : NULL;
    if (last && run_style_eq(last, st)) {
        char *p = realloc(last->text, last->len + len + 1);
        if (!p) return -1;
        last->text = p;
        memcpy(p + last->len, bytes, len);
        last->len += len;
        p[last->len] = 0;
        return 0;
    }
    if (row->n == row->cap) {
        size_t cap = row->cap ? row->cap * 2 : 8;
        CuiOtRun *p = realloc(row->runs, cap * sizeof *p);
        if (!p) return -1;
        row->runs = p;
        row->cap = cap;
    }
    char *text = malloc(len + 1);
    if (!text) return -1;
    memcpy(text, bytes, len);
    text[len] = 0;
    CuiOtRun *r = &row->runs[row->n++];
    memset(r, 0, sizeof *r);
    r->text = text;
    r->len = len;
    r->fg_kind = st->fg_kind;
    r->bg_kind = st->bg_kind;
    memcpy(r->fg, st->fg, sizeof r->fg);
    memcpy(r->bg, st->bg, sizeof r->bg);
    r->attrs = st->attrs;
    return 0;
}

int cui_ot_parse_frame(const char *ansi, size_t len, int cols, int rows,
                       CuiOtRow *out_rows, int *out_show_cursor,
                       int *out_cur_row, int *out_cur_col) {
    if ((!ansi && len) || !out_rows || !out_show_cursor || !out_cur_row ||
        !out_cur_col || cols <= 0 || rows <= 0 || cols > 2000 || rows > 2000 ||
        (uint64_t)cols * (uint64_t)rows > (4u << 20))
        return -1;
    PCell *cells = calloc((size_t)cols * (size_t)rows, sizeof *cells);
    if (!cells) return -1;

    int row = 0, col = 0, show = 0;
    PStyle st;
    memset(&st, 0, sizeof st);

    size_t i = 0;
    while (i < len) {
        unsigned char ch = (unsigned char)ansi[i];
        if (ch == 0x1b) {
            if (i + 1 >= len) break;
            unsigned char nxt = (unsigned char)ansi[i + 1];
            if (nxt == '[') {
                size_t j = i + 2;
                char par[64];
                size_t np = 0;
                int priv = 0;
                while (j < len) {
                    unsigned char c = (unsigned char)ansi[j];
                    if (c >= '0' && c <= '9') {
                        if (np + 1 < sizeof par) par[np++] = (char)c;
                    } else if (c == ';' || c == ':') {
                        if (np + 1 < sizeof par) par[np++] = (c == ';') ? ';' : ';';
                    } else if (c == '?' || c == '<' || c == '=' || c == '>') {
                        if (c == '?') priv = 1;
                    } else {
                        break;
                    }
                    j++;
                }
                par[np] = 0;
                while (j < len && (unsigned char)ansi[j] >= 0x20 &&
                       (unsigned char)ansi[j] <= 0x2F) j++;
                if (j >= len) break;
                char fin = ansi[j++];
                parse_csi(cells, cols, rows, &row, &col, &show, &st, priv, fin, par);
                i = j;
            } else if (nxt == ']') {
                size_t j = i + 2;
                while (j < len) {
                    if ((unsigned char)ansi[j] == 7) { j++; break; }
                    if ((unsigned char)ansi[j] == 0x1b && j + 1 < len &&
                        ansi[j + 1] == '\\') { j += 2; break; }
                    j++;
                }
                i = j;
            } else {
                i += 2;
            }
        } else if (ch == '\r') {
            col = 0;
            i++;
        } else if (ch == '\n') {
            if (row + 1 < rows) row++;
            i++;
        } else if (ch == '\b') {
            if (col > 0) col--;
            i++;
        } else if (ch == '\t') {
            int n = (col / 8 + 1) * 8;
            col = n < cols ? n : cols;
            i++;
        } else if (ch < 0x20 || ch == 0x7F) {
            i++;
        } else {
            unsigned cp = 0xFFFD;
            size_t adv = utf8_next((const unsigned char *)ansi + i, len - i, &cp);
            const char *bytes = ansi + i;
            int nb = (int)adv;
            if (!adv) {
                bytes = "\xef\xbf\xbd";
                nb = 3;
                adv = 1;
                cp = 0xFFFD;
            }
            int w = cp_width(cp);
            PCell *rw = cells + (size_t)row * cols;
            if (w == 0) {
                if (cp >= 0x80) row_combine(rw, cols, col, bytes, nb);
            } else {
                row_put(rw, cols, col, bytes, nb, w, st);
                if (col + w <= cols) col += w;
                else col = cols;
            }
            i += adv;
        }
    }

    int rc = 0;
    for (int r = 0; r < rows && rc == 0; r++) {
        PCell *rw = cells + (size_t)r * cols;
        for (int c = 0; c < cols; c++) {
            if (rw[c].cont) continue;
            const char *text = rw[c].len ? rw[c].b : " ";
            size_t tl = rw[c].len ? rw[c].len : 1;
            if (run_add(&out_rows[r], text, tl, &rw[c].st) != 0) { rc = -1; break; }
        }
    }
    free(cells);
    if (rc != 0) {
        cui_ot_rows_free(out_rows, rows);
        return -1;
    }
    *out_show_cursor = show;
    if (row < 0) row = 0;
    if (row >= rows) row = rows - 1;
    if (col < 0) col = 0;
    if (col >= cols) col = cols - 1;
    *out_cur_row = row + 1;
    *out_cur_col = col + 1;
    return 0;
}

void cui_ot_rows_free(CuiOtRow *rows, int n) {
    if (!rows) return;
    for (int r = 0; r < n; r++) {
        for (size_t i = 0; i < rows[r].n; i++) free(rows[r].runs[i].text);
        free(rows[r].runs);
    }
    memset(rows, 0, sizeof *rows * (size_t)n);
}

// ---- OpenTUI input bridge -------------------------------------------------

#include <stdarg.h>

static int enc_put(uint8_t *out, size_t cap, size_t *n, const void *p, size_t len) {
    if (!len) return 0;
    if (*n > cap || len > cap - *n) return -1;
    memcpy(out + *n, p, len);
    *n += len;
    return 0;
}

static int enc_putf(uint8_t *out, size_t cap, size_t *n, const char *fmt, ...) {
    char buf[96];
    va_list ap;
    va_start(ap, fmt);
    int len = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (len < 0 || (size_t)len >= sizeof buf) return -1;
    return enc_put(out, cap, n, buf, (size_t)len);
}

static int enc_cp(uint8_t *out, size_t cap, size_t *n, uint32_t cp) {
    uint8_t b[4];
    size_t len;
    if (cp < 0x80) {
        b[0] = (uint8_t)cp;
        len = 1;
    } else if (cp < 0x800) {
        b[0] = (uint8_t)(0xC0 | (cp >> 6));
        b[1] = (uint8_t)(0x80 | (cp & 0x3F));
        len = 2;
    } else if (cp < 0x10000) {
        if (cp >= 0xD800 && cp <= 0xDFFF) return -1;
        b[0] = (uint8_t)(0xE0 | (cp >> 12));
        b[1] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
        b[2] = (uint8_t)(0x80 | (cp & 0x3F));
        len = 3;
    } else if (cp <= 0x10FFFF) {
        b[0] = (uint8_t)(0xF0 | (cp >> 18));
        b[1] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
        b[2] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
        b[3] = (uint8_t)(0x80 | (cp & 0x3F));
        len = 4;
    } else {
        return -1;
    }
    return enc_put(out, cap, n, b, len);
}

static int ev_span(const uint8_t *payload, size_t payload_len, uint32_t off,
                   uint32_t len, const uint8_t **p) {
    if ((uint64_t)off > payload_len ||
        (uint64_t)len > payload_len - (uint64_t)off)
        return 0;
    *p = len ? payload + off : NULL;
    return 1;
}

static int enc_csi(uint8_t *out, size_t cap, size_t *n, int tilde,
                   char final, unsigned modbits) {
    if (tilde > 0) {
        if (modbits)
            return enc_putf(out, cap, n, "\x1b[%d;%u~", tilde, modbits + 1);
        return enc_putf(out, cap, n, "\x1b[%d~", tilde);
    }
    if (modbits)
        return enc_putf(out, cap, n, "\x1b[1;%u%c", modbits + 1, final);
    return enc_putf(out, cap, n, "\x1b[%c", final);
}

static int ctrl_byte(uint32_t code) {
    if (code >= 'a' && code <= 'z') return (int)(code - 'a' + 1);
    if (code >= 'A' && code <= 'Z') return (int)(code - 'A' + 1);
    switch (code) {
    case ' ':
    case '@':
    case '2': return 0;
    case '[': return 27;
    case '\\': return 28;
    case ']': return 29;
    case '^':
    case '6': return 30;
    case '_':
    case '-': return 31;
    case '?': return 127;
    default: return -1;
    }
}

static int enc_key(const struct ot_input_event *ev, const uint8_t *payload,
                   size_t plen, uint8_t *out, size_t cap) {
    size_t n = 0;
    uint8_t mods = ev->modifiers;
    uint32_t code = ev->code;
    unsigned modbits = 0;
    if (mods & OT_INPUT_MOD_SHIFT) modbits |= 1;
    if (mods & OT_INPUT_MOD_ALT) modbits |= 2;
    if (mods & OT_INPUT_MOD_CTRL) modbits |= 4;

    if (ev->action != OT_INPUT_KEY_PRESS && ev->action != OT_INPUT_KEY_REPEAT)
        return 0;

    const uint8_t *text = NULL, *raw = NULL;
    if (!ev_span(payload, plen, ev->text_offset, ev->text_len, &text) ||
        !ev_span(payload, plen, ev->raw_offset, ev->raw_len, &raw))
        return -1;
    uint32_t tl = ev->text_len, rl = ev->raw_len;

    if (code == OT_INPUT_KEY_ENTER || code == OT_INPUT_KEY_KP_ENTER) {
        if (mods & OT_INPUT_MOD_ALT) {
            if (enc_put(out, cap, &n, "\x1b", 1) != 0 ||
                enc_put(out, cap, &n, "\r", 1) != 0)
                return -1;
            return (int)n;
        }
        if (mods & (OT_INPUT_MOD_SHIFT | OT_INPUT_MOD_CTRL))
            return enc_put(out, cap, &n, "\n", 1) == 0 ? (int)n : -1;
        if (raw && rl == 1 && raw[0] == '\n')
            return enc_put(out, cap, &n, "\n", 1) == 0 ? (int)n : -1;
        return enc_put(out, cap, &n, "\r", 1) == 0 ? (int)n : -1;
    }
    if (code == OT_INPUT_KEY_TAB) {
        if (mods & OT_INPUT_MOD_SHIFT) {
            if (enc_put(out, cap, &n, "\x1b[Z", 3) != 0) return -1;
            return (int)n;
        }
        return enc_put(out, cap, &n, "\t", 1) == 0 ? (int)n : -1;
    }
    if (code == OT_INPUT_KEY_BACKSPACE || code == 0x08) {
        uint8_t b = (mods & OT_INPUT_MOD_CTRL) ? 0x08 : 0x7f;
        if (mods & OT_INPUT_MOD_ALT) {
            if (enc_put(out, cap, &n, "\x1b", 1) != 0) return -1;
        }
        return enc_put(out, cap, &n, &b, 1) == 0 ? (int)n : -1;
    }
    if (code == OT_INPUT_KEY_ESCAPE) {
        return enc_put(out, cap, &n, "\x1b", 1) == 0 ? (int)n : -1;
    }

    // Navigation keys: plain arrows/Home/End use their xterm finals, paging
    // and editing keys use CSI <n> ~. Modifiers stay in the legacy format.
    switch (code) {
    case OT_INPUT_KEY_UP: case OT_INPUT_KEY_KP_UP:
        return enc_csi(out, cap, &n, 0, 'A', modbits) == 0 ? (int)n : -1;
    case OT_INPUT_KEY_DOWN: case OT_INPUT_KEY_KP_DOWN:
        return enc_csi(out, cap, &n, 0, 'B', modbits) == 0 ? (int)n : -1;
    case OT_INPUT_KEY_RIGHT: case OT_INPUT_KEY_KP_RIGHT:
        return enc_csi(out, cap, &n, 0, 'C', modbits) == 0 ? (int)n : -1;
    case OT_INPUT_KEY_LEFT: case OT_INPUT_KEY_KP_LEFT:
        return enc_csi(out, cap, &n, 0, 'D', modbits) == 0 ? (int)n : -1;
    case OT_INPUT_KEY_HOME: case OT_INPUT_KEY_KP_HOME:
        return enc_csi(out, cap, &n, 0, 'H', modbits) == 0 ? (int)n : -1;
    case OT_INPUT_KEY_END: case OT_INPUT_KEY_KP_END:
        return enc_csi(out, cap, &n, 0, 'F', modbits) == 0 ? (int)n : -1;
    case OT_INPUT_KEY_PAGE_UP: case OT_INPUT_KEY_KP_PAGE_UP:
        return enc_csi(out, cap, &n, 5, 0, modbits) == 0 ? (int)n : -1;
    case OT_INPUT_KEY_PAGE_DOWN: case OT_INPUT_KEY_KP_PAGE_DOWN:
        return enc_csi(out, cap, &n, 6, 0, modbits) == 0 ? (int)n : -1;
    case OT_INPUT_KEY_INSERT: case OT_INPUT_KEY_KP_INSERT:
        return enc_csi(out, cap, &n, 2, 0, modbits) == 0 ? (int)n : -1;
    case OT_INPUT_KEY_DELETE: case OT_INPUT_KEY_KP_DELETE:
        return enc_csi(out, cap, &n, 3, 0, modbits) == 0 ? (int)n : -1;
    default: break;
    }
    if (code >= OT_INPUT_KEY_F1 && code < OT_INPUT_KEY_F1 + 4) {
        static const char finals[] = "PQRS";
        char f = finals[code - OT_INPUT_KEY_F1];
        if (modbits) {
            if (enc_putf(out, cap, &n, "\x1b[1;%u%c", modbits + 1, f) != 0)
                return -1;
        } else if (enc_putf(out, cap, &n, "\x1bO%c", f) != 0) {
            return -1;
        }
        return (int)n;
    }
    if (code >= OT_INPUT_KEY_F1 + 4 && code < OT_INPUT_KEY_F1 + 12) {
        static const int tilde[] = { 15, 17, 18, 19, 20, 21, 23, 24 };
        if (enc_csi(out, cap, &n, tilde[code - (OT_INPUT_KEY_F1 + 4)], 0,
                    modbits) != 0)
            return -1;
        return (int)n;
    }
    if (code >= OT_INPUT_KEY_KP_0 && code <= OT_INPUT_KEY_KP_9) {
        uint8_t d = (uint8_t)('0' + (code - OT_INPUT_KEY_KP_0));
        return enc_put(out, cap, &n, &d, 1) == 0 ? (int)n : -1;
    }
    switch (code) {
    case OT_INPUT_KEY_KP_DIVIDE: {
        uint8_t c = '/';
        return enc_put(out, cap, &n, &c, 1) == 0 ? (int)n : -1;
    }
    case OT_INPUT_KEY_KP_MULTIPLY: {
        uint8_t c = '*';
        return enc_put(out, cap, &n, &c, 1) == 0 ? (int)n : -1;
    }
    case OT_INPUT_KEY_KP_SUBTRACT: {
        uint8_t c = '-';
        return enc_put(out, cap, &n, &c, 1) == 0 ? (int)n : -1;
    }
    case OT_INPUT_KEY_KP_ADD: {
        uint8_t c = '+';
        return enc_put(out, cap, &n, &c, 1) == 0 ? (int)n : -1;
    }
    case OT_INPUT_KEY_KP_DECIMAL: {
        uint8_t c = '.';
        return enc_put(out, cap, &n, &c, 1) == 0 ? (int)n : -1;
    }
    case OT_INPUT_KEY_KP_EQUAL: {
        uint8_t c = '=';
        return enc_put(out, cap, &n, &c, 1) == 0 ? (int)n : -1;
    }
    case OT_INPUT_KEY_KP_SEPARATOR: {
        uint8_t c = ',';
        return enc_put(out, cap, &n, &c, 1) == 0 ? (int)n : -1;
    }
    default: break;
    }

    if (mods & OT_INPUT_MOD_CTRL) {
        int cb = ctrl_byte(code);
        if (cb < 0) return 0;
        uint8_t b = (uint8_t)cb;
        if (mods & OT_INPUT_MOD_ALT) {
            if (enc_put(out, cap, &n, "\x1b", 1) != 0) return -1;
        }
        return enc_put(out, cap, &n, &b, 1) == 0 ? (int)n : -1;
    }
    if (modbits & 2) {                     // Alt + printable key
        uint8_t tmp[8];
        size_t tn = 0;
        if (tl) {
            if (enc_put(tmp, sizeof tmp, &tn, text, tl) != 0) return 0;
        } else if (code >= 0x20 &&
                   (code < 0xE000 || (ev->flags & OT_INPUT_KEY_TYPED))) {
            if (enc_cp(tmp, sizeof tmp, &tn, code) != 0) return 0;
        } else {
            return 0;
        }
        if (enc_put(out, cap, &n, "\x1b", 1) != 0 ||
            enc_put(out, cap, &n, tmp, tn) != 0)
            return -1;
        return (int)n;
    }
    if (mods & (OT_INPUT_MOD_SUPER | OT_INPUT_MOD_HYPER | OT_INPUT_MOD_META))
        return 0;
    if (tl) return enc_put(out, cap, &n, text, tl) == 0 ? (int)n : -1;
    if (code >= 0x20 && (code < 0xE000 || (ev->flags & OT_INPUT_KEY_TYPED)))
        return enc_cp(out, cap, &n, code) == 0 ? (int)n : -1;
    return 0;
}

static int enc_mouse(const struct ot_input_event *ev, uint8_t *out, size_t cap) {
    unsigned modbits = 0;
    if (ev->modifiers & OT_INPUT_MOD_SHIFT) modbits |= 4;
    if (ev->modifiers & OT_INPUT_MOD_ALT) modbits |= 8;
    if (ev->modifiers & OT_INPUT_MOD_CTRL) modbits |= 16;
    uint32_t code = ev->code;
    int b, release = 0;
    switch (ev->action) {
    case OT_INPUT_MOUSE_SCROLL:
        b = 64 + (code <= 3 ? (int)code : 0);
        break;
    case OT_INPUT_MOUSE_DOWN:
        b = code <= 2 ? (int)code : (code >= 8 && code <= 11 ? (int)code : 0);
        break;
    case OT_INPUT_MOUSE_UP:
        b = code <= 2 ? (int)code : (code >= 8 && code <= 11 ? (int)code : 0);
        release = 1;
        break;
    case OT_INPUT_MOUSE_DRAG:
    case OT_INPUT_MOUSE_MOVE:
        b = 32 | (code <= 2 ? (int)code : 3);
        break;
    default:
        return 0;
    }
    b |= (int)modbits;
    int x = (int)ev->x + 1, y = (int)ev->y + 1;
    char buf[80];
    int len = snprintf(buf, sizeof buf, "\x1b[<%d;%d;%d%c", b, x, y,
                       release ? 'm' : 'M');
    if (len < 0 || (size_t)len >= sizeof buf) return -1;
    size_t n = 0;
    if (enc_put(out, cap, &n, buf, (size_t)len) != 0) return -1;
    return (int)n;
}

int cui_ot_input_encode(const struct ot_input_event *ev, const uint8_t *payload,
                        size_t payload_len, uint8_t *out, size_t cap) {
    if (!ev || (!out && cap)) return -1;
    size_t n = 0;
    switch (ev->kind) {
    case OT_INPUT_KEY:
        return enc_key(ev, payload, payload_len, out, cap);
    case OT_INPUT_MOUSE:
        return enc_mouse(ev, out, cap);
    case OT_INPUT_PASTE: {
        const uint8_t *text = NULL;
        if (!ev_span(payload, payload_len, ev->text_offset, ev->text_len, &text))
            return -1;
        if (ev->flags & OT_INPUT_PASTE_START) {
            if (enc_put(out, cap, &n, "\x1b[200~", 6) != 0) return -1;
        }
        if (ev->text_len) {
            if (enc_put(out, cap, &n, text, ev->text_len) != 0) return -1;
        }
        if (ev->flags & OT_INPUT_PASTE_END) {
            if (enc_put(out, cap, &n, "\x1b[201~", 6) != 0) return -1;
        }
        return (int)n;
    }
    case OT_INPUT_FOCUS:
    case OT_INPUT_REPLY:
    default:
        return 0;
    }
}

// ---- OpenTUI backend ------------------------------------------------------

typedef ot_status (*ot_context_create_fn)(const ot_context_options *, ot_context **);
typedef ot_status (*ot_context_destroy_fn)(ot_context *);
typedef ot_status (*ot_scene_create_node_fn)(ot_context *, const ot_handle *, uint32_t,
                                             uint32_t, ot_handle *);
typedef ot_status (*ot_scene_move_node_fn)(ot_context *, const ot_handle *,
                                           const ot_handle *, uint32_t);
typedef ot_status (*ot_scene_set_style_fn)(ot_context *, const ot_handle *, uint32_t,
                                           uint32_t, uint32_t, uint32_t, float, uint32_t);
typedef ot_status (*ot_scene_set_text_fn)(ot_context *, const ot_handle *,
                                          const uint8_t *, uint32_t);
typedef ot_status (*ot_scene_set_styled_text_fn)(ot_context *, const ot_handle *,
                                                 const uint8_t *, uint32_t,
                                                 const ot_styled_text_chunk *, uint32_t,
                                                 const uint8_t *, uint32_t);
typedef ot_status (*ot_scene_set_text_options_fn)(ot_context *, const ot_handle *,
                                                  const ot_scene_text_options *);
typedef ot_status (*ot_scene_paint_fn)(ot_context *, const ot_handle *,
                                       const uint16_t[4], uint32_t, uint32_t,
                                       ot_scene_frame_request *);
typedef ot_status (*ot_scene_frame_commit_fn)(ot_context *, const ot_handle *,
                                              const ot_scene_frame_request *,
                                              uint32_t, uint32_t *);
typedef ot_status (*ot_session_create_fn)(ot_context *, const ot_session_options *,
                                          ot_handle *);
typedef ot_status (*ot_session_attach_renderer_fn)(ot_context *, const ot_handle *,
                                                   const ot_session_renderer_options *);
typedef ot_status (*ot_session_resize_renderer_fn)(ot_context *, const ot_handle *,
                                                   uint32_t, uint32_t);
typedef ot_status (*ot_session_read_output_fn)(ot_context *, const ot_handle *,
                                               uint8_t *, uint32_t, ot_output_ticket *);
typedef ot_status (*ot_session_complete_output_fn)(ot_context *, const ot_handle *,
                                                   const ot_output_ticket *, uint32_t);
typedef ot_status (*ot_session_input_feed_fn)(ot_context *, const ot_handle *,
                                              const uint8_t *, uint32_t, uint64_t,
                                              ot_input_event *, uint32_t, uint8_t *,
                                              uint32_t, ot_input_drain *);
typedef ot_status (*ot_session_close_fn)(ot_context *, const ot_handle *);
typedef ot_status (*ot_session_cancel_fn)(ot_context *, const ot_handle *);
typedef ot_status (*ot_session_destroy_fn)(ot_context *, const ot_handle *);
typedef uint32_t (*ot_context_abi_version_fn)(void);

struct CuiOt {
    void *lib;
    ot_context_abi_version_fn abi_version;
    ot_context_create_fn context_create;
    ot_context_destroy_fn context_destroy;
    ot_scene_create_node_fn scene_create_node;
    ot_scene_move_node_fn scene_move_node;
    ot_scene_set_style_fn scene_set_style;
    ot_scene_set_text_fn scene_set_text;
    ot_scene_set_styled_text_fn scene_set_styled_text;
    ot_scene_set_text_options_fn scene_set_text_options;
    ot_scene_paint_fn scene_paint;
    ot_scene_frame_commit_fn scene_frame_commit;
    ot_session_create_fn session_create;
    ot_session_attach_renderer_fn session_attach_renderer;
    ot_session_resize_renderer_fn session_resize_renderer;
    ot_session_read_output_fn session_read_output;
    ot_session_complete_output_fn session_complete_output;
    ot_session_input_feed_fn session_input_feed;   // optional: input bridge
    ot_session_close_fn session_close;
    ot_session_destroy_fn session_destroy;
    ot_session_cancel_fn session_cancel;   // optional

    ot_context *ctx;
    ot_handle session, root;
    ot_handle *nodes;
    uint32_t nrows, cols;
    int have_session;
    int first_frame;
    int failed;
    int warned;

    char *textbuf;
    size_t textcap;
    ot_styled_text_chunk *chunks;
    size_t chunkcap;

    // Legacy terminal bytes translated from OpenTUI input events.
    uint8_t *inbuf;
    size_t inlen, incap;
    uint64_t in_deadline_ns;
};

static int ci_equal(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

static void ot_warn(const char *msg) {
    fprintf(stderr, "kepler: OpenTUI: %s\n", msg);
}

static void lib_name(char *out, size_t cap) {
#if defined(_WIN32)
    snprintf(out, cap, "opentui%s", kl_dl_suffix());
#else
    snprintf(out, cap, "libopentui%s", kl_dl_suffix());
#endif
}

static int path_is_dir(const char *path) {
    return path && *path && kl_file_directory(path) > 0;
}

static int join_lib(char *out, size_t cap, const char *dir) {
    char name[64];
    lib_name(name, sizeof name);
    size_t dl = strlen(dir);
    if (dl && (dir[dl - 1] == '/' || dir[dl - 1] == '\\'))
        return snprintf(out, cap, "%s%s", dir, name) < (int)cap ? 0 : -1;
    return snprintf(out, cap, "%s/%s", dir, name) < (int)cap ? 0 : -1;
}

#define LOAD_SYM(field, symbol)                                               \
    do {                                                                      \
        b->field = (void *)kl_dl_sym(b->lib, symbol);                         \
        if (!b->field) {                                                      \
            snprintf(err, errcap, "missing symbol %s", symbol);               \
            return -1;                                                        \
        }                                                                     \
    } while (0)

static int ot_load_symbols(CuiOt *b, char *err, size_t errcap) {
    LOAD_SYM(abi_version, "ot_context_abi_version");
    LOAD_SYM(context_create, "ot_context_create");
    LOAD_SYM(context_destroy, "ot_context_destroy");
    LOAD_SYM(scene_create_node, "ot_scene_create_node");
    LOAD_SYM(scene_move_node, "ot_scene_move_node");
    LOAD_SYM(scene_set_style, "ot_scene_set_style");
    LOAD_SYM(scene_set_text, "ot_scene_set_text");
    LOAD_SYM(scene_set_styled_text, "ot_scene_set_styled_text");
    LOAD_SYM(scene_set_text_options, "ot_scene_set_text_options");
    LOAD_SYM(scene_paint, "ot_scene_paint");
    LOAD_SYM(scene_frame_commit, "ot_scene_frame_commit");
    LOAD_SYM(session_create, "ot_session_create");
    LOAD_SYM(session_attach_renderer, "ot_session_attach_renderer");
    LOAD_SYM(session_resize_renderer, "ot_session_resize_renderer");
    LOAD_SYM(session_read_output, "ot_session_read_output");
    LOAD_SYM(session_complete_output, "ot_session_complete_output");
    LOAD_SYM(session_close, "ot_session_close");
    LOAD_SYM(session_destroy, "ot_session_destroy");
    // Cancel is used only to recover a stuck teardown; older builds may lack it.
    b->session_cancel = (void *)kl_dl_sym(b->lib, "ot_session_cancel");
    // Input parsing is optional so the render path also works with libraries
    // built without it; the caller then keeps its own byte parser.
    b->session_input_feed = (void *)kl_dl_sym(b->lib, "ot_session_input_feed");
    return 0;
}

#undef LOAD_SYM

static void default_color_fg(uint16_t out[4]) {
    out[0] = 255;
    out[1] = (uint16_t)(255 | (OT_COLOR_DEFAULT << OT_COLOR_META_SHIFT));
    out[2] = 255;
    out[3] = 255;
}

static void default_color_bg(uint16_t out[4]) {
    out[0] = 0;
    out[1] = (uint16_t)(OT_COLOR_DEFAULT << OT_COLOR_META_SHIFT);
    out[2] = 0;
    out[3] = 255;
}

static void xterm_rgb(unsigned slot, uint8_t out[3]) {
    static const uint32_t ansi[16] = {
        OT_COLOR_ANSI_0,  OT_COLOR_ANSI_1,  OT_COLOR_ANSI_2,  OT_COLOR_ANSI_3,
        OT_COLOR_ANSI_4,  OT_COLOR_ANSI_5,  OT_COLOR_ANSI_6,  OT_COLOR_ANSI_7,
        OT_COLOR_ANSI_8,  OT_COLOR_ANSI_9,  OT_COLOR_ANSI_10, OT_COLOR_ANSI_11,
        OT_COLOR_ANSI_12, OT_COLOR_ANSI_13, OT_COLOR_ANSI_14, OT_COLOR_ANSI_15,
    };
    if (slot < 16) {
        uint32_t v = ansi[slot];
        out[0] = (uint8_t)(v >> 16);
        out[1] = (uint8_t)(v >> 8);
        out[2] = (uint8_t)v;
    } else if (slot < 232) {
        unsigned n = slot - 16;
        unsigned r = n / 36, g = (n / 6) % 6, b = n % 6;
        out[0] = (uint8_t)(r ? OT_COLOR_CUBE_BASE + OT_COLOR_CUBE_STEP * r : 0);
        out[1] = (uint8_t)(g ? OT_COLOR_CUBE_BASE + OT_COLOR_CUBE_STEP * g : 0);
        out[2] = (uint8_t)(b ? OT_COLOR_CUBE_BASE + OT_COLOR_CUBE_STEP * b : 0);
    } else {
        uint8_t v = (uint8_t)(OT_COLOR_GRAY_BASE + OT_COLOR_GRAY_STEP * (slot - 232));
        out[0] = out[1] = out[2] = v;
    }
}

static void encode_color(uint16_t out[4], uint8_t kind, const uint8_t c[3]) {
    memset(out, 0, 4 * sizeof *out);
    out[3] = 255;
    if (kind == 1) {
        unsigned slot = c[0];
        uint8_t rgb[3];
        xterm_rgb(slot, rgb);
        out[0] = (uint16_t)(rgb[0] | (slot << OT_COLOR_META_SHIFT));
        out[1] = (uint16_t)(rgb[1] | (OT_COLOR_INDEXED << OT_COLOR_META_SHIFT));
        out[2] = rgb[2];
    } else if (kind == 2) {
        out[0] = c[0];
        out[1] = c[1];
        out[2] = c[2];
    }
}

static void ot_free_session(CuiOt *b) {
    if (!b || !b->ctx || !b->have_session) return;
    (void)b->session_close(b->ctx, &b->session);
    ot_status st = b->session_destroy(b->ctx, &b->session);
    if (st != OT_OK && b->session_cancel) {
        (void)b->session_cancel(b->ctx, &b->session);
        (void)b->session_destroy(b->ctx, &b->session);
    }
    free(b->nodes);
    b->nodes = NULL;
    b->nrows = 0;
    b->cols = 0;
    b->have_session = 0;
    b->inlen = 0;
    b->in_deadline_ns = 0;
    memset(&b->session, 0, sizeof b->session);
    memset(&b->root, 0, sizeof b->root);
}

static int ot_make_session(CuiOt *b, uint32_t cols, uint32_t rows,
                           char *err, size_t errcap) {
    if (rows > 4096 || (uint64_t)cols * rows > (4u << 20)) {
        snprintf(err, errcap, "terminal %ux%u is too large for the scene",
                 (unsigned)cols, (unsigned)rows);
        return -1;
    }
    ot_free_session(b);

    ot_session_options so;
    memset(&so, 0, sizeof so);
    so.struct_size = sizeof so;
    so.abi_version = OT_CONTEXT_ABI_VERSION;
    so.chunk_size = 4096;
    so.span_capacity = 1024;
    so.max_bytes = 4u << 20;

    ot_status st = b->session_create(b->ctx, &so, &b->session);
    if (st != OT_OK) {
        snprintf(err, errcap, "ot_session_create failed (%d)", (int)st);
        return -1;
    }
    ot_session_renderer_options ro;
    memset(&ro, 0, sizeof ro);
    ro.struct_size = sizeof ro;
    ro.abi_version = OT_CONTEXT_ABI_VERSION;
    ro.width = cols;
    ro.height = rows;
    ro.remote = 1;
    st = b->session_attach_renderer(b->ctx, &b->session, &ro);
    if (st != OT_OK) {
        snprintf(err, errcap, "ot_session_attach_renderer failed (%d)", (int)st);
        ot_free_session(b);
        return -1;
    }

    st = b->scene_create_node(b->ctx, &b->session, OT_SCENE_ROOT, 1, &b->root);
    if (st != OT_OK) {
        snprintf(err, errcap, "create root failed (%d)", (int)st);
        ot_free_session(b);
        return -1;
    }
    st = b->scene_set_style(b->ctx, &b->root, OT_STYLE_ENUM,
                            OT_STYLE_ENUM_FLEX_DIRECTION, 0, 0,
                            OT_FLEX_DIRECTION_COLUMN, 0);
    if (st != OT_OK) {
        snprintf(err, errcap, "root style failed (%d)", (int)st);
        ot_free_session(b);
        return -1;
    }

    b->nodes = calloc(rows, sizeof *b->nodes);
    if (!b->nodes) {
        snprintf(err, errcap, "out of memory");
        ot_free_session(b);
        return -1;
    }
    b->nrows = rows;

    ot_scene_text_options to;
    memset(&to, 0, sizeof to);
    to.struct_size = sizeof to;
    to.abi_version = OT_CONTEXT_ABI_VERSION;
    default_color_fg(to.foreground);
    default_color_bg(to.background);
    to.wrap_mode = OT_SCENE_WRAP_NONE;
    to.truncate = 1;

    for (uint32_t i = 0; i < rows; i++) {
        ot_handle h;
        memset(&h, 0, sizeof h);
        st = b->scene_create_node(b->ctx, &b->session, OT_SCENE_TEXT, i + 2, &h);
        if (st != OT_OK) {
            snprintf(err, errcap, "create row %u failed (%d)", (unsigned)i, (int)st);
            ot_free_session(b);
            return -1;
        }
        b->nodes[i] = h;
        st = b->scene_set_style(b->ctx, &h, OT_STYLE_DIMENSION,
                                OT_DIMENSION_HEIGHT, 0, OT_UNIT_POINT, 1, 0);
        if (st == OT_OK)
            st = b->scene_move_node(b->ctx, &h, &b->root, i);
        if (st == OT_OK)
            st = b->scene_set_text_options(b->ctx, &h, &to);
        if (st != OT_OK) {
            snprintf(err, errcap, "initialize row %u failed (%d)", (unsigned)i, (int)st);
            ot_free_session(b);
            return -1;
        }
    }
    b->have_session = 1;
    b->cols = cols;
    b->first_frame = 1;
    return 0;
}

static int ot_grow_text(CuiOt *b, size_t need) {
    if (need <= b->textcap) return 0;
    size_t cap = b->textcap ? b->textcap : 4096;
    while (cap < need) cap *= 2;
    char *p = realloc(b->textbuf, cap);
    if (!p) return -1;
    b->textbuf = p;
    b->textcap = cap;
    return 0;
}

static int ot_grow_chunks(CuiOt *b, size_t need) {
    if (need <= b->chunkcap) return 0;
    size_t cap = b->chunkcap ? b->chunkcap : 32;
    while (cap < need) cap *= 2;
    ot_styled_text_chunk *p = realloc(b->chunks, cap * sizeof *p);
    if (!p) return -1;
    b->chunks = p;
    b->chunkcap = cap;
    return 0;
}

// Set one row node from parsed runs. Returns OT_OK or a failing status.
static ot_status ot_push_row(CuiOt *b, const ot_handle *node, const CuiOtRow *row) {
    size_t total = 0;
    int plain = row->n == 1 && row->runs[0].fg_kind == 0 &&
                row->runs[0].bg_kind == 0 && row->runs[0].attrs == 0;
    for (size_t i = 0; i < row->n; i++) {
        if (row->runs[i].len > UINT32_MAX || total > UINT32_MAX - row->runs[i].len)
            return OT_INVALID_ARGUMENT;
        total += row->runs[i].len;
    }
    if (total > UINT32_MAX) return OT_INVALID_ARGUMENT;
    if (ot_grow_text(b, total ? total : 1) != 0) return OT_OUT_OF_MEMORY;

    size_t off = 0;
    for (size_t i = 0; i < row->n; i++) {
        memcpy(b->textbuf + off, row->runs[i].text, row->runs[i].len);
        off += row->runs[i].len;
    }
    if (plain) {
        return b->scene_set_text(b->ctx, node, (const uint8_t *)b->textbuf,
                                 (uint32_t)total);
    }
    if (row->n > 0 && ot_grow_chunks(b, row->n) != 0) return OT_OUT_OF_MEMORY;
    for (size_t i = 0; i < row->n; i++) {
        const CuiOtRun *r = &row->runs[i];
        ot_styled_text_chunk *c = &b->chunks[i];
        memset(c, 0, sizeof *c);
        c->struct_size = sizeof *c;
        c->abi_version = OT_CONTEXT_ABI_VERSION;
        c->byte_count = (uint32_t)r->len;
        if (r->fg_kind) c->flags |= OT_SCENE_TEXT_FOREGROUND;
        if (r->bg_kind) c->flags |= OT_SCENE_TEXT_BACKGROUND;
        encode_color(c->foreground, r->fg_kind, r->fg);
        encode_color(c->background, r->bg_kind, r->bg);
        c->attributes = r->attrs;
    }
    return b->scene_set_styled_text(b->ctx, node, (const uint8_t *)b->textbuf,
                                    (uint32_t)total, b->chunks,
                                    (uint32_t)row->n, NULL, 0);
}

static void ot_fail(CuiOt *b, const char *what, ot_status st) {
    if (!b) return;
    b->failed = 1;
    ot_free_session(b);
    if (!b->warned) {
        b->warned = 1;
        fprintf(stderr,
                "kepler: OpenTUI: %s (%d); falling back to the built-in renderer\n",
                what, (int)st);
    }
}

static void ot_cleanup(CuiOt *b) {
    if (!b) return;
    ot_free_session(b);
    if (b->ctx && b->context_destroy) {
        ot_status st = b->context_destroy(b->ctx);
        if (st != OT_OK && b->session_cancel) {
            // Best effort for a context that still reports busy.
            st = b->context_destroy(b->ctx);
        }
        (void)st;
    }
    b->ctx = NULL;
    free(b->inbuf);
    b->inbuf = NULL;
    b->inlen = 0;
    b->incap = 0;
    b->in_deadline_ns = 0;
    free(b->textbuf);
    b->textbuf = NULL;
    b->textcap = 0;
    free(b->chunks);
    b->chunks = NULL;
    b->chunkcap = 0;
    if (b->lib) kl_dl_close(b->lib);
    b->lib = NULL;
}

CuiOt *cui_ot_new(void) {
    const char *mode = getenv("KEPLER_TUI_OPENTUI");
    if (!mode || !*mode) mode = "auto";
    int required;
    if (ci_equal(mode, "1") || ci_equal(mode, "on") || ci_equal(mode, "true") ||
        ci_equal(mode, "yes"))
        required = 1;
    else if (ci_equal(mode, "auto"))
        required = 0;
    else
        return NULL;

    CuiOt *b = calloc(1, sizeof *b);
    if (!b) return NULL;

    char libname[64];
    lib_name(libname, sizeof libname);
    char path[4096];
    int path_ok = 1;
    int have_path = 0;
    const char *env = getenv("KEPLER_OPENTUI_LIB");
    if (env && *env) {
        have_path = 1;
        if (path_is_dir(env)) {
            if (join_lib(path, sizeof path, env) != 0) path_ok = 0;
        } else if (snprintf(path, sizeof path, "%s", env) >= (int)sizeof path) {
            path_ok = 0;
        }
    }
    if (!have_path) {
        env = getenv("OPENTUI_LIB_DIR");
        if (env && *env) {
            if (join_lib(path, sizeof path, env) != 0) path_ok = 0;
        } else {
            snprintf(path, sizeof path, "%s", libname);
        }
    }
    if (!path_ok) {
        if (required) ot_warn("library path is too long");
        free(b);
        return NULL;
    }

    char err[512];
    b->lib = kl_dl_open(path, err, sizeof err);
    if (!b->lib) {
        if (required) {
            char msg[768];
            snprintf(msg, sizeof msg, "cannot load %s: %s", path, err);
            ot_warn(msg);
        }
        free(b);
        return NULL;
    }
    if (ot_load_symbols(b, err, sizeof err) != 0) {
        if (required) {
            char msg[768];
            snprintf(msg, sizeof msg, "%s: %s", path, err);
            ot_warn(msg);
        }
        kl_dl_close(b->lib);
        free(b);
        return NULL;
    }
    uint32_t abi = b->abi_version();
    if (abi != OT_CONTEXT_ABI_VERSION) {
        if (required) {
            char msg[160];
            snprintf(msg, sizeof msg, "header ABI %u does not match library ABI %u",
                     (unsigned)OT_CONTEXT_ABI_VERSION, (unsigned)abi);
            ot_warn(msg);
        }
        kl_dl_close(b->lib);
        free(b);
        return NULL;
    }

    ot_context_options co;
    memset(&co, 0, sizeof co);
    co.struct_size = sizeof co;
    co.abi_version = OT_CONTEXT_ABI_VERSION;
    co.object_capacity = 8192;
    co.render_cells_max = 4u << 20;
    ot_status st = b->context_create(&co, &b->ctx);
    if (st != OT_OK) {
        if (required) {
            char msg[160];
            snprintf(msg, sizeof msg, "ot_context_create failed (%d)", (int)st);
            ot_warn(msg);
        }
        kl_dl_close(b->lib);
        free(b);
        return NULL;
    }
    return b;
}

int cui_ot_present(CuiOt *b, const char *ansi, size_t len, int cols, int rows) {
    if (!b || b->failed) return 0;
    if (cols <= 0 || rows <= 0 || cols > 2000 || rows > 2000 ||
        (uint64_t)cols * (uint64_t)rows > (4u << 20)) {
        ot_fail(b, "frame dimensions are unsupported", OT_INVALID_ARGUMENT);
        return 0;
    }

    CuiOtRow *prows = calloc((size_t)rows, sizeof *prows);
    if (!prows) return 0;
    int show_cursor = 0, cur_row = 1, cur_col = 1;
    if (cui_ot_parse_frame(ansi ? ansi : "", len, cols, rows, prows,
                           &show_cursor, &cur_row, &cur_col) != 0) {
        free(prows);
        return 0;
    }

    int handled = 0;
    char err[256];
    if (!b->have_session || b->nrows != (uint32_t)rows) {
        if (ot_make_session(b, (uint32_t)cols, (uint32_t)rows, err, sizeof err) != 0) {
            b->failed = 1;
            if (!b->warned) { b->warned = 1; ot_warn(err); }
            goto done;
        }
    } else if (b->cols != (uint32_t)cols) {
        ot_status st = b->session_resize_renderer(b->ctx, &b->session,
                                                  (uint32_t)cols, (uint32_t)rows);
        if (st != OT_OK) {
            ot_fail(b, "ot_session_resize_renderer failed", st);
            goto done;
        }
        b->cols = (uint32_t)cols;
        // Force a full repaint at the new width on the next commit.
        b->first_frame = 1;
    }

    for (uint32_t r = 0; r < (uint32_t)rows; r++) {
        ot_status st = ot_push_row(b, &b->nodes[r], &prows[r]);
        if (st != OT_OK) {
            ot_fail(b, "ot_scene_set_text failed", st);
            goto done;
        }
    }

    uint16_t bg[4];
    default_color_bg(bg);
    ot_scene_frame_request fr;
    memset(&fr, 0, sizeof fr);
    fr.struct_size = sizeof fr;
    fr.abi_version = OT_CONTEXT_ABI_VERSION;
    ot_status st = b->scene_paint(b->ctx, &b->session, bg, 0, 0, &fr);
    if (st != OT_OK) {
        ot_fail(b, "ot_scene_paint failed", st);
        goto done;
    }
    uint32_t res = OT_RENDER_FAILED;
    st = b->scene_frame_commit(b->ctx, &b->session, &fr, b->first_frame ? 1u : 0u, &res);
    if (st != OT_OK || (res != OT_RENDER_PRESENTED && res != OT_RENDER_PENDING)) {
        if (st == OT_OK)
            st = res == OT_RENDER_FAILED ? OT_OUTPUT_FAILED : OT_FRAME_BUSY;
        ot_fail(b, "ot_scene_frame_commit failed", st);
        goto done;
    }
    b->first_frame = 0;

    uint8_t outbuf[16384];
    int drained = 0;
    for (;;) {
        ot_output_ticket ticket;
        memset(&ticket, 0, sizeof ticket);
        st = b->session_read_output(b->ctx, &b->session, outbuf,
                                    (uint32_t)sizeof outbuf, &ticket);
        if (st != OT_OK) {
            ot_fail(b, "ot_session_read_output failed", st);
            goto done;
        }
        if (ticket.byte_count == 0) break;
        if (++drained > 100000) {
            ot_fail(b, "output drain did not finish", OT_INTERNAL_ERROR);
            goto done;
        }
        long wr = kl_stdout_write(outbuf, ticket.byte_count);
        int ok = wr == (long)ticket.byte_count;
        st = b->session_complete_output(b->ctx, &b->session, &ticket, ok ? 1u : 0u);
        if (st != OT_OK || !ok) {
            ot_fail(b, "terminal write failed", st != OT_OK ? st : OT_OUTPUT_FAILED);
            goto done;
        }
    }

    char seq[64];
    int n;
    if (show_cursor) {
        n = snprintf(seq, sizeof seq, "\x1b[%d;%dH\x1b[?25h", cur_row, cur_col);
    } else {
        n = snprintf(seq, sizeof seq, "\x1b[?25l");
    }
    if (n > 0) (void)kl_stdout_write(seq, (size_t)n);
    handled = 1;

done:
    cui_ot_rows_free(prows, rows);
    free(prows);
    return handled;
}

int cui_ot_input_on(const CuiOt *b) {
    return b && !b->failed && b->have_session && b->session_input_feed;
}

static int inbuf_append(CuiOt *b, const uint8_t *p, size_t n) {
    if (!n) return 0;
    if (n > (size_t)-1 - b->inlen) return -1;
    size_t need = b->inlen + n;
    if (need > b->incap) {
        size_t cap = b->incap ? b->incap : 4096;
        while (cap < need) {
            if (cap > (size_t)-1 / 2) { cap = need; break; }
            cap *= 2;
        }
        uint8_t *q = realloc(b->inbuf, cap);
        if (!q) return -1;
        b->inbuf = q;
        b->incap = cap;
    }
    memcpy(b->inbuf + b->inlen, p, n);
    b->inlen += n;
    return 0;
}

int cui_ot_input_feed(CuiOt *b, const uint8_t *bytes, size_t len,
                      uint64_t now_ns, uint64_t *deadline_ns) {
    if (deadline_ns) *deadline_ns = b ? b->in_deadline_ns : 0;
    if (!b || !cui_ot_input_on(b) || (len && !bytes)) return 0;

    size_t off = 0;
    for (int guard = 0; guard < 100000; guard++) {
        uint64_t prev_deadline = b->in_deadline_ns;
        int due = prev_deadline && now_ns >= prev_deadline;
        const uint8_t *in = NULL;
        uint32_t inlen = 0;
        if (due) {
            // Resolve a lone Escape/partial sequence before newer bytes.
            in = NULL;
            inlen = 0;
        } else if (off < len) {
            size_t rem = len - off;
            in = bytes + off;
            inlen = rem > UINT32_MAX ? UINT32_MAX : (uint32_t)rem;
        } else {
            break;
        }

        ot_input_event recs[64];
        uint8_t payload[16384];
        ot_input_drain d;
        memset(&d, 0, sizeof d);
        d.struct_size = sizeof d;
        d.abi_version = OT_CONTEXT_ABI_VERSION;
        ot_status st = b->session_input_feed(b->ctx, &b->session, in, inlen,
                                             now_ns, recs, 64, payload,
                                             (uint32_t)sizeof payload, &d);
        if (st != OT_OK) {
            ot_fail(b, "ot_session_input_feed failed", st);
            if (deadline_ns) *deadline_ns = 0;
            return 0;
        }
        if (d.consumed > inlen) {
            ot_fail(b, "ot_session_input_feed over-consumed input",
                    OT_INTERNAL_ERROR);
            if (deadline_ns) *deadline_ns = 0;
            return 0;
        }
        off += d.consumed;
        b->in_deadline_ns = d.deadline_ns;

        uint8_t enc[sizeof payload + 64];
        for (uint32_t i = 0; i < d.count; i++) {
            int m = cui_ot_input_encode(&recs[i], payload, d.payload_len,
                                        enc, sizeof enc);
            if (m < 0) {
                ot_fail(b, "invalid input event from OpenTUI",
                        OT_INVALID_ARGUMENT);
                if (deadline_ns) *deadline_ns = 0;
                return 0;
            }
            if (m > 0 && inbuf_append(b, enc, (size_t)m) != 0) {
                ot_fail(b, "out of memory translating input",
                        OT_OUT_OF_MEMORY);
                if (deadline_ns) *deadline_ns = 0;
                return 0;
            }
        }

        if (due) {
            // A timed-out unit is gone even if the library reported no event.
            if (d.count == 0 && d.deadline_ns == prev_deadline)
                b->in_deadline_ns = 0;
            continue;
        }
        if (inlen > 0 && d.consumed == 0) {
            if (d.count > 0) continue;   // events emitted; retry the same bytes
            if (d.deadline_ns > now_ns) break;
            break;
        }
    }
    if (deadline_ns) *deadline_ns = b->in_deadline_ns;
    return 1;
}

size_t cui_ot_input_take(CuiOt *b, uint8_t *out, size_t cap) {
    if (!b || !out || cap == 0 || b->inlen == 0) return 0;
    size_t n = b->inlen < cap ? b->inlen : cap;
    memcpy(out, b->inbuf, n);
    if (n < b->inlen)
        memmove(b->inbuf, b->inbuf + n, b->inlen - n);
    b->inlen -= n;
    return n;
}

void cui_ot_free(CuiOt *b) {
    if (!b) return;
    ot_cleanup(b);
    free(b);
}
