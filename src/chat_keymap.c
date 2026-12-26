// chat_keymap.c — layered, focus-scoped key binding registry.
#include "chat_keymap.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KM_MAX_LAYERS   32
#define KM_MAX_BINDINGS 256
#define KM_MAX_SEQ      4
#define KM_LAYER_NAME   24
#define KM_ACTION_NAME  48
#define KM_DEFAULT_TIMEOUT_MS 1000

typedef struct {
    char name[KM_LAYER_NAME];
    uint32_t scopes;
    int priority;
} KmLayer;

typedef struct {
    int layer;
    int action;
    char action_name[KM_ACTION_NAME];
    uint8_t nkeys;
    KmKey keys[KM_MAX_SEQ];
} KmBinding;

struct Keymap {
    KmLayer layers[KM_MAX_LAYERS];
    int nlayers;
    KmBinding bindings[KM_MAX_BINDINGS];
    int nbindings;
    uint32_t scopes;
    int timeout_ms;
    int have_leader;
    KmKey leader;
    KmKey pending[KM_MAX_SEQ];
    int npending;
    int pending_action;           // -1 when the prefix has no shorter binding
    char pending_action_name[KM_ACTION_NAME];
    uint64_t pending_deadline;
};

static int key_eq(KmKey a, KmKey b) {
    return a.code == b.code && a.mods == b.mods;
}

static int seq_eq(const KmKey *a, const KmKey *b, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (!key_eq(a[i], b[i])) return 0;
    return 1;
}

static uint32_t active_mask(uint32_t scopes) {
    return scopes | KM_SCOPE_GLOBAL;
}

static int layer_active(const KmLayer *l, uint32_t scopes) {
    if (l->scopes == KM_SCOPE_ANY) return 1;
    return (l->scopes & active_mask(scopes)) != 0;
}

// Pick the winning exact binding for `seq`, and report whether any active
// longer binding also starts with that prefix. Returns the binding index or -1.
static int best_match(const Keymap *km, uint32_t scopes, const KmKey *seq,
                      size_t n, int *has_longer) {
    int best = -1;
    int longer = 0;
    for (int i = 0; i < km->nbindings; i++) {
        const KmBinding *b = &km->bindings[i];
        if (!layer_active(&km->layers[b->layer], scopes)) continue;
        if (b->nkeys < n) continue;
        if (!seq_eq(b->keys, seq, n)) continue;
        if (b->nkeys > n) {
            longer = 1;
            continue;
        }
        if (best < 0) { best = i; continue; }
        const KmBinding *cur = &km->bindings[best];
        int bp = km->layers[b->layer].priority;
        int cp = km->layers[cur->layer].priority;
        if (bp > cp || (bp == cp && i > best)) best = i;
    }
    if (has_longer) *has_longer = longer;
    return best;
}

static void clear_pending(Keymap *km) {
    km->npending = 0;
    km->pending_action = -1;
    km->pending_action_name[0] = 0;
    km->pending_deadline = 0;
}

Keymap *km_new(void) {
    Keymap *km = calloc(1, sizeof *km);
    if (!km) return NULL;
    km->timeout_ms = KM_DEFAULT_TIMEOUT_MS;
    km->pending_action = -1;
    km->scopes = KM_SCOPE_GLOBAL;
    return km;
}

void km_free(Keymap *km) {
    free(km);
}

int km_add_layer(Keymap *km, const char *name, uint32_t scopes, int priority) {
    if (!km || !name || !*name || km->nlayers >= KM_MAX_LAYERS) return -1;
    if (km_find_layer(km, name) >= 0) return -1;
    KmLayer *l = &km->layers[km->nlayers];
    memset(l, 0, sizeof *l);
    snprintf(l->name, sizeof l->name, "%s", name);
    l->scopes = scopes ? scopes : KM_SCOPE_GLOBAL;
    l->priority = priority;
    return km->nlayers++;
}

int km_find_layer(const Keymap *km, const char *name) {
    if (!km || !name) return -1;
    for (int i = 0; i < km->nlayers; i++)
        if (!strcmp(km->layers[i].name, name)) return i;
    return -1;
}

static int bind_seq(Keymap *km, int layer, int action, const char *action_name,
                    const KmKey *keys, size_t nkeys) {
    if (!km || !keys || layer < 0 || layer >= km->nlayers ||
        nkeys == 0 || nkeys > KM_MAX_SEQ || km->nbindings >= KM_MAX_BINDINGS)
        return -1;
    for (int i = 0; i < km->nbindings; i++) {
        const KmBinding *b = &km->bindings[i];
        if (b->layer != layer || b->nkeys != nkeys) continue;
        if (seq_eq(b->keys, keys, nkeys)) return -1;
    }
    KmBinding *b = &km->bindings[km->nbindings++];
    memset(b, 0, sizeof *b);
    b->layer = layer;
    b->action = action;
    snprintf(b->action_name, sizeof b->action_name, "%s",
             action_name ? action_name : "");
    b->nkeys = (uint8_t)nkeys;
    for (size_t i = 0; i < nkeys; i++) b->keys[i] = keys[i];
    return 0;
}

