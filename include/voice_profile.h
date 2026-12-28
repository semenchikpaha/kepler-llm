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
#define VP_ROLE_MAX 16
#define VP_PERSON_MAX 24

// Speaker roles stored with the profile: "owner" is the single primary
// person (the first enrolled speaker, kept until an explicit transfer),
// "member" is another enrolled household/person, "guest" is temporary.

typedef struct VoiceBook VoiceBook;

// Path of the reference file (env override, else app data dir).
const char *voice_profile_path(void);

// Load the book; a missing file yields an empty book (not an error). Returns
// NULL with err filled only when the file exists but cannot be parsed.
VoiceBook *voice_book_load(char *err, size_t cap);
void voice_book_free(VoiceBook *b);

// Append one normalised print for `name`. The vector is copied and
// re-normalised. Returns 0, or -1 with err filled (bad name/vector, limits).
// A new person gets role "owner" when no owner exists yet, else "member".
int voice_book_add(VoiceBook *b, const char *name, const float *vec, int dim,
                   char *err, size_t cap);

// Same with an explicit role ("owner" | "member" | "guest"; NULL/empty uses
// the default above). Adding another print for an existing person keeps their
// role; enrolling a different person as "owner" while an owner exists fails
// until ownership is transferred explicitly.
int voice_book_add_role(VoiceBook *b, const char *name, const char *role,
                        const float *vec, int dim, char *err, size_t cap);

// Role of an enrolled person, or NULL when unknown.
const char *voice_book_role(const VoiceBook *b, const char *name);
// Name of the current owner (primary speaker), or NULL.
const char *voice_book_owner(const VoiceBook *b);

// Change a person's role. Setting "owner" transfers ownership from the old
// owner (explicit transfer); other roles are demoted as needed.
int voice_book_set_role(VoiceBook *b, const char *name, const char *role,
                        char *err, size_t cap);
// Explicitly hand the owner role from `from` (must be the current owner) to
// `to` (must already be enrolled).
int voice_book_transfer_owner(VoiceBook *b, const char *from, const char *to,
                              char *err, size_t cap);

// Remove every print of `name`. Returns 1 when something was removed, 0 when
// the name was unknown.
int voice_book_forget(VoiceBook *b, const char *name);

// Link to the shared person store id (empty string when not linked yet).
// The field is stored in the reference file as optional "person".
const char *voice_book_person(const VoiceBook *b, const char *name);
int voice_book_set_person(VoiceBook *b, const char *name, const char *person_id);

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
// Same, also returning the best cosine similarity (for adaptive updates).
int voice_book_identify_ex(const VoiceBook *b, const float *vec, int dim,
                           float threshold, float margin, float *score_out);

// Smoothly move one stored print of `name` towards `vec` (normalised blend,
// weight alpha in (0,1]), so the person's centroid follows gradual voice
// changes without losing the enrolled anchor. Returns 0 or -1.
int voice_book_adapt(VoiceBook *b, const char *name, const float *vec, int dim,
                     float alpha);

// ---- dialog-driven enrollment and voice memory context --------------------

// Feed one captured phrase embedding into the process-wide recent-speaker
// buffer (last VP_RECENT_MAX phrases). chat_voice.c calls this for every
// recognised speech clip; noisy/failed embeddings are ignored.
#define VP_RECENT_MAX 3
void voice_profile_note_embedding(const float *vec, int dim);
void voice_profile_reset_recent(void);

// Enroll the recent unknown speaker: average the last up to VP_RECENT_MAX
// embeddings that cluster with the newest sample (cosine >= 0.6), add them as
// a print for `name` with `role` (NULL/empty = default owner/member rule),
// save the book 0600 and clear the recent buffer. `role_out` receives the
// effective role. Returns 0, or -1 with err filled.
int voice_profile_enroll_recent(const char *name, const char *role,
                                char *role_out, size_t role_cap,
                                char *err, size_t cap);

// Adaptive centroid update in a detached background thread (loads the book,
// blends the embedding and saves under a file lock). Best-effort.
void voice_profile_adapt_async(const char *name, const float *vec, int dim,
                               float alpha);

// Provisional guest profiles. An unrecognized accepted voice is enrolled as
// "guest-N" with role "guest" right away so every speaker is heard and keeps
// a profile before they give a name. voice_profile_auto_guest returns 0 when
// a profile was created (or an existing match was found; name/role filled),
// 1 when the voice is too ambiguous to enroll a new person, -1 on error.
int voice_profile_auto_guest(const float *vec, int dim,
                             char *name_out, size_t name_cap,
                             char *role_out, size_t role_cap,
                             char *err, size_t cap);
int voice_profile_is_guest_name(const char *name);

// Promote/rename a provisional "guest-N" profile to a real name and role
// (NULL/empty role: keep owner if none exists, else member). If a profile
// with new_name already exists its prints and role are kept and the guest
// prints are merged into it. Returns 0 or -1 with err filled.
int voice_profile_promote_guest(const char *guest_name, const char *new_name,
                                const char *role,
                                char *role_out, size_t role_cap,
                                char *err, size_t cap);

// 1 and the owner name when a profile book has an owner, else 0.
int voice_profile_owner_name(char *out, size_t cap);

// Load, transfer ownership from `from` to `to`, save. Returns 0 or -1.
int voice_profile_transfer_owner(const char *from, const char *to,
                                 char *err, size_t cap);

// 1 when name is acceptable to store (1..60 bytes, printable, no ':', '"',
// '\\', '[', ']', control characters).
int voice_profile_valid_name(const char *name);

#endif // KLLM_VOICE_PROFILE_H
