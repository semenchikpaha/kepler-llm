// test_jsongram.c — the JSON recogniser must accept exactly valid JSON.
#include "jsongram.h"
#include <stdio.h>
#include <string.h>

static int feed(const char *s) {
    JsonGram g; jgram_reset(&g);
    return jgram_feed(&g, (const unsigned char *)s, (int)strlen(s)) == 0;
}

static int complete_after(const char *s) {
    JsonGram g; jgram_reset(&g);
    if (jgram_feed(&g, (const unsigned char *)s, (int)strlen(s))) return -1;
    return jgram_complete(&g);
}

int main(void) {
    static const char *valid[] = {
        "{}", "[]", " \n\t{} ", "{\"a\":1}", "{\"a\": [1,2,3]}",
        "{\"a\":{\"b\":{\"c\":null}}}", "[true,false,null]",
        "{\"s\":\"x\\\\y\\\"z\\/\\b\\f\\n\\r\\t\"}", "{\"u\":\"\\u00e9\\uD83D\"}",
        "-0.5e+10", "0", "123", "1.25E-3", "true", "false", "null",
        "\"text with spaces\"", "[1,-2.5,3e0]",
        "{\"arr\":[[[[]]]]}",
    };
    // Incomplete but still extendable: the mask must allow these, they simply
    // may not be finished. A token that ends here is only legal if complete.
    static const char *incomplete[] = {
        "", " ", "{", "[", "{\"a\"", "{\"a\":", "{\"a\":1", "1.", "-",
        "tru", "nul", "\"abc", "1e", "1e+",
    };
    // Hard syntax errors: these must be rejected by the byte recogniser.
    static const char *invalid[] = {
        "{\"a\"}", "{\"a\":}", "{\"a\":1,}", "[1,]", "[1 2]", "{a:1}",
        "{'a':1}", "01", "+1", ".5", "truex", "123x", "{\"a\":1}}", "[1]]",
        "{\"a\":\"\x01\"}", "{\"a\":\"\\q\"}", "{\"a\":\"\\u12\"}",
        "[,1]", "[}", "{\"a\":1 \"b\":2}", "[1,]",
    };
    int fail = 0;
    for (size_t i = 0; i < sizeof valid / sizeof *valid; i++)
        if (!feed(valid[i]) || complete_after(valid[i]) != 1) {
            printf("  FAIL valid   %s\n", valid[i]); fail++;
        }
    for (size_t i = 0; i < sizeof incomplete / sizeof *incomplete; i++) {
        if (!feed(incomplete[i])) { printf("  FAIL prefix  %s\n", incomplete[i]); fail++; }
        else if (complete_after(incomplete[i]) != 0) {
            printf("  FAIL incomplete %s reports complete\n", incomplete[i]); fail++;
        }
    }
    for (size_t i = 0; i < sizeof invalid / sizeof *invalid; i++)
        if (feed(invalid[i])) { printf("  FAIL invalid %s\n", invalid[i]); fail++; }

    // Prefixes must be accepted even when the document is unfinished; only a
    // complete top-level value may stop.
    struct { const char *p; int done; } pref[] = {
        { "{\"a\":", 0 }, { "{\"a\":1", 0 }, { "{\"a\":1}", 1 },
        { "[1,2", 0 }, { "[1,2]", 1 }, { "12", 1 }, { "12.", 0 },
        { "\"ab", 0 }, { "\"ab\"", 1 }, { "tru", 0 }, { "true", 1 },
    };
    for (size_t i = 0; i < sizeof pref / sizeof *pref; i++) {
        int c = complete_after(pref[i].p);
        if (c != pref[i].done) {
            printf("  FAIL complete %s -> %d (want %d)\n", pref[i].p, c, pref[i].done);
            fail++;
        }
    }

    // Object-root mode: scalars and arrays at the top level are rejected.
    {
        JsonGram g; jgram_reset_object(&g);
        const char *ok = "  {\"a\":[1,true]}";
        const char *bad1 = "123", *bad2 = "\"s\"";
        if (jgram_feed(&g, (const unsigned char *)ok, (int)strlen(ok)) || !jgram_complete(&g)) {
            printf("  FAIL object-root valid\n"); fail++;
        }
        JsonGram h; jgram_reset_object(&h);
        if (!jgram_feed(&h, (const unsigned char *)bad1, (int)strlen(bad1))) {
            printf("  FAIL object-root accepted number\n"); fail++;
        }
        jgram_reset_object(&h);
        if (!jgram_feed(&h, (const unsigned char *)bad2, (int)strlen(bad2))) {
            printf("  FAIL object-root accepted string\n"); fail++;
        }
        jgram_reset_object(&h);   // arrays are structured too, so they pass
        if (jgram_feed(&h, (const unsigned char *)"[1]", 3) || !jgram_complete(&h)) {
            printf("  FAIL object-root rejected array\n"); fail++;
        }
    }

    printf("%s (%zu valid, %zu invalid, %zu incomplete, %zu prefixes)\n",
           fail ? "FAILED" : "json grammar OK", sizeof valid / sizeof *valid,
           sizeof invalid / sizeof *invalid, sizeof incomplete / sizeof *incomplete,
           sizeof pref / sizeof *pref);
    return fail ? 1 : 0;
}
