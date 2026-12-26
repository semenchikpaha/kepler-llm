// test_agent_attach — @file / @file#a-b expansion and file listing.
#include "agent_attach.h"
#include "kl_platform.h"
#include "kl_util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;
static void check(int cond, const char *what) {
    printf("%-64s %s\n", what, cond ? "OK" : "FAIL");
    if (!cond) failures++;
}
static int has(const char *s, const char *sub) {
    return s && strstr(s, sub) != NULL;
}
static int count_sub(const char *s, const char *sub) {
    if (!s || !sub || !*sub) return 0;
    int n = 0;
    for (const char *p = s; (p = strstr(p, sub)) != NULL; p += strlen(sub)) n++;
    return n;
}
static int write_file(const char *path, const char *data, size_t n) {
    char err[200] = "";
    return kl_write_file_atomic_bytes(path, data, n, 0600, err, sizeof err);
}

int main(void) {
    char tmp[1024] = "", err[200] = "";
    if (kl_temp_dir_create("agent-attach-test", tmp, sizeof tmp, err,
                           sizeof err) != 0) {
        printf("agent attach: cannot create temp dir: %s\n", err);
        return 1;
    }
    kl_mkdir_p(tmp);
    char p1[1200], p2[1200], p3[1200], p4[1200];
    snprintf(p1, sizeof p1, "%s/alpha.txt", tmp);
    snprintf(p2, sizeof p2, "%s/sub", tmp);
    snprintf(p3, sizeof p3, "%s/beta.c", p2);
    snprintf(p4, sizeof p4, "%s/bin.dat", tmp);
    kl_mkdir_p(p2);
    const char *alpha = "one\ntwo\nthree\nfour\n";
    check(write_file(p1, alpha, strlen(alpha)) == 0 &&
          write_file(p3, "int beta;\n", 10) == 0,
          "attach: fixture files written");
    const char bin[] = "abc\0def";
    check(write_file(p4, bin, sizeof bin) == 0, "attach: binary fixture written");

    AgentAttachment at;
    check(agent_attach_parse("alpha.txt", tmp, &at, err, sizeof err) == 0 &&
          !at.has_range && !strcmp(at.display, "alpha.txt") &&
          has(at.path, "alpha.txt"),
          "attach: plain @file parses to the cwd-relative path");
    check(agent_attach_parse("alpha.txt#2-3", tmp, &at, err, sizeof err) == 0 &&
          at.has_range && at.first == 2 && at.last == 3 &&
          !strcmp(at.display, "alpha.txt"),
          "attach: @file#N-M parses the line range");
    check(agent_attach_parse("alpha.txt#2", tmp, &at, err, sizeof err) == 0 &&
          at.has_range && at.first == 2 && at.last == 2,
          "attach: @file#N means that single line");
    check(agent_attach_parse("sub/beta.c", tmp, &at, err, sizeof err) == 0 &&
          !strcmp(at.display, "sub/beta.c"),
          "attach: nested relative path parses");
    check(agent_attach_parse("nope.txt", tmp, &at, err, sizeof err) != 0 &&
          err[0],
          "attach: missing file is rejected with a reason");
    check(agent_attach_parse("alpha.txt#3-2", tmp, &at, err, sizeof err) != 0,
          "attach: reversed line range is rejected");
    check(agent_attach_parse("alpha.txt#x", tmp, &at, err, sizeof err) != 0,
          "attach: malformed range is rejected");

    char *note = NULL;
    char *s = agent_attach_expand("look at @alpha.txt please", tmp, &note, err,
                                  sizeof err);
    check(s && has(s, "look at @alpha.txt please") &&
          has(s, "[attached file: alpha.txt (4 lines)]") &&
          has(s, "one\ntwo\nthree\nfour") && has(s, "[/attached file]") &&
          note && has(note, "alpha.txt (19 bytes"),
          "attach: plain reference injects the whole file block");
    free(s); free(note); note = NULL; s = NULL;

    s = agent_attach_expand("read @alpha.txt#2-3 now", tmp, &note, err,
                            sizeof err);
    check(s && has(s, "[attached file: alpha.txt#2-3 (lines 2-3 of 4)]") &&
          has(s, "```\ntwo\nthree\n```") && !has(s, "one\n") &&
          !has(s, "four") && note && has(note, "alpha.txt#2-3 (10 bytes"),
          "attach: line range keeps only the requested lines");
    free(s); free(note); note = NULL; s = NULL;

    s = agent_attach_expand("x @alpha.txt#3-99 y", tmp, &note, err, sizeof err);
    check(s && has(s, "(lines 3-4 of 4)") && has(s, "three\nfour"),
          "attach: range past the end is clamped and reported honestly");
    free(s); free(note); note = NULL; s = NULL;

    s = agent_attach_expand("x @alpha.txt#2 y", tmp, &note, err, sizeof err);
    check(s && has(s, "(lines 2-2 of 4)") && has(s, "```\ntwo\n```") &&
          note && has(note, "alpha.txt#2 (4 bytes"),
          "attach: single-line range works");
    free(s); free(note); note = NULL; s = NULL;

    s = agent_attach_expand("two @alpha.txt and @alpha.txt again", tmp,
                            &note, err, sizeof err);
    check(s && count_sub(s, "[attached file: alpha.txt") == 1 &&
          note && count_sub(note, "\n") == 0,
          "attach: duplicate references are attached once");
    free(s); free(note); note = NULL; s = NULL;

    s = agent_attach_expand("see @alpha.txt.", tmp, &note, err, sizeof err);
    check(s && has(s, "[attached file: alpha.txt") && has(s, "see @alpha.txt."),
          "attach: sentence punctuation is not treated as part of the path");
    free(s); free(note); note = NULL; s = NULL;

    s = agent_attach_expand("missing @nope.txt here", tmp, &note, err,
                            sizeof err);
    check(s && !strcmp(s, "missing @nope.txt here") && !note,
          "attach: missing reference stays literal with no block");
    free(s); free(note); note = NULL; s = NULL;

    s = agent_attach_expand("mail me at foo@bar.com", tmp, &note, err,
                            sizeof err);
    check(s && !strcmp(s, "mail me at foo@bar.com") && !note,
          "attach: mid-word @ is not a file reference");
    free(s); free(note); note = NULL; s = NULL;

    s = agent_attach_expand("binary @bin.dat", tmp, &note, err, sizeof err);
    check(s && !strcmp(s, "binary @bin.dat") && !note,
          "attach: binary file (NUL) is not injected into the prompt");
    free(s); free(note); note = NULL; s = NULL;

    // Large file: whole-file attachment is truncated at the per-file budget.
    char large[1200];
    snprintf(large, sizeof large, "%s/large.txt", tmp);
    size_t cap = 1500 * 80, n = 0;
    char *big = malloc(cap);
    if (big) {
        for (int i = 0; i < 1500; i++)
            n += (size_t)snprintf(big + n, cap - n, "line%04d %060d\n", i, i);
        check(write_file(large, big, n) == 0, "attach: large fixture written");
        s = agent_attach_expand("@large.txt", tmp, &note, err, sizeof err);
        check(s && has(s, ", truncated]") && has(s, "[/attached file]") &&
              strlen(s) < AGENT_ATTACH_MAX_FILE + 4096 &&
              note && has(note, "truncated"),
              "attach: oversized file is truncated with an honest marker");
        free(s); free(note); note = NULL; s = NULL;
        free(big);
    }

    // File listing for the @ completion palette.
    char *files[8] = {0};
    int nf = agent_attach_list_files(tmp, "beta", files, 8);
    check(nf == 1 && !strcmp(files[0], "sub/beta.c"),
          "attach list: needle filters recursively and keeps relative paths");
    for (int i = 0; i < nf; i++) free(files[i]);
    nf = agent_attach_list_files(tmp, "ALPHA", files, 8);
    check(nf == 1 && !strcmp(files[0], "alpha.txt"),
          "attach list: matching is case-insensitive");
    for (int i = 0; i < nf; i++) free(files[i]);
    memset(files, 0, sizeof files);
    nf = agent_attach_list_files(tmp, "", files, 3);
    check(nf == 3 && files[0] && files[1] && files[2] &&
          strcmp(files[0], files[1]) < 0 && strcmp(files[1], files[2]) < 0,
          "attach list: results are sorted and capped at max");
    int saw_beta = 0;
    for (int i = 0; i < nf; i++) {
        if (!strcmp(files[i], "sub/beta.c")) saw_beta = 1;
        free(files[i]);
    }
    (void)saw_beta;
    memset(files, 0, sizeof files);
    nf = agent_attach_list_files(tmp, "", files, 8);
    int saw_nested = 0;
    for (int i = 0; i < nf; i++) {
        if (!strcmp(files[i], "sub/beta.c")) saw_nested = 1;
        free(files[i]);
    }
    check(nf >= 4 && saw_nested,
          "attach list: recursion finds nested files");

    kl_file_remove(p1, NULL, 0);
    kl_file_remove(p3, NULL, 0);
    kl_file_remove(p4, NULL, 0);
    kl_file_remove(large, NULL, 0);
    kl_dir_remove(p2, NULL, 0);
    kl_dir_remove(tmp, NULL, 0);
    printf("agent attach: %s (%d failures)\n",
           failures ? "FAILED" : "all checks passed", failures);
    return failures ? 1 : 0;
}
