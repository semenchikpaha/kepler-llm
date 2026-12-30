// tests/test_think.c — reasoning/content splitter and history stripping.
#include "think.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks, fails;

static void is_true(const char *what, int cond) {
    checks++;
    if (!cond) { fails++; printf("FAIL %s\n", what); }
}

static void eq_str(const char *what, char *got, const char *want) {
    checks++;
    if (!got || strcmp(got, want) != 0) {
        fails++;
        printf("FAIL %s: got %s, want \"%s\"\n", what, got ? got : "(null)", want);
    }
}

int main(void) {
    // Token classification: whole-token tags only.
    is_true("open tag", think_is_open(THINK_OPEN, 7));
    is_true("close tag", think_is_close(THINK_CLOSE, 8));
    is_true("open length", !think_is_open(THINK_OPEN, 6));
    is_true("close length", !think_is_close(THINK_CLOSE, 9));
    is_true("close is not open", !think_is_open(THINK_CLOSE, 8));

    char *th = NULL, *ct = NULL;

    // Complete reasoning block: split at the closing tag.
    think_split_final(THINK_OPEN "reason\n" THINK_CLOSE "\n\n answer", &th, &ct);
    eq_str("split: thinking", th, "reason\n");
    eq_str("split: content", ct, "answer");
    free(th); free(ct); th = ct = NULL;

    // No closing tag, ordinary answer.
    think_split_final("plain answer", &th, &ct);
    is_true("split: no thinking", th == NULL);
    eq_str("split: plain content", ct, "plain answer");
    free(ct); ct = NULL;

    // No closing tag, but the prompt already opened reasoning.
    think_split_final_ex("still reasoning", 1, &th, &ct);
    eq_str("split: open thinking", th, "still reasoning");
    eq_str("split: open content", ct, "");
    free(th); free(ct); th = ct = NULL;

    // Empty input.
    think_split_final("", &th, &ct);
    is_true("split: empty thinking", th == NULL);
    eq_str("split: empty content", ct, "");
    free(ct);

    // History: keep only the text after the last closing tag.
    char *h = think_strip_history("pre " THINK_OPEN "x" THINK_CLOSE "\nfinal");
    eq_str("history: single block", h, "final"); free(h);
    h = think_strip_history(THINK_OPEN "a" THINK_CLOSE "one"
                            THINK_OPEN "b" THINK_CLOSE " \nfinal2");
    eq_str("history: last block", h, "final2"); free(h);
    h = think_strip_history("keep " THINK_OPEN "unclosed");
    eq_str("history: unclosed", h, "keep"); free(h);
    h = think_strip_history("plain");
    eq_str("history: plain", h, "plain"); free(h);
    h = think_strip_history(NULL);
    eq_str("history: null", h, ""); free(h);

    // Canonical remote transcript: completed assistant turns lose the exact
    // no-think generation block; tool-call turns in an older turn do too;
    // user text, non-empty blocks and a trailing pending generation header
    // stay intact.
    const char *transcript =
        "<|im_start|>user\nhello " THINK_OPEN "\n\n" THINK_CLOSE "\n\n<|im_end|>\n"
        "<|im_start|>assistant\n"
        THINK_OPEN "\n\n" THINK_CLOSE "\n\nfirst<|im_end|>\n"
        "<|im_start|>user\n<tool_response>\nok\n</tool_response><|im_end|>\n"
        "<|im_start|>assistant\n"
        THINK_OPEN "\n\n" THINK_CLOSE "\n\n<tool_call>\nx\n</tool_call><|im_end|>\n"
        "<|im_start|>user\n<tool_response>\nok2\n</tool_response><|im_end|>\n"
        "<|im_start|>assistant\n"
        THINK_OPEN "\n\n" THINK_CLOSE "\n\n"
        "done<|im_end|>\n"
        "<|im_start|>user\nnext<|im_end|>\n"
        "<|im_start|>assistant\n"
        THINK_OPEN "\n\n" THINK_CLOSE "\n\n";
    h = think_strip_empty_history_blocks(transcript);
    is_true("canon: user text kept", h && strstr(h, "hello " THINK_OPEN "\n\n" THINK_CLOSE "\n\n<|im_end|>"));
    is_true("canon: reply block stripped",
            h && strstr(h, "<|im_start|>assistant\nfirst<|im_end|>"));
    is_true("canon: tool call block stripped",
            h && strstr(h, "<|im_start|>assistant\n<tool_call>\nx\n</tool_call><|im_end|>"));
    is_true("canon: reply block stripped",
            h && strstr(h, "<|im_start|>assistant\ndone<|im_end|>"));
    is_true("canon: trailing generation header kept",
            h && strstr(h, "next<|im_end|>\n<|im_start|>assistant\n"
                            THINK_OPEN "\n\n" THINK_CLOSE "\n\n"));
    free(h);
    h = think_strip_empty_history_blocks(
        "<|im_start|>assistant\n" THINK_OPEN "reason" THINK_CLOSE "\n\n"
        "answer<|im_end|>\n");
    eq_str("canon: non-empty reasoning kept", h,
           "<|im_start|>assistant\n" THINK_OPEN "reason" THINK_CLOSE "\n\n"
           "answer<|im_end|>\n");
    free(h);
    h = think_strip_empty_history_blocks(NULL);
    eq_str("canon: null", h, ""); free(h);

    printf("test_think: %d/%d checks\n", checks - fails, checks);
    return fails ? 1 : 0;
}
