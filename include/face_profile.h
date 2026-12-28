// face_profile.h — private face-enrolment book for presence-aware butler.
//
// Each entry is a named, L2-normalised SFace embedding (one or more prints
// per person). The book lives in ~/.local/share/kepler/faces/reference.json
// with mode 0600 (KEPLER_FACE_PROFILE overrides the path for tests and
// portable setups). Names and roles mirror the voice book: "owner" is the
// single primary person, "member" another enrolled person, "guest" temporary.
//
// Face enrolment is explicit: the perception worker never adds persistent
// profiles on its own. Embeddings are biometric data and are never printed
// by the CLI. A face match is a presence hint, not authorisation: owner-only
// actions still require the speaker's voice or explicit user action.
#ifndef KLLM_FACE_PROFILE_H
#define KLLM_FACE_PROFILE_H

#include <stddef.h>

#define FACE_NAME_MAX 61
#define FACE_ROLE_MAX 16
#define FACE_PERSON_MAX 24

// Default SFace cosine threshold (OpenCV Zoo demo) and margin between the
// best and runner-up person. Calibrate per deployment; stored in the book
// only by callers that pass explicit values.
#define FACE_COSINE_THRESHOLD_DEFAULT 0.363f
#define FACE_COSINE_MARGIN_DEFAULT 0.05f

typedef struct FaceBook FaceBook;

// Path of the reference file (env override, else app data dir).
const char *face_profile_path(void);

// Load the book; a missing file yields an empty book (not an error). Returns
// NULL with err filled only when the file exists but cannot be parsed.
FaceBook *face_book_load(char *err, size_t cap);
void face_book_free(FaceBook *b);

// Append one normalised print for `name`. The vector is copied and
// re-normalised. Returns 0, or -1 with err filled (bad name/vector, limits,
// dimension mismatch). A new person gets role "owner" when no owner exists
// yet, else "member".
int face_book_add(FaceBook *b, const char *name, const float *vec, int dim,
                  char *err, size_t cap);

// Same with an explicit role ("owner" | "member" | "guest"; NULL/empty uses
// the default above). Adding another print for an existing person keeps the
// role; enrolling a different person as "owner" while an owner exists fails
// until ownership is transferred explicitly.
int face_book_add_role(FaceBook *b, const char *name, const char *role,
                       const float *vec, int dim, char *err, size_t cap);

// Role of an enrolled person, or NULL when unknown.
const char *face_book_role(const FaceBook *b, const char *name);
// Name of the current owner (primary person), or NULL.
const char *face_book_owner(const FaceBook *b);

// Change a person's role. Setting "owner" transfers ownership from the old
// owner (explicit transfer); other roles are demoted as needed.
int face_book_set_role(FaceBook *b, const char *name, const char *role,
                       char *err, size_t cap);
// Explicitly hand the owner role from `from` (must be the current owner) to
// `to` (must already be enrolled).
int face_book_transfer_owner(FaceBook *b, const char *from, const char *to,
                             char *err, size_t cap);

// Remove every print of `name`. Returns 1 when something was removed, 0 when
// the name was unknown.
int face_book_forget(FaceBook *b, const char *name);

// Link to the shared person store id (empty string when not linked yet).
// The field is stored in the reference file as optional "person".
const char *face_book_person(const FaceBook *b, const char *name);
int face_book_set_person(FaceBook *b, const char *name, const char *person_id);

// Save atomically with mode 0600 (creates the parent directory). Returns 0 or
// -1 with err filled.
int face_book_save(const FaceBook *b, char *err, size_t cap);

int face_book_count(const FaceBook *b);              // stored prints
const char *face_book_name(const FaceBook *b, int i);
const float *face_book_vec(const FaceBook *b, int i, int *dim);

int face_book_unique_count(const FaceBook *b);       // distinct people
const char *face_book_unique_name(const FaceBook *b, int u);
int face_book_unique_prints(const FaceBook *b, int u);

// Best matching person (unique index) with cosine >= threshold and margin
// over the runner-up >= margin, else -1. A zero/empty vector never matches.
int face_book_identify(const FaceBook *b, const float *vec, int dim,
                       float threshold, float margin);
// Same, also returning the best cosine similarity.
int face_book_identify_ex(const FaceBook *b, const float *vec, int dim,
                          float threshold, float margin, float *score_out);

#endif // KLLM_FACE_PROFILE_H
