// daemon_chat_state.h — chat journal/state socket served by `kepler daemon`.
//
// The main daemon owns the persistent main chat journal (`chat-main.jsonl`),
// its metadata and compaction sidecar. Clients talk to this local socket
// instead of opening the files directly, so an at-rest passphrase unlocked in
// the daemon never has to be known by `chat`, `chatd` or voice clients.
#ifndef KLLM_DAEMON_CHAT_STATE_H
#define KLLM_DAEMON_CHAT_STATE_H

#include <stddef.h>

typedef struct DaemonChatState DaemonChatState;

// Bind the local control socket and get ready to serve chat-state requests.
// Returns NULL with `err` filled when another live daemon already owns the
// path or the socket cannot be created. `sock_path` may be NULL/empty to use
// the default resolved path.
DaemonChatState *daemon_chat_state_start(const char *sock_path,
                                         char *err, size_t errcap);

// Wait up to `timeout_ms` for one request and serve every queued connection.
// A timeout of 0 only serves connections already ready. Safe to call from the
// daemon's main loop and from its sleep helper.
void daemon_chat_state_poll(DaemonChatState *s, int timeout_ms);

// Close the listener, unlink the socket path and release the journal handle.
void daemon_chat_state_stop(DaemonChatState *s);

const char *daemon_chat_state_path(const DaemonChatState *s);

#endif // KLLM_DAEMON_CHAT_STATE_H
