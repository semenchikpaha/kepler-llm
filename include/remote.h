// remote.h — talk to a llama.cpp server or an OpenAI-compatible cloud gateway.
//
// The chat frontend still owns the prompt, the agent loop, tools and the
// terminal UI. A remote engine only supplies tokens: /props for the context
// size, /tokenize for exact counts and /completion for a raw ChatML stream.
#ifndef REMOTE_H
#define REMOTE_H

#include <signal.h>
#include <stddef.h>
#include <stdint.h>

typedef struct Remote Remote;

// Generation checks this flag between socket reads. The frontend points it at
// its Ctrl-C handler state; passing NULL disables the check.
void remote_set_interrupt(volatile sig_atomic_t *flag);

typedef struct {
    char url[256];
    char model[512];
    int  ctx;
} RemoteInfo;

// Streaming callback: return nonzero to abort generation.
typedef int (*RemoteSink)(void *ud, const char *piece, size_t n);

// Probe one engine URL (llama://host:port) or cloud://MODEL handle.
int remote_probe(const char *url, RemoteInfo *out, char *err, size_t errcap);

// Probe localhost llama.cpp ports plus models from the OFM gateway.
int remote_scan(RemoteInfo *out, int max);

Remote *remote_open(const char *url, char *err, size_t errcap);
void remote_close(Remote *r);
const char *remote_url(const Remote *r);
const char *remote_model(const Remote *r);
int remote_ctx(const Remote *r);
int remote_pos(const Remote *r);
void remote_reset(Remote *r);

// Replace the transcript that is resent as a prompt. Used after compaction
// or a /reset. Returns the token count, or -1.
int remote_set_history(Remote *r, const char *prompt);
// Drop the empty no-think generation block from historical assistant turns in
// the stored transcript. Call at a real user-turn boundary, before appending
// the next prompt chunk; active tool-call turns keep their block.
void remote_canonicalize_history(Remote *r);
// Replace inline RT_IMG markers already stored in the remote transcript with a
// short text placeholder. Between turns this keeps old images out of later
// prompts (and out of the server's vision prefill), while tool rounds inside
// one turn still keep the marker until the next user turn.
void remote_scrub_images(Remote *r);
int remote_token_count(Remote *r, const char *text);
// Exact token ids for `text` (llama:// engines; -1 for cloud). Fills *ids
// (caller frees) and updates the engine's EOS id seen in /tokenize.
int remote_tokenize(Remote *r, const char *text, int **ids, int *n);
int remote_eos(const Remote *r);
// KV snapshots of the active engine model, stored server-side at `path`
// (inside the engine's kepler sessions directory). Save writes the current
// KV state; load restores a prefix verified against ids[0..nids), prefills
// the tail and reports how many tokens came from the snapshot.
int remote_snapshot_save(Remote *r, const char *path, int *tokens,
                         char *err, size_t errcap);
int remote_snapshot_load(Remote *r, const char *path, const int *ids, int nids,
                         int *snap_tokens, char *err, size_t errcap);

// Returned by remote_generate() when the caller interrupted the stream:
// Ctrl-C, Esc, a spoken stop or the sink itself asked to stop. The partial
// text already streamed is returned normally by callers that keep it.
#define REMOTE_ABORTED (-2)

// Append prompt_chunk, stream the completion through sink, then append the
// generated text and <|im_end|> to the remote transcript. `content` receives
// the full generated text (caller frees). On failure the transcript is rolled
// back to its previous state. An abort before the first output token rolls
// the prompt back as well and returns REMOTE_ABORTED, so an interrupted
// prefill never leaves an empty assistant turn in the transcript.
int remote_generate(Remote *r, const char *prompt_chunk, int npred,
                    float temp, int top_k, float top_p, float min_p,
                    float repeat_penalty, int repeat_last, uint64_t seed,
                    RemoteSink sink, void *ud,
                    char **content, int *ptok, int *gtok,
                    double *pms, double *gms, double *ttfb,
                    char *err, size_t errcap);

#endif