int km_bind(Keymap *km, int layer, int action, KmKey key) {
    return bind_seq(km, layer, action, "", &key, 1);
}

int km_bind_named(Keymap *km, int layer, int action, const char *action_name,
                  KmKey key) {
    return bind_seq(km, layer, action, action_name, &key, 1);
}

int km_bind_seq(Keymap *km, int layer, int action, const KmKey *keys,
                size_t nkeys) {
    return bind_seq(km, layer, action, "", keys, nkeys);
}

int km_bind_seq_named(Keymap *km, int layer, int action,
                      const char *action_name, const KmKey *keys, size_t nkeys) {
    return bind_seq(km, layer, action, action_name, keys, nkeys);
}

int km_bind_leader_named(Keymap *km, int layer, int action,
                         const char *action_name, KmKey key) {
    if (!km || !km->have_leader) return -1;
    KmKey seq[2] = { km->leader, key };
    return bind_seq(km, layer, action, action_name, seq, 2);
}

int km_bind_leader(Keymap *km, int layer, int action, KmKey key) {
    return km_bind_leader_named(km, layer, action, "", key);
}

void km_set_scope(Keymap *km, uint32_t scopes) {
    if (km) km->scopes = scopes;
}

uint32_t km_scope(const Keymap *km) {
    return km ? km->scopes : 0;
}

int km_set_timeout(Keymap *km, int timeout_ms) {
    if (!km || timeout_ms < 0) return -1;
    km->timeout_ms = timeout_ms;
    return 0;
}

int km_set_leader(Keymap *km, KmKey leader) {
    if (!km) return -1;
    km->leader = leader;
    km->have_leader = 1;
    return 0;
}

int km_has_leader(const Keymap *km) {
    return km && km->have_leader;
}

KmKey km_leader(const Keymap *km) {
    if (!km || !km->have_leader) return km_make_key(0, 0);
    return km->leader;
}

void km_reset(Keymap *km) {
    if (!km) return;
    clear_pending(km);
}

int km_feed(Keymap *km, KmKey key, uint64_t now_ms, int *action) {
    if (action) *action = 0;
    if (!km) return KM_RESULT_NONE;

    if (km->npending && now_ms >= km->pending_deadline)
        clear_pending(km);

    KmKey seq[KM_MAX_SEQ];
    size_t n = (size_t)km->npending;
    if (n >= KM_MAX_SEQ) {
        clear_pending(km);
        n = 0;
    }
    if (n) memcpy(seq, km->pending, n * sizeof *seq);
    for (;;) {
        seq[n] = key;
        size_t len = n + 1;
        int longer = 0;
        int exact = best_match(km, km->scopes, seq, len, &longer);
        if (exact >= 0) {
            const KmBinding *b = &km->bindings[exact];
            if (longer) {
                memcpy(km->pending, seq, len * sizeof *seq);
                km->npending = (int)len;
                km->pending_action = b->action;
                snprintf(km->pending_action_name, sizeof km->pending_action_name,
                         "%s", b->action_name);
                km->pending_deadline = now_ms + (uint64_t)km->timeout_ms;
                return KM_RESULT_PENDING;
            }
            clear_pending(km);
            if (action) *action = b->action;
            return KM_RESULT_BOUND;
        }
        if (longer && len < KM_MAX_SEQ) {
            memcpy(km->pending, seq, len * sizeof *seq);
            km->npending = (int)len;
            km->pending_action = -1;
            km->pending_action_name[0] = 0;
            km->pending_deadline = now_ms + (uint64_t)km->timeout_ms;
            return KM_RESULT_PENDING;
        }
        if (n == 0) {
            // No binding at all: leave the key to the caller.
            clear_pending(km);
            return KM_RESULT_NONE;
        }
        // The key does not continue the pending prefix: drop the prefix and
        // try it again as the first key of a fresh sequence.
        clear_pending(km);
        n = 0;
    }
}

int km_tick(Keymap *km, uint64_t now_ms, int *action) {
    if (action) *action = 0;
    if (!km || !km->npending) return KM_RESULT_NONE;
    if (now_ms < km->pending_deadline) return KM_RESULT_PENDING;
    int act = km->pending_action;
    clear_pending(km);
    if (act >= 0) {
        if (action) *action = act;
        return KM_RESULT_BOUND;
    }
    return KM_RESULT_NONE;
}

int km_pending(const Keymap *km) {
    return km ? km->npending : 0;
}

uint64_t km_pending_deadline(const Keymap *km) {
    return km && km->npending ? km->pending_deadline : 0;
}

size_t km_pending_keys(const Keymap *km, KmKey *out, size_t cap) {
    if (!km || !out || !cap) return 0;
    size_t n = km->npending < (int)cap ? (size_t)km->npending : cap;
    for (size_t i = 0; i < n; i++) out[i] = km->pending[i];
    return n;
}

static int lookup_idx(const Keymap *km, uint32_t scopes, const KmKey *keys,
                      size_t nkeys) {
    if (!km || !keys || nkeys == 0 || nkeys > KM_MAX_SEQ) return -1;
    int longer = 0;
    return best_match(km, scopes, keys, nkeys, &longer);
}

