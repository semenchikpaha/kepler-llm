// chat_sidecars.h — daemon-proxied sidecars of the main chat journal.
//
// Core module used by runtime_snap.c (and wrapped by session_log.c) so the
// libkepler core can save/load KV snapshots through `kepler daemon` without
// depending on the frontend journal code.
#ifndef KLLM_CHAT_SIDECARS_H
#define KLLM_CHAT_SIDECARS_H

#include <stddef.h>

// Resolve the configured main chat journal path
// (KLLM_CHAT_MAIN_JOURNAL, else <app data>/kepler/sessions/chat-main.jsonl).
int chat_main_journal_path(char *out, size_t cap);

// Resolve the shared tabs registry path (KEPLER_TABS_DIR or
// <sessions dir>/tabs.state). The daemon owns this file beside the main
// journal so tabs persist without the client holding the passphrase.
int chat_tabs_state_path(char *out, size_t cap);

// Local-mode switch shared with session_log.c: while set, sidecar and
// journal operations bypass the daemon socket and hit the local files.
void slog_set_local_mode(int on);
int slog_local_mode(void);

// Read/write/remove a sidecar of the main journal (.kv, .queue, .park,
// .allow, .deny). Routed through the daemon socket when reachable; falls back
// to the direct at-rest file path when no daemon runs. Return values match
// kl_atrest_read_file / kl_atrest_write_file (read returns -2 when the blob
// exceeds `max`).
int chat_sidecar_read(const char *path, size_t max, char **out, size_t *len);
int chat_sidecar_write(const char *path, const char *data, size_t len);
int chat_sidecar_remove(const char *path);

#endif // KLLM_CHAT_SIDECARS_H
