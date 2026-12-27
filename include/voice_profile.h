// voice_profile.h — private speaker enrolment book for voice access control.
//
// Each entry is a named, L2-normalised CAM++ embedding (one or more prints per
// person). The book lives in ~/.local/share/kepler/voices/reference.json with
// mode 0600 (KEPLER_VOICE_PROFILE overrides the file path for tests and
// portable setups). Matching follows bormotograf: average prints per person
// into one vector, then require cosine >= threshold and a margin over the
// runner-up. Embeddings are biometric data and are never printed by the CLI.
#ifndef KLLM_VOICE_PROFILE_H
#define KLLM_VOICE_PROFILE_H

#include <stddef.h>

#define VP_NAME_MAX 61

typedef struct VoiceBook VoiceBook;

// Path of the reference file (env override, else app data dir).
const char *voice_profile_path(void);

// Load the book; a missing file yields an empty book (not an error). Returns
// NULL with err filled only when the file exists but cannot be parsed.
VoiceBook *voice_book_load(char *err, size_t cap);
void voice_book_free(VoiceBook *b);

// Append one normalised print for `name`. The vector is copied and
// re-normalised. Returns 0, or -1 with err filled (bad name/vector, limits).
int voice_book_add(VoiceBook *b, const char *name, const float *vec, int dim,
                   char *err, size_t cap);

// Remove every print of `name`. Returns 1 when something was removed, 0 when
// the name was unknown.
int voice_book_forget(VoiceBook *b, const char *name);

// Save atomically with mode 0600 (creates the parent directory). Returns 0 or
// -1 with err filled.
int voice_book_save(const VoiceBook *b, char *err, size_t cap);

int voice_book_count(const VoiceBook *b);              // stored prints
const char *voice_book_name(const VoiceBook *b, int i);
const float *voice_book_vec(const VoiceBook *b, int i, int *dim);

int voice_book_unique_count(const VoiceBook *b);       // distinct people
const char *voice_book_unique_name(const VoiceBook *b, int u);
int voice_book_unique_prints(const VoiceBook *b, int u);

// Best matching person (unique index) with cosine >= threshold and margin
// over the runner-up >= margin, else -1. A zero/empty vector never matches.
int voice_book_identify(const VoiceBook *b, const float *vec, int dim,
                        float threshold, float margin);

// 1 when name is acceptable to store (1..60 bytes, printable, no ':', '"',
// '\\', '[', ']', control characters).
int voice_profile_valid_name(const char *name);

#endif // KLLM_VOICE_PROFILE_H