int km_lookup(const Keymap *km, uint32_t scopes, const KmKey *keys,
              size_t nkeys, int *action, char *action_name,
              size_t action_name_cap) {
    int idx = lookup_idx(km, scopes, keys, nkeys);
    if (idx < 0) {
        if (action) *action = 0;
        if (action_name && action_name_cap) action_name[0] = 0;
        return 0;
    }
    const KmBinding *b = &km->bindings[idx];
    if (action) *action = b->action;
    if (action_name && action_name_cap) {
        snprintf(action_name, action_name_cap, "%s", b->action_name);
    }
    return 1;
}

// ---- key names and diagnostics -------------------------------------------

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
} NameBuf;

static void nbuf_add(NameBuf *nb, const char *s) {
    while (*s) {
        if (nb->buf && nb->cap && nb->len + 1 < nb->cap)
            nb->buf[nb->len] = *s;
        nb->len++;
        s++;
    }
    if (nb->buf && nb->cap)
        nb->buf[nb->len < nb->cap ? nb->len : nb->cap - 1] = 0;
}

static void nbuf_addf(NameBuf *nb, const char *fmt, ...) {
    char tmp[64];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    nbuf_add(nb, tmp);
}

static const char *special_names[] = {
    "esc", "enter", "tab", "backspace", "delete", "insert",
    "up", "down", "left", "right", "home", "end",
    "pageup", "pagedown",
    "f1", "f2", "f3", "f4", "f5", "f6", "f7", "f8", "f9", "f10",
    "f11", "f12"
};

size_t km_key_name(KmKey key, char *buf, size_t cap) {
    if (cap && buf) buf[0] = 0;
    NameBuf nb = { buf, cap, 0 };
    if (key.mods & KM_MOD_CTRL) nbuf_add(&nb, "ctrl+");
    if (key.mods & KM_MOD_ALT) nbuf_add(&nb, "alt+");
    if (key.mods & KM_MOD_SHIFT) nbuf_add(&nb, "shift+");
    if (key.mods & KM_MOD_SUPER) nbuf_add(&nb, "super+");
    if (key.code >= KM_K_ESC && key.code <= KM_K_F12) {
        nbuf_add(&nb, special_names[key.code - KM_K_ESC]);
    } else if (key.code == ' ') {
        nbuf_add(&nb, "space");
    } else if (key.code > 0x20 && key.code < 0x7f) {
        char c[2] = { (char)key.code, 0 };
        nbuf_add(&nb, c);
    } else if (key.code >= 0x20 && key.code < KM_K_ESC) {
        nbuf_addf(&nb, "u+%04x", (unsigned)key.code);
    } else if (key.code) {
        nbuf_addf(&nb, "key-%u", (unsigned)key.code);
    } else {
        nbuf_add(&nb, "none");
    }
    return nb.len;
}

typedef struct {
    KmWriteFn write;
    void *ud;
} DescCtx;

static void desc_line(void *ud, const char *text) {
    DescCtx *ctx = ud;
    if (ctx->write) ctx->write(ctx->ud, text);
}

int km_describe(const Keymap *km, uint32_t scopes, KmWriteFn write, void *ud) {
    if (!km) return -1;
    DescCtx ctx = { write, ud };
    for (int li = 0; li < km->nlayers; li++) {
        const KmLayer *l = &km->layers[li];
        if (!layer_active(l, scopes)) continue;
        char line[160];
        snprintf(line, sizeof line, "layer %s scope=0x%x priority=%d\n",
                 l->name, (unsigned)l->scopes, l->priority);
        desc_line(&ctx, line);
        for (int bi = 0; bi < km->nbindings; bi++) {
            const KmBinding *b = &km->bindings[bi];
            if (b->layer != li) continue;
            size_t off = 0;
            line[0] = 0;
            off += (size_t)snprintf(line + off, sizeof line - off, "  ");
            for (size_t k = 0; k < b->nkeys && off < sizeof line; k++) {
                char kn[32];
                km_key_name(b->keys[k], kn, sizeof kn);
                off += (size_t)snprintf(line + off, sizeof line - off, "%s%s",
                                        k ? " " : "", kn);
            }
            if (off < sizeof line) {
                int shadow = lookup_idx(km, scopes, b->keys, b->nkeys) != bi;
                off += (size_t)snprintf(line + off, sizeof line - off,
                                        " -> %s%s\n",
                                        b->action_name[0] ? b->action_name
                                                          : "(unnamed)",
                                        shadow ? " [shadowed]" : "");
            }
            if (off >= sizeof line) line[sizeof line - 2] = '\n', line[sizeof line - 1] = 0;
            desc_line(&ctx, line);
        }
    }
    return 0;
}

static void buf_write(void *ud, const char *text) {
    NameBuf *nb = ud;
    nbuf_add(nb, text);
}

size_t km_describe_buf(const Keymap *km, uint32_t scopes, char *buf, size_t cap) {
    NameBuf nb = { buf, cap, 0 };
    if (buf && cap) buf[0] = 0;
    if (km) km_describe(km, scopes, buf_write, &nb);
    return nb.len;
}
