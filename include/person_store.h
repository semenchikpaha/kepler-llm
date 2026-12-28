// person_store.h — shared person profiles linking face, voice, memory and graph.
//
// One record per person with a stable person_id (p-xxxxxxxxxxxx), name, role
// (owner/member/guest), status (confirmed/provisional), aliases, notes and
// first/last contact timestamps. Face and voice books keep their embeddings
// and carry the same person_id, so renaming/merging/forgetting is one operation
// across books, memory and presence.
//
// The store lives in ~/.local/share/kepler/persons/persons.json with mode
// 0600 (KEPLER_PERSONS_FILE overrides the path for tests and portable setups).
#ifndef KLLM_PERSON_STORE_H
#define KLLM_PERSON_STORE_H

#include <stddef.h>

#define PERSON_ID_MAX 24
#define PERSON_NAME_MAX 64
#define PERSON_ROLE_MAX 16
#define PERSON_STATUS_MAX 16
#define PERSON_ALIAS_MAX 8
#define PERSON_NOTES_MAX 512
#define PERSON_MAX 128

typedef struct {
    char id[PERSON_ID_MAX];
    char name[PERSON_NAME_MAX];
    char role[PERSON_ROLE_MAX];
    char status[PERSON_STATUS_MAX];
    char aliases[PERSON_ALIAS_MAX][PERSON_NAME_MAX];
    int nalias;
    char notes[PERSON_NOTES_MAX];
    long long first_seen;
    long long last_seen;
} PersonRecord;

typedef struct PersonBook PersonBook;

// Path of the persons file (env override, else app data dir).
const char *person_store_path(void);

// Load the store; a missing file yields an empty store (not an error). Returns
// NULL with err filled only when the file exists but cannot be parsed.
PersonBook *person_store_load(char *err, size_t cap);
void person_store_free(PersonBook *b);

// Save atomically with mode 0600 (creates the parent directory).
int person_store_save(const PersonBook *b, char *err, size_t cap);

int person_store_count(const PersonBook *b);
const PersonRecord *person_store_at(const PersonBook *b, int i);

// Validate a person name/id: 1..60 printable UTF-8 bytes without control
// characters, ':', '"', '\\', '[' or ']'.
int person_valid_name(const char *name);
int person_valid_id(const char *id);

// Find by id (exact) or by name/alias (case-insensitive). NULL when absent.
const PersonRecord *person_find(const PersonBook *b, const char *name_or_id);
// Look up a person id for a name/alias. Returns 1 and copies the id when found,
// 0 otherwise. `out` is set to "" when not found.
int person_lookup_id(const PersonBook *b, const char *name, char *out,
                     size_t cap);

// Ensure a record exists for `name`. New records get the next free id, role
// (default "member", first person "owner" when role is empty), status (default
// "provisional" for guest-N/guest, else "confirmed") and first_seen=now.
// Existing records keep their id; explicit non-empty role/status update them.
PersonRecord *person_ensure(PersonBook *b, const char *name, const char *role,
                            const char *status);

int person_set_role(PersonBook *b, const char *name_or_id, const char *role,
                    char *err, size_t cap);
int person_set_status(PersonBook *b, const char *name_or_id,
                      const char *status, char *err, size_t cap);
int person_set_notes(PersonBook *b, const char *name_or_id, const char *notes,
                     char *err, size_t cap);
int person_add_alias(PersonBook *b, const char *name_or_id,
                     const char *alias, char *err, size_t cap);
int person_touch(PersonBook *b, const char *name_or_id);

// Sync person records with the face and voice books, attach their person_id,
// and backfill person ids in memory entries. Does not create or save a store
// when everything is empty. Returns 0 or -1 with err filled.
int person_store_sync(char *err, size_t cap);

// Merge `from` into `to` across person store, face/voice books, memory and
// presence. `from` becomes an alias of `to` and its templates/facts move.
int person_store_merge(const char *from, const char *to, char *err,
                       size_t cap);

// Forget a person everywhere: person record, face/voice templates, speaker
// memories and presence snapshot. Returns 0 or -1 with err filled;
// `removed_out` receives the count of removed person/components.
int person_store_forget(const char *name_or_id, int *removed_out, char *err,
                        size_t cap);

// Compact profile text for prompts (caller frees). Returns an allocated empty
// string when the person is not found.
char *person_prompt_line(const PersonBook *b, const char *name_or_id);
char *person_brief_line(const PersonBook *b, const char *name_or_id);

// Read-only lookup for memory saves: loads the store and returns 1 when the
// speaker maps to a person, 0 otherwise. Never writes the store.
int person_store_id_for_name(const char *name, char *out, size_t cap);

#endif // KLLM_PERSON_STORE_H
