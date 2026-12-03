// jsongram.h — incremental byte-level JSON grammar for constrained sampling.
//
// The sampler asks "can this token's bytes extend the current prefix without
// leaving the JSON language?" by copying the (small, POD) state and feeding the
// bytes. The state is never mutated by a rejected token, so masking is exact:
// every allowed token keeps the output inside valid JSON by construction.
#ifndef KLLM_JSONGRAM_H
#define KLLM_JSONGRAM_H

#include <stddef.h>

typedef struct {
    unsigned char st;      // state machine node
    unsigned char depth;   // open containers
    unsigned char num;     // number sub-state
    unsigned char uesc;    // remaining hex digits after \u
    unsigned char lit;     // progress inside a literal
    unsigned char key;     // current string is an object key
    const char   *lp;      // literal being matched ("true"/"false"/"null")
    unsigned char root_obj;// root may only be an object or array
    unsigned char stack[32];
} JsonGram;

enum {
    JG_VALUE = 0, JG_ARR0, JG_OBJ0, JG_KEY, JG_COLON,
    JG_AFTER, JG_STR, JG_ESC, JG_UESC, JG_NUM, JG_LIT, JG_DONE
};

void jgram_reset(JsonGram *g);
// Same, but the top-level value must be an object or an array. This is the
// useful mode for format:"json": a bare number or string is valid JSON but is
// never what a structured-output caller wants.
void jgram_reset_object(JsonGram *g);
// Feed n bytes. Returns 0 if the prefix is still valid JSON, -1 otherwise.
// On -1 the state is unspecified; callers always feed a copy.
int  jgram_feed(JsonGram *g, const unsigned char *b, int n);
// Could byte `c` be the next byte? Used to prune the vocabulary by first byte.
int  jgram_can_byte(const JsonGram *g, int c);
// 1 when a complete top-level JSON value has been produced.
int  jgram_complete(const JsonGram *g);
// Whitespace bytes are allowed everywhere outside strings/numbers/literals.
int  jgram_is_space(int c);

#endif
