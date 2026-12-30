#ifndef THINK_H
#define THINK_H
#include <stddef.h>

// Tags are hex-escaped: 7 opening bytes, 8 closing bytes.
#define THINK_OPEN  "\x3cthink\x3e"
#define THINK_CLOSE "\x3c/think\x3e"

int  think_is_open(const char *s, int len);
int  think_is_close(const char *s, int len);

// Split generated text into reasoning + answer.
// A closing tag always splits. Without one: assume_open=0 means the whole text
// is the answer; assume_open=1 (the prompt already opened a reasoning block)
// means the whole text is reasoning and the answer is empty.
void think_split_final(const char *resp, char **thinking, char **content);
void think_split_final_ex(const char *resp, int assume_open,
                          char **thinking, char **content);

// Strip reasoning from a history message: keep the text after the last closing
// tag; if a block was opened but never closed, drop its tail.
char *think_strip_history(const char *s);

// Canonicalize a ChatML transcript for no-think Qwen prompts: every complete
// assistant turn must drop the generation prompt's exact empty think block
// (THINK_OPEN "\n\n" THINK_CLOSE "\n\n"), while a trailing generation
// header with no closing <|im_end|> keeps it. Non-empty blocks and user text
// are left untouched.
char *think_strip_empty_history_blocks(const char *s);

#endif
