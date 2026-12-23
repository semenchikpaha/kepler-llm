// memory_backend.h — public ABI for optional long-term-memory storage plugins.
//
// The built-in backend remains the private JSONL file (memory.jsonl). Setting
// KEPLER_MEMORY_BACKEND to the path of a shared object (or a bare name resolved
// by the dynamic loader / KEPLER_MEMORY_PLUGIN_DIR) routes loads and saves
// through this ABI instead. Plugins are optional: the core never links against
// SQLite or any other database library, it only dlopen()s a plugin on demand.
//
// A plugin exports:
//
//   int kepler_memory_backend_init(const char *dir,
//                                  KeplerMemoryBackend *out, char **err);
//
// `dir` is the resolved memory directory (KEPLER_MEMORY_DIR or the XDG/HOME
// default). On success the plugin fills `out`, returns 0 and sets *err = NULL.
// On failure it returns -1 and may set *err to a malloc'd message (the core
// frees it with free()); if *err is left NULL the core reports a generic
// load/init error.
//
// Data crosses the boundary as canonical JSONL records (exactly the lines of
// memory.jsonl, each terminated by '\n'). The core keeps validation, expiry,
// size/entry limits, versions, history, search ranking and embeddings, so a
// storage plugin only has to persist and return this byte stream faithfully.
// load() must allocate *data with malloc() when *len > 0 (the core frees it);
// an empty store returns 0 with *data = NULL and *len = 0. save() receives the
// complete new stream and should apply it atomically (e.g. one transaction).
// Strings returned by location() must stay valid until close().
//
// Loading a plugin executes its code in the kepler process; only point
// KEPLER_MEMORY_BACKEND at trusted local libraries.
#ifndef KEPLER_MEMORY_BACKEND_H
#define KEPLER_MEMORY_BACKEND_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KEPLER_MEMORY_BACKEND_ABI 1u
#define KEPLER_MEMORY_BACKEND_SYMBOL "kepler_memory_backend_init"

typedef struct KeplerMemoryBackend {
    unsigned abi_version;  // must be KEPLER_MEMORY_BACKEND_ABI
    const char *name;      // short backend name, e.g. "sqlite"
    void *priv;            // plugin-owned state
    int (*load)(struct KeplerMemoryBackend *self, char **data, size_t *len,
                char **err);
    int (*save)(struct KeplerMemoryBackend *self, const char *data, size_t len,
                char **err);
    const char *(*location)(struct KeplerMemoryBackend *self);  // optional
    void (*close)(struct KeplerMemoryBackend *self);
} KeplerMemoryBackend;

typedef int (*kepler_memory_backend_init_fn)(const char *dir,
                                             KeplerMemoryBackend *out,
                                             char **err);

#ifdef __cplusplus
}
#endif

#endif
