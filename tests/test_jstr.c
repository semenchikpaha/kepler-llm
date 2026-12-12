// test_jstr.c — JSON string decoding (tools/serve_http.c).
//
// Request bodies are decoded with j_str(); this pins the escape handling that
// clients rely on, in particular UTF-16 surrogate pairs (emoji), malformed
// hex and truncated input.
#include "serve_http.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int g_status = 0;

static int fails, checks;

static void dec(const char *doc, const char *want) {
    checks++;
    J j = { doc, doc + strlen(doc) };
    char *got = j_str(&j);
    if (!got || strcmp(got, want)) {
        fails++;
        printf("FAIL j_str(%s) = %s, want %s\n", doc, got ? got : "(null)", want);
    }
    free(got);
}

int main(void) {
    dec("\"\"", "");
    dec("\"plain\"", "plain");
    dec("\"a\\\"b\"", "a\"b");
    dec("\"a\\\\b\"", "a\\b");
    dec("\"a\\/b\"", "a/b");
    dec("\"\\b\\f\\n\\r\\t\"", "\b\f\n\r\t");
    dec("\"\\u0041\"", "A");
    dec("\"\\u00e9\"", "\xC3\xA9");
    dec("\"\\u20ac\"", "\xE2\x82\xAC");
    dec("\"\\uD83D\\uDE00\"", "\xF0\x9F\x98\x80");   // U+1F600, emoji
    dec("\"x\\uD83D\\uDE00y\"", "x\xF0\x9F\x98\x80y");
    dec("\"\\uD800\\uDC00\"", "\xF0\x90\x80\x80");   // U+10000, first pair
    dec("\"\\uDBFF\\uDFFF\"", "\xF4\x8F\xBF\xBF");   // U+10FFFF
    dec("\"\\uD83D\"", "\xEF\xBF\xBD");              // lone high -> U+FFFD
    dec("\"\\uDE00\"", "\xEF\xBF\xBD");              // lone low -> U+FFFD
    dec("\"\\uD83Dx\"", "\xEF\xBF\xBDx");
    dec("\"\\uD83D\\u0041\"", "\xEF\xBF\xBD" "A");   // high + non-low
    dec("\"\\uZZZZ\"", "\xEF\xBF\xBD");              // bad hex, not NUL
    dec("\"a\\u0000b\"", "a");                       // embedded NUL

    // Truncated \u escape: no partial decode.
    checks++;
    const char *short_u = "\"\\u12";
    J j = { short_u, short_u + strlen(short_u) };
    char *s = j_str(&j);
    if (s) { fails++; printf("FAIL truncated \\u decoded\n"); }
    free(s);

    // Non-string values are rejected.
    checks++;
    const char *num = "123";
    J k = { num, num + strlen(num) };
    s = j_str(&k);
    if (s) { fails++; printf("FAIL non-string accepted\n"); }
    free(s);

    printf("test_jstr: %d checks, %d failure(s)\n", checks, fails);
    return fails ? 1 : 0;
}
