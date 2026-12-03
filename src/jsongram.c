// jsongram.c — incremental JSON recogniser used to mask logits.
#include "jsongram.h"

int jgram_is_space(int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

void jgram_reset(JsonGram *g) {
    g->st = JG_VALUE; g->depth = 0; g->num = 0;
    g->uesc = 0; g->lit = 0; g->key = 0; g->lp = 0; g->root_obj = 0;
}

void jgram_reset_object(JsonGram *g) {
    jgram_reset(g);
    g->root_obj = 1;
}

int jgram_complete(const JsonGram *g) {
    if (g->st == JG_DONE) return 1;
    // A top-level number has no closing delimiter: it is finished as soon as
    // its last byte is a legal final digit (2=int, 3=int digits, 5=fraction,
    // 8=exponent). States 1/4/6/7 end in an incomplete number.
    if (g->depth == 0 && g->st == JG_NUM)
        return g->num == 2 || g->num == 3 || g->num == 5 || g->num == 8;
    return 0;
}

// A value just ended: at the root the document is complete, otherwise we are
// back in the ",or-close" position of the enclosing container.
static void after_value(JsonGram *g) {
    g->st = g->depth ? JG_AFTER : JG_DONE;
}

static int is_digit(int c) { return c >= '0' && c <= '9'; }
static int is_hex(int c) {
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static int push(JsonGram *g, int c, int st) {
    if (g->depth >= (int)sizeof g->stack) return -1;   // nesting cap keeps state POD-sized
    g->stack[g->depth++] = (unsigned char)c;
    g->st = (unsigned char)st;
    return 0;
}

static int top(const JsonGram *g) { return g->stack[g->depth - 1]; }

static void start_lit(JsonGram *g, const char *s, int st) {
    g->lp = s; g->lit = 1; g->st = (unsigned char)st;
}

// One transition. Returns 0 on success, -1 on a syntax error.
static int step(JsonGram *g, int c, int *reprocess) {
    *reprocess = 0;
    if (g->st != JG_STR && g->st != JG_ESC && g->st != JG_UESC && g->st != JG_NUM &&
        g->st != JG_LIT && jgram_is_space(c)) return 0;

    switch (g->st) {
    case JG_VALUE:
    case JG_ARR0:
        if (g->st == JG_ARR0 && c == ']') {
            if (!g->depth) return -1;
            g->depth--; after_value(g); return 0;
        }
        if (g->root_obj && g->depth == 0 && c != '{' && c != '[') return -1;
        switch (c) {
        case '{': return push(g, c, JG_OBJ0);
        case '[': return push(g, c, JG_ARR0);
        case '"': g->key = 0; g->st = JG_STR; return 0;
        case '-': g->num = 1; g->st = JG_NUM; return 0;
        case '0': g->num = 2; g->st = JG_NUM; return 0;
        case 't': start_lit(g, "true", JG_LIT); return 0;
        case 'f': start_lit(g, "false", JG_LIT); return 0;
        case 'n': start_lit(g, "null", JG_LIT); return 0;
        default:
            if (c >= '1' && c <= '9') { g->num = 3; g->st = JG_NUM; return 0; }
            return -1;
        }

    case JG_OBJ0:
        if (c == '}') { if (!g->depth) return -1; g->depth--; after_value(g); return 0; }
        if (c == '"') { g->key = 1; g->st = JG_STR; return 0; }
        return -1;

    case JG_KEY:
        if (c != '"') return -1;
        g->key = 1; g->st = JG_STR; return 0;

    case JG_COLON:
        if (c != ':') return -1;
        g->st = JG_VALUE; return 0;

    case JG_AFTER:
        if (!g->depth) return -1;              // DONE is handled above
        if (c == ',') { g->st = top(g) == '[' ? JG_VALUE : JG_KEY; return 0; }
        if (c == ']' && top(g) == '[') { g->depth--; after_value(g); return 0; }
        if (c == '}' && top(g) == '{') { g->depth--; after_value(g); return 0; }
        return -1;

    case JG_STR:
        if (c == '"') {
            if (g->key) g->st = JG_COLON;
            else after_value(g);
            return 0;
        }
        if (c == '\\') { g->st = JG_ESC; return 0; }
        if (c < 0x20) return -1;
        return 0;

    case JG_ESC:
        if (c == '"' || c == '\\' || c == '/' || c == 'b' || c == 'f' ||
            c == 'n' || c == 'r' || c == 't') { g->st = JG_STR; return 0; }
        if (c == 'u') { g->uesc = 4; g->st = JG_UESC; return 0; }
        return -1;

    case JG_UESC:
        if (!is_hex(c)) return -1;
        if (--g->uesc == 0) g->st = JG_STR;
        return 0;

    case JG_LIT:
        if (!g->lp || (unsigned char)g->lp[g->lit] != (unsigned char)c) return -1;
        if (!g->lp[++g->lit]) after_value(g);
        return 0;

    case JG_NUM: {
        switch (g->num) {
        case 1:                                  // '-'
            if (c == '0') { g->num = 2; return 0; }
            if (c >= '1' && c <= '9') { g->num = 3; return 0; }
            return -1;
        case 2:                                  // leading zero
            if (c == '.') { g->num = 4; return 0; }
            if (c == 'e' || c == 'E') { g->num = 6; return 0; }
            break;
        case 3:                                  // integer digits
            if (is_digit(c)) return 0;
            if (c == '.') { g->num = 4; return 0; }
            if (c == 'e' || c == 'E') { g->num = 6; return 0; }
            break;
        case 4:                                  // after '.'
            if (is_digit(c)) { g->num = 5; return 0; }
            return -1;
        case 5:                                  // fraction digits
            if (is_digit(c)) return 0;
            if (c == 'e' || c == 'E') { g->num = 6; return 0; }
            break;
        case 6:                                  // after 'e'
            if (c == '+' || c == '-') { g->num = 7; return 0; }
            if (is_digit(c)) { g->num = 8; return 0; }
            return -1;
        case 7:                                  // after exponent sign
            if (is_digit(c)) { g->num = 8; return 0; }
            return -1;
        case 8:                                  // exponent digits
            if (is_digit(c)) return 0;
            break;
        default:
            return -1;
        }
        // The number ended here; re-read this byte in the enclosing context.
        after_value(g);
        *reprocess = 1;
        return 0;
    }

    case JG_DONE:
        return -1;
    }
    return -1;
}

int jgram_can_byte(const JsonGram *g, int c) {
    JsonGram t = *g;
    int reprocess = 0;
    if (step(&t, c, &reprocess)) return 0;
    while (reprocess) {
        reprocess = 0;
        if (step(&t, c, &reprocess)) return 0;
    }
    return 1;
}

int jgram_feed(JsonGram *g, const unsigned char *b, int n) {
    for (int i = 0; i < n; i++) {
        int reprocess = 0;
        if (step(g, b[i], &reprocess)) return -1;
        while (reprocess) {
            reprocess = 0;
            if (step(g, b[i], &reprocess)) return -1;
        }
    }
    return 0;
}
