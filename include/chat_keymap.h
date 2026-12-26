// chat_keymap.h — layered key bindings for the terminal UI.
//
// A Keymap is a small registry of named bindings grouped into focus-scoped
// layers with priorities. Lookups consider only layers active for the current
// scope mask, so the same key can mean different things in the input line, the
// palette, a panel or a modal dialog without a chain of if-statements in every
// screen. Bindings are key sequences (a single key or a leader-style chord),
// and an unfinished sequence stays pending until the next key arrives or the
// configured timeout expires.
#ifndef CHAT_KEYMAP_H
#define CHAT_KEYMAP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t code;      // Unicode code point, ASCII byte or KM_K_* below
    uint8_t mods;       // KM_MOD_*
} KmKey;

enum {
    KM_MOD_CTRL  = 1u << 0,
    KM_MOD_ALT   = 1u << 1,
    KM_MOD_SHIFT = 1u << 2,
    KM_MOD_SUPER = 1u << 3
};

// Special key codes start above the Unicode range.
enum {
    KM_K_ESC = 0x110000u,
    KM_K_ENTER,
    KM_K_TAB,
    KM_K_BACKSPACE,
    KM_K_DELETE,
    KM_K_INSERT,
    KM_K_UP,
    KM_K_DOWN,
    KM_K_LEFT,
    KM_K_RIGHT,
    KM_K_HOME,
    KM_K_END,
    KM_K_PGUP,
    KM_K_PGDN,
    KM_K_F1,  KM_K_F2,  KM_K_F3,  KM_K_F4,
    KM_K_F5,  KM_K_F6,  KM_K_F7,  KM_K_F8,
    KM_K_F9,  KM_K_F10, KM_K_F11, KM_K_F12
};

// Focus scopes. A layer attached to a scope is active while that scope is in
// the active mask. KM_SCOPE_GLOBAL is always active; KM_SCOPE_ANY matches all.
enum {
    KM_SCOPE_GLOBAL   = 1u << 0,
    KM_SCOPE_INPUT    = 1u << 1,
    KM_SCOPE_PALETTE  = 1u << 2,
    KM_SCOPE_PANEL    = 1u << 3,
    KM_SCOPE_SETTINGS = 1u << 4,
    KM_SCOPE_MENU     = 1u << 5,
    KM_SCOPE_APPROVAL = 1u << 6,
    KM_SCOPE_ANY      = 0xffffffffu
};

// Feed results.
enum {
    KM_RESULT_NONE = 0,     // no binding matched (caller keeps its own fallback)
    KM_RESULT_BOUND = 1,    // action resolved
    KM_RESULT_PENDING = 2   // prefix of a longer binding, waiting for more keys
};

// Writer callback for km_describe(). Called once per diagnostic line.
typedef void (*KmWriteFn)(void *ud, const char *text);

typedef struct Keymap Keymap;

static inline KmKey km_make_key(uint32_t code, unsigned mods) {
    KmKey k;
    k.code = code;
    k.mods = (uint8_t)mods;
    return k;
}

Keymap *km_new(void);
void    km_free(Keymap *km);

// ---- layers ---------------------------------------------------------------
// Register a layer and return its index (used by km_bind*), or -1 on error.
int  km_add_layer(Keymap *km, const char *name, uint32_t scopes, int priority);
int  km_find_layer(const Keymap *km, const char *name);

// ---- bindings -------------------------------------------------------------
// `layer` is an index from km_add_layer(). `action_name` is optional and only
// used by diagnostics. Returns 0 on success, -1 on error (bad layer, key count,
// duplicate sequence in the same layer or full table).
int  km_bind(Keymap *km, int layer, int action, KmKey key);
int  km_bind_named(Keymap *km, int layer, int action, const char *action_name,
                   KmKey key);
int  km_bind_seq(Keymap *km, int layer, int action, const KmKey *keys,
                 size_t nkeys);
int  km_bind_seq_named(Keymap *km, int layer, int action,
                       const char *action_name, const KmKey *keys, size_t nkeys);
int  km_bind_leader(Keymap *km, int layer, int action, KmKey key);
int  km_bind_leader_named(Keymap *km, int layer, int action,
                          const char *action_name, KmKey key);

// ---- state ----------------------------------------------------------------
void     km_set_scope(Keymap *km, uint32_t scopes);
uint32_t km_scope(const Keymap *km);
int      km_set_timeout(Keymap *km, int timeout_ms);
int      km_set_leader(Keymap *km, KmKey leader);
int      km_has_leader(const Keymap *km);
KmKey    km_leader(const Keymap *km);
void     km_reset(Keymap *km);

// Feed one key at `now_ms` (monotonic milliseconds). On KM_RESULT_BOUND the
// bound action is stored in *action when action is non-NULL. A key that does
// not start any active binding returns KM_RESULT_NONE and is left to the
// caller. A key that does not continue a pending sequence aborts the pending
// prefix and is matched again on its own, so unbound keys still reach the
// caller and an accidental leader press does not swallow the next character.
// A pending prefix that expires before the next key is dropped; use km_tick()
// to obtain the shorter binding of a prefix that was itself complete.
int km_feed(Keymap *km, KmKey key, uint64_t now_ms, int *action);

// Expire a pending sequence if its deadline passed. Returns KM_RESULT_BOUND
// when the pending prefix itself was a complete binding (shorter mapping won
// after timeout), KM_RESULT_PENDING while it is still waiting, KM_RESULT_NONE
// otherwise. Call after waiting until km_pending_deadline().
int km_tick(Keymap *km, uint64_t now_ms, int *action);

int      km_pending(const Keymap *km);
uint64_t km_pending_deadline(const Keymap *km);
size_t   km_pending_keys(const Keymap *km, KmKey *out, size_t cap);

// Pure lookup without touching pending state. Returns 1 when the exact
// sequence resolves to a binding for `scopes`, 0 otherwise.
int km_lookup(const Keymap *km, uint32_t scopes, const KmKey *keys,
              size_t nkeys, int *action, char *action_name,
              size_t action_name_cap);

// ---- diagnostics ----------------------------------------------------------
// Human-readable key name ("ctrl+p", "shift+tab", "esc", "f5", ...).
size_t km_key_name(KmKey key, char *buf, size_t cap);
// Emit the active layer table for `scopes`, marking shadowed bindings.
int km_describe(const Keymap *km, uint32_t scopes, KmWriteFn write, void *ud);
// Same, into a caller buffer. Returns the bytes that would be written
// (excluding the trailing NUL) and always NUL-terminates when cap > 0.
size_t km_describe_buf(const Keymap *km, uint32_t scopes, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
