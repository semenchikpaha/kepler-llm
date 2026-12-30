// kl_crypto.h — optional at-rest encryption for private local stores.
//
// Encrypted files use a self-describing ASCII envelope ("KEPLER-ATREST-V1")
// with PBKDF2-HMAC-SHA256 key derivation and ChaCha20-Poly1305 AEAD. The
// passphrase is never stored on disk; it comes from KEPLER_ATREST_PASSPHRASE,
// a 0600 KEPLER_ATREST_PASSPHRASE_FILE, an interactive no-echo terminal
// prompt, or a registered voice prompt (hands-free chat). Without the
// passphrase an encrypted store cannot be read.
#ifndef KLLM_KL_CRYPTO_H
#define KLLM_KL_CRYPTO_H

#include <stddef.h>

// Average envelope overhead bound for a plaintext up to `plain_max` bytes:
// base64 expansion + fixed header + final newline.
#define KL_ATREST_FILE_MAX(plain_max) ((plain_max) + (plain_max) / 2 + 4096)

// Self-check of the crypto primitives against published test vectors
// (PBKDF2-HMAC-SHA256 and RFC 8439 ChaCha20-Poly1305). Returns 0 when OK,
// -1 with an error message otherwise.
int kl_crypto_selftest(char *err, size_t cap);

// 1 when data begins with the at-rest file envelope prefix.
int kl_atrest_is_envelope(const void *data, size_t len);

// Per-line at-rest codec for append-only JSONL journals and escaped-line
// sidecars. Each encrypted line is self-describing and ends with '\n', so a
// journal keeps O(1) appends, byte offsets and torn-tail recovery while every
// record is independently authenticated. Lines share the salt/iteration count
// of the first encrypted record in the same file (derived key is cached).
// Average output bound: 1.5x + 512 bytes per line.
#define KL_ATREST_LINE_MAX(plain_max) ((plain_max) + (plain_max) / 2 + 512)
int kl_atrest_line_is_envelope(const char *line, size_t len);
int kl_atrest_line_encrypt(const char *path, const char *template_line,
                           size_t template_len, const void *plain, size_t len,
                           char **out, size_t *out_len, char *err, size_t cap);
// Decrypt one line record. Plaintext lines are copied unchanged with
// *was_encrypted=0; encrypted lines return the plaintext without the trailing
// newline. *out is NUL-terminated and malloc'd.
int kl_atrest_line_decode(const char *path, const char *line, size_t len,
                          char **out, size_t *out_len, int *was_encrypted,
                          char *err, size_t cap);

// 1 when a passphrase was supplied explicitly via environment/file.
int kl_atrest_explicit_configured(void);

// Optional audio/voice channel for interactive passphrase prompts (e.g.
// hands-free chat). The callback speaks/asks `prompt`, records the user's
// spoken answer and returns it in `out` without a trailing newline.
// Return 0 on success, -2 when the audio channel is unavailable (the library
// may fall back to a terminal prompt), or any other non-zero value to abort.
typedef enum {
    KL_ATREST_VOICE_UNLOCK = 0,  // existing store: ask once for the passphrase
    KL_ATREST_VOICE_NEW = 1,     // new passphrase: first utterance
    KL_ATREST_VOICE_REPEAT = 2   // new passphrase: confirmation utterance
} KlAtrestVoiceKind;

typedef int (*KlAtrestVoicePromptFn)(KlAtrestVoiceKind kind,
                                     const char *prompt,
                                     char *out, size_t cap, void *ctx);

// Install (or clear with fn == NULL) the process-wide voice prompt callback.
// When set, passphrase prompts use it before a terminal; confirmation of a
// new passphrase is required on whichever channel is used.
void kl_atrest_set_voice_prompt(KlAtrestVoicePromptFn fn, void *ctx);

// Prepare a new passphrase for encryption: use KEPLER_ATREST_PASSPHRASE /
// KEPLER_ATREST_PASSPHRASE_FILE when present, otherwise prompt twice on the
// registered voice channel or a terminal (minimum 8 bytes) and keep it in
// this thread for the process. Returns 0 or -1 with err filled.
int kl_atrest_prompt_new(char *err, size_t cap);

// Unlock an existing encrypted store: use an explicit env/file passphrase or
// prompt once on the registered voice channel / a terminal, and keep it in
// this thread for the process. Returns 0 or -1 with err filled.
int kl_atrest_unlock(char *err, size_t cap);

// Wipe the in-process passphrase and derived-key cache (tests, CLI exit).
void kl_atrest_clear_session(void);

// 1 when a write to `path` should be encrypted: an explicit/session
// passphrase is active, or `path` already holds an envelope.
int kl_atrest_should_encrypt(const char *path);

// 1 if an existing file starts with the envelope prefix, 0 if plaintext or
// missing, -1 on read error.
int kl_atrest_file_is_encrypted(const char *path);

// Decode data loaded from `path`. Plaintext input is copied unchanged; an
// envelope is authenticated and decrypted (prompting for the passphrase when
// needed). *out is malloc'd and NUL-terminated; *was_encrypted is optional.
int kl_atrest_decode(const char *path, const void *in, size_t len,
                     char **out, size_t *out_len, int *was_encrypted,
                     char *err, size_t cap);

// Encrypt plaintext into a fresh envelope for `path`. Requires an explicit or
// session passphrase. *out is malloc'd and NUL-terminated.
int kl_atrest_encrypt(const char *path, const void *plain, size_t len,
                      char **out, size_t *out_len, char *err, size_t cap);

// Read a store file, transparently decrypting an envelope. Mirrors
// kl_file_read_all return values (0, -2 missing, -1 error) and enforces
// plain_max on the decoded payload.
int kl_atrest_read_file(const char *path, size_t plain_max, int nofollow,
                        char **out, size_t *len, char *err, size_t cap);

// Write a store atomically (mode is ignored on Windows). force_mode: 0 auto
// (encrypt when should_encrypt), 1 force plaintext, 2 force encrypted.
int kl_atrest_write_file(const char *path, const void *plain, size_t len,
                         int mode, int force_mode, char *err, size_t cap);

// Convert one existing store file between plaintext and encrypted form.
// Missing files are skipped. *changed is set to 1 when bytes were rewritten.
// encrypt: 1 encrypt (already-encrypted files are verified and left as is),
// 0 decrypt (plaintext files are left as is).
int kl_atrest_convert_file(const char *path, int encrypt, size_t plain_max,
                           int *changed, char *err, size_t cap);

#endif // KLLM_KL_CRYPTO_H
