#include "think.h"
#include <stdlib.h>
#include <string.h>

int think_is_open(const char *s, int len) {
    return s && len == 7 && memcmp(s, THINK_OPEN, 7) == 0;
}

int think_is_close(const char *s, int len) {
    return s && len == 8 && memcmp(s, THINK_CLOSE, 8) == 0;
}

static char *trim_left(const char *s) {
    while (*s == '\n' || *s == '\r' || *s == ' ' || *s == '\t') s++;
    return strdup(s);
}

static char *dup_range(const char *s, size_t n) {
    char *r = malloc(n + 1);
    if (!r) return NULL;
    memcpy(r, s, n);
    r[n] = 0;
    return r;
}

void think_split_final_ex(const char *resp, int assume_open,
                          char **thinking, char **content) {
    *thinking = NULL;
    *content = NULL;
    if (!resp) return;
    const char *close = strstr(resp, THINK_CLOSE);
    if (close) {
        const char *start = resp;
        if (strncmp(start, THINK_OPEN, sizeof(THINK_OPEN) - 1) == 0)
            start += sizeof(THINK_OPEN) - 1;  // prompt-opened block, skip the tag
        *thinking = dup_range(start, (size_t)(close - start));
        *content = trim_left(close + sizeof(THINK_CLOSE) - 1);
    } else if (assume_open) {
        *thinking = strdup(resp);
        *content = strdup("");
    } else {
        *content = strdup(resp);
    }
}

void think_split_final(const char *resp, char **thinking, char **content) {
    think_split_final_ex(resp, 0, thinking, content);
}

char *think_strip_history(const char *s) {
    if (!s) return strdup("");
    const char *last = NULL, *p = s;
    while ((p = strstr(p, THINK_CLOSE)) != NULL) {
        last = p;
        p += sizeof(THINK_CLOSE) - 1;
    }
    if (last) return trim_left(last + sizeof(THINK_CLOSE) - 1);
    const char *open = strstr(s, THINK_OPEN);
    if (open) {
        size_t n = (size_t)(open - s);
        while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' ||
                         s[n - 1] == ' ' || s[n - 1] == '\t')) n--;
        return dup_range(s, n);
    }
    return strdup(s);
}

char *think_strip_empty_history_blocks(const char *s) {
    if (!s) return strdup("");
    static const char HDR[] = "<|im_start|>assistant\n";
    static const char EMPTY[] = THINK_OPEN "\n\n" THINK_CLOSE "\n\n";
    static const char END[] = "<|im_end|>";
    const size_t hlen = sizeof(HDR) - 1, elen = sizeof(EMPTY) - 1;
    char *out = malloc(strlen(s) + 1);
    if (!out) return NULL;
    size_t o = 0;
    const char *p = s;
    while (*p) {
        const char *h = strstr(p, HDR);
        if (!h) {
            size_t n = strlen(p);
            memcpy(out + o, p, n);
            o += n;
            break;
        }
        size_t pre = (size_t)(h - p) + hlen;
        memcpy(out + o, p, pre);
        o += pre;
        const char *c = h + hlen;
        p = c;
        if (strncmp(c, EMPTY, elen) != 0) continue;
        const char *end = strstr(c + elen, END);
        if (!end) continue;                 // pending generation prompt
        const char *next = strstr(c + elen, "<|im_start|>");
        if (next && next < end) continue;   // malformed boundary
        p = c + elen;
    }
    out[o] = 0;
    return out;
}
