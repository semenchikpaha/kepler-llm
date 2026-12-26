// test_chat_keymap — layered, focus-scoped key bindings without a terminal.
//
// The registry is pure data: layers carry a focus scope mask and a priority,
// bindings are one-key or multi-key sequences, and an unfinished sequence is
// kept pending until the next key or the timeout. The checks cover priority,
// scope isolation, leaders, shorter-vs-longer prefix resolution, timeout,
// invalid continuations, inspection and diagnostics.
#include "chat_keymap.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

static void check(int cond, const char *what) {
    printf("%-64s %s\n", what, cond ? "OK" : "FAIL");
    if (!cond) failures++;
}

static KmKey key(uint32_t code, unsigned mods) {
    return km_make_key(code, mods);
}

static KmKey ctrl(char c) { return km_make_key((unsigned char)c, KM_MOD_CTRL); }
static KmKey plain(char c) { return km_make_key((unsigned char)c, 0); }

static char desc[4096];

static void collect(void *ud, const char *text) {
    size_t *used = ud;
    size_t n = strlen(text);
    if (*used + n < sizeof desc) {
        memcpy(desc + *used, text, n);
        *used += n;
        desc[*used] = 0;
    }
}

int main(void) {
    // ---- construction, layers and scope isolation --------------------------
    Keymap *km = km_new();
    check(km != NULL, "new keymap");
    check(km_scope(km) == KM_SCOPE_GLOBAL, "default scope is global");
    check(km_pending(km) == 0, "new keymap has no pending sequence");

    int input = km_add_layer(km, "input", KM_SCOPE_INPUT, 10);
    int palette = km_add_layer(km, "palette", KM_SCOPE_PALETTE, 50);
    int global = km_add_layer(km, "global", KM_SCOPE_GLOBAL, 0);
    int any = km_add_layer(km, "any", KM_SCOPE_ANY, 5);
    check(input == 0 && palette == 1 && global == 2 && any == 3,
          "layers get sequential indices");
    check(km_find_layer(km, "palette") == palette, "find layer by name");
    check(km_find_layer(km, "missing") == -1, "unknown layer is not found");
    check(km_add_layer(km, "input", KM_SCOPE_INPUT, 10) == -1,
          "duplicate layer name is rejected");
    check(km_add_layer(km, "bad", KM_SCOPE_INPUT, 0) >= 0, "another layer");
    check(km_add_layer(km, NULL, KM_SCOPE_INPUT, 0) == -1,
          "layer without a name is rejected");

    KmKey k = ctrl('b');
    check(km_bind_named(km, input, 11, "input.tab", key(KM_K_TAB, 0)) == 0,
          "bind single key to input layer");
    check(km_bind_named(km, palette, 51, "palette.tab", key(KM_K_TAB, 0)) == 0,
          "bind same key in another layer");
    check(km_bind_named(km, palette, 52, "palette.close", key(KM_K_ESC, 0)) == 0,
          "bind escape in palette layer");
    check(km_bind_named(km, global, 1, "global.toggle", k) == 0,
          "bind ctrl+b globally");
    check(km_bind_named(km, any, 2, "any.leader", key('x', KM_MOD_ALT)) == 0,
          "bind in an any-scope layer");
    check(km_bind_seq_named(km, global, 3, "global.pair",
                            (KmKey[]){ ctrl('x'), plain('b') }, 2) == 0,
          "bind a two-key sequence");
    check(km_bind_seq_named(km, palette, 53, "palette.pair",
                            (KmKey[]){ ctrl('x'), plain('b') }, 2) == 0,
          "same sequence may exist in another layer");
    check(km_bind_named(km, global, 4, "global.dup", k) == -1,
          "duplicate sequence in one layer is rejected");
    check(km_bind_named(km, global, 6, "global.q", plain('q')) == 0,
          "bind q globally");
    check(km_bind_named(km, palette, 6, "palette.q", plain('q')) == 0,
          "same key may be bound independently in another layer");
    check(km_bind_named(km, -1, 4, "bad", k) == -1, "bad layer is rejected");
    check(km_bind_named(km, 999, 4, "bad", key('q', 0)) == -1,
          "out of range layer is rejected");
    check(km_bind_seq_named(km, global, 9, "too.long",
                            (KmKey[]){ plain('a'), plain('b'), plain('c'),
                                       plain('d'), plain('e') }, 5) == -1,
          "sequence longer than four keys is rejected");
    check(km_bind_seq_named(km, global, 9, "empty", NULL, 0) == -1,
          "empty sequence is rejected");

    int action = -1;
    km_set_scope(km, KM_SCOPE_INPUT);
    check(km_feed(km, key(KM_K_TAB, 0), 100, &action) == KM_RESULT_BOUND &&
          action == 11, "input scope uses the input layer binding");
    check(km_feed(km, key(KM_K_TAB, 0), 100, &action) == KM_RESULT_BOUND &&
          action == 11, "inactive palette layer does not win");
    km_set_scope(km, KM_SCOPE_INPUT | KM_SCOPE_PALETTE);
    check(km_scope(km) == (KM_SCOPE_INPUT | KM_SCOPE_PALETTE),
          "scope mask round-trips");
    check(km_feed(km, key(KM_K_TAB, 0), 100, &action) == KM_RESULT_BOUND &&
          action == 51, "higher priority palette layer wins");
    km_set_scope(km, KM_SCOPE_PALETTE);
    check(km_feed(km, key('x', KM_MOD_ALT), 100, &action) == KM_RESULT_BOUND &&
          action == 2, "any-scope layer is active in every scope");
    check(km_feed(km, ctrl('b'), 100, &action) == KM_RESULT_BOUND &&
          action == 1, "global layer is active in every scope");
    check(km_feed(km, key(KM_K_ENTER, 0), 100, &action) == KM_RESULT_NONE &&
          action == 0, "unbound key returns NONE");

    // ---- priority ties and active-layer ordering ---------------------------
    Keymap *tie = km_new();
    int low = km_add_layer(tie, "low", KM_SCOPE_INPUT, 7);
    int high = km_add_layer(tie, "high", KM_SCOPE_INPUT, 7);
    km_bind_named(tie, low, 1, "low", plain('k'));
    km_bind_named(tie, high, 2, "high", plain('k'));
    km_set_scope(tie, KM_SCOPE_INPUT);
    check(km_feed(tie, plain('k'), 0, &action) == KM_RESULT_BOUND && action == 2,
          "equal priority: later binding wins");
    Keymap *tie2 = km_new();
    low = km_add_layer(tie2, "low", KM_SCOPE_INPUT, 7);
    high = km_add_layer(tie2, "high", KM_SCOPE_INPUT, 7);
    km_bind_named(tie2, high, 2, "high", plain('k'));
    km_bind_named(tie2, low, 1, "low", plain('k'));
    km_set_scope(tie2, KM_SCOPE_INPUT);
    check(km_feed(tie2, plain('k'), 0, &action) == KM_RESULT_BOUND && action == 1,
          "equal priority: last registered binding still wins");
    km_free(tie);
    km_free(tie2);

    // ---- multi-key sequences and pending state -----------------------------
    Keymap *seq = km_new();
    int s = km_add_layer(seq, "s", KM_SCOPE_GLOBAL, 0);
    check(km_bind_seq_named(seq, s, 20, "open.panel",
                            (KmKey[]){ ctrl('x'), plain('b') }, 2) == 0,
          "bind sequence on fresh keymap");
    action = 99;
    check(km_feed(seq, ctrl('x'), 1000, &action) == KM_RESULT_PENDING &&
          action == 0, "first key of a sequence is pending");
    check(km_pending(seq) == 1, "one pending key");
    check(km_pending_deadline(seq) == 2000, "deadline uses the timeout");
    KmKey pout[4];
    check(km_pending_keys(seq, pout, 4) == 1 &&
          pout[0].code == 'x' && pout[0].mods == KM_MOD_CTRL,
          "pending keys can be inspected");
    check(km_feed(seq, plain('b'), 1200, &action) == KM_RESULT_BOUND &&
          action == 20, "second key completes the sequence");
    check(km_pending(seq) == 0, "completed sequence is no longer pending");

    // An unbound continuation aborts the prefix and is matched again on its
    // own: with no binding for it the caller receives NONE.
    check(km_feed(seq, ctrl('x'), 1000, &action) == KM_RESULT_PENDING,
          "start sequence again");
    action = 77;
    check(km_feed(seq, plain('q'), 1100, &action) == KM_RESULT_NONE &&
          action == 0 && km_pending(seq) == 0,
          "invalid continuation clears pending and returns NONE");

    // If the invalid continuation is itself a binding, it fires immediately.
    km_bind_named(seq, s, 21, "open.palette", ctrl('p'));
    check(km_feed(seq, ctrl('x'), 1000, &action) == KM_RESULT_PENDING,
          "start sequence again");
    check(km_feed(seq, ctrl('p'), 1100, &action) == KM_RESULT_BOUND &&
          action == 21, "invalid continuation that starts a binding resolves it");
    km_free(seq);

    // ---- shorter binding vs longer prefix and timeout ----------------------
    Keymap *pref = km_new();
    int pl = km_add_layer(pref, "pl", KM_SCOPE_GLOBAL, 0);
    check(km_bind_named(pref, pl, 1, "short", plain('g')) == 0,
          "bind prefix key alone");
    check(km_bind_seq_named(pref, pl, 2, "long",
                            (KmKey[]){ plain('g'), plain('g') }, 2) == 0,
          "bind prefix key as a sequence");
    check(km_set_timeout(pref, 500) == 0, "set timeout");
    check(km_set_timeout(pref, -1) == -1, "negative timeout is rejected");

    action = 0;
    check(km_feed(pref, plain('g'), 100, &action) == KM_RESULT_PENDING,
          "complete prefix with a longer binding stays pending");
    check(km_pending_deadline(pref) == 600, "prefix deadline follows timeout");
    action = 0;
    check(km_tick(pref, 599, &action) == KM_RESULT_PENDING &&
          km_pending(pref) == 1, "tick before deadline keeps waiting");
    check(km_tick(pref, 600, &action) == KM_RESULT_BOUND && action == 1,
          "tick at deadline resolves the shorter binding");
    check(km_pending(pref) == 0, "timeout clears pending");

    action = 0;
    check(km_feed(pref, plain('g'), 100, &action) == KM_RESULT_PENDING,
          "start prefix again");
    check(km_feed(pref, plain('g'), 200, &action) == KM_RESULT_BOUND &&
          action == 2, "longer sequence still wins within the timeout");
    check(km_pending(pref) == 0, "long sequence clears pending");

    // A sequence with no shorter binding loses the prefix on timeout.
    Keymap *nolong = km_new();
    int nl = km_add_layer(nolong, "nl", KM_SCOPE_GLOBAL, 0);
    km_bind_seq_named(nolong, nl, 5, "leader.only",
                      (KmKey[]){ plain('z'), plain('z') }, 2);
    check(km_feed(nolong, plain('z'), 10, &action) == KM_RESULT_PENDING,
          "incomplete sequence is pending");
    action = 55;
    check(km_tick(nolong, 1100, &action) == KM_RESULT_NONE && action == 0 &&
          km_pending(nolong) == 0, "timeout without fallback returns NONE");
    check(km_tick(nolong, 2000, &action) == KM_RESULT_NONE,
          "tick without pending does nothing");
    km_free(nolong);

    // A new key arriving after the deadline drops the stale prefix first.
    km_bind_named(pref, pl, 3, "b.alone", plain('b'));
    action = 0;
    check(km_feed(pref, plain('g'), 100, &action) == KM_RESULT_PENDING,
          "start stale prefix");
    check(km_feed(pref, plain('b'), 2000, &action) == KM_RESULT_BOUND &&
          action == 3, "expired prefix does not affect the next key");
    km_free(pref);

    // ---- leader bindings ----------------------------------------------------
    Keymap *lead = km_new();
    int ll = km_add_layer(lead, "lead", KM_SCOPE_INPUT, 10);
    check(!km_has_leader(lead), "no leader before one is set");
    check(km_bind_leader_named(lead, ll, 9, "leader.no", plain('b')) == -1,
          "leader binding requires a leader key");
    KmKey lk = ctrl('x');
    check(km_set_leader(lead, lk) == 0 && km_has_leader(lead) &&
          km_leader(lead).code == 'x' && km_leader(lead).mods == KM_MOD_CTRL,
          "leader key round-trips");
    check(km_bind_leader_named(lead, ll, 30, "leader.panel", plain('b')) == 0,
          "bind leader + b");
    check(km_bind_leader_named(lead, ll, 31, "leader.palette", plain('p')) == 0,
          "bind leader + p");
    km_set_scope(lead, KM_SCOPE_INPUT);
    check(km_feed(lead, ctrl('x'), 10, &action) == KM_RESULT_PENDING,
          "leader key starts a pending sequence");
    check(km_feed(lead, plain('b'), 20, &action) == KM_RESULT_BOUND &&
          action == 30, "leader + b resolves its binding");
    check(km_feed(lead, ctrl('x'), 30, &action) == KM_RESULT_PENDING,
          "leader key pending again");
    check(km_tick(lead, 1030, &action) == KM_RESULT_NONE &&
          km_pending(lead) == 0, "bare leader expires silently");
    // An unbound key after the leader must still be processed normally: it
    // cannot be mistaken for a binding and is reported as NONE to the caller.
    check(km_feed(lead, ctrl('x'), 10, &action) == KM_RESULT_PENDING,
          "leader key pending again");
    check(km_feed(lead, plain('x'), 20, &action) == KM_RESULT_NONE,
          "unbound key after leader is left to the caller");
    km_free(lead);

    // ---- pure lookup --------------------------------------------------------
    Keymap *look = km_new();
    int la = km_add_layer(look, "input", KM_SCOPE_INPUT, 1);
    int lb = km_add_layer(look, "palette", KM_SCOPE_PALETTE, 5);
    km_bind_named(look, la, 1, "input.action", plain('a'));
    km_bind_named(look, lb, 2, "palette.action", plain('a'));
    char name[32] = "old";
    action = 0;
    check(km_lookup(look, KM_SCOPE_INPUT, (KmKey[]){ plain('a') }, 1,
                    &action, name, sizeof name) == 1 &&
          action == 1 && !strcmp(name, "input.action"),
          "lookup uses the requested scope");
    action = 0;
    check(km_lookup(look, KM_SCOPE_INPUT | KM_SCOPE_PALETTE,
                    (KmKey[]){ plain('a') }, 1, &action, name, sizeof name) == 1 &&
          action == 2 && !strcmp(name, "palette.action"),
          "lookup respects layer priority");
    action = 0;
    check(km_lookup(look, KM_SCOPE_INPUT, (KmKey[]){ plain('b') }, 1,
                    &action, name, sizeof name) == 0 &&
          action == 0 && name[0] == 0,
          "lookup miss clears outputs");
    check(km_lookup(look, KM_SCOPE_INPUT, NULL, 0, &action, NULL, 0) == 0,
          "lookup rejects empty input");
    // Lookup must not modify pending state.
    km_set_scope(look, KM_SCOPE_INPUT);
    km_bind_seq_named(look, la, 3, "input.pair",
                      (KmKey[]){ plain('a'), plain('b') }, 2);
    check(km_feed(look, plain('a'), 10, &action) == KM_RESULT_PENDING,
          "lookup test: pending prefix");
    action = 0;
    check(km_lookup(look, KM_SCOPE_INPUT, (KmKey[]){ plain('a') }, 1,
                    &action, name, sizeof name) == 1 && action == 1,
          "lookup of a complete prefix returns its binding");
    check(km_pending(look) == 1, "lookup leaves pending untouched");
    km_reset(look);
    check(km_pending(look) == 0, "reset clears pending");
    km_free(look);

    // ---- key names and diagnostics -----------------------------------------
    char kb[48];
    km_key_name(ctrl('p'), kb, sizeof kb);
    check(!strcmp(kb, "ctrl+p"), "name: ctrl+p");
    km_key_name(key(KM_K_TAB, KM_MOD_SHIFT), kb, sizeof kb);
    check(!strcmp(kb, "shift+tab"), "name: shift+tab");
    km_key_name(key(KM_K_ESC, 0), kb, sizeof kb);
    check(!strcmp(kb, "esc"), "name: esc");
    km_key_name(key(KM_K_F5, 0), kb, sizeof kb);
    check(!strcmp(kb, "f5"), "name: f5");
    km_key_name(key(KM_K_PGDN, 0), kb, sizeof kb);
    check(!strcmp(kb, "pagedown"), "name: pagedown");
    km_key_name(plain(' '), kb, sizeof kb);
    check(!strcmp(kb, "space"), "name: space");
    km_key_name(plain('a'), kb, sizeof kb);
    check(!strcmp(kb, "a"), "name: printable key");
    km_key_name(key('a', KM_MOD_CTRL | KM_MOD_ALT | KM_MOD_SHIFT | KM_MOD_SUPER),
                kb, sizeof kb);
    check(!strcmp(kb, "ctrl+alt+shift+super+a"),
          "name: modifiers in a stable order");
    km_key_name(key(0, 0), kb, sizeof kb);
    check(!strcmp(kb, "none"), "name: none");

    Keymap *diag = km_new();
    int d1 = km_add_layer(diag, "base", KM_SCOPE_INPUT, 1);
    int d2 = km_add_layer(diag, "modal", KM_SCOPE_INPUT | KM_SCOPE_MENU, 9);
    int d3 = km_add_layer(diag, "other", KM_SCOPE_SETTINGS, 1);
    km_bind_named(diag, d1, 1, "base.tab", key(KM_K_TAB, 0));
    km_bind_named(diag, d2, 2, "modal.tab", key(KM_K_TAB, 0));
    km_bind_seq_named(diag, d2, 3, "modal.pair",
                      (KmKey[]){ ctrl('x'), plain('b') }, 2);
    km_bind_named(diag, d3, 4, "other.only", plain('o'));

    size_t used = 0;
    desc[0] = 0;
    check(km_describe(diag, KM_SCOPE_INPUT, collect, &used) == 0,
          "describe succeeds");
    check(strstr(desc, "layer base scope=0x2 priority=1") != NULL,
          "describe lists active layer with scope and priority");
    check(strstr(desc, "layer modal scope=0x22 priority=9") != NULL,
          "describe lists another active layer");
    check(strstr(desc, "other") == NULL,
          "describe omits layers outside the scope");
    check(strstr(desc, "tab -> modal.tab") != NULL &&
          strstr(desc, "tab -> base.tab [shadowed]") != NULL,
          "describe reports winning and shadowed bindings");
    check(strstr(desc, "ctrl+x b -> modal.pair") != NULL,
          "describe spells multi-key sequences");
    check(strstr(desc, "layer base") != NULL && strstr(desc, "layer modal") != NULL &&
          strstr(desc, "layer base") < strstr(desc, "layer modal"),
          "describe lists layers in registration order");

    size_t full = km_describe_buf(diag, KM_SCOPE_INPUT, NULL, 0);
    check(full == used, "describe_buf measures the same text");
    char small[24];
    memset(small, 'X', sizeof small);
    size_t need = km_describe_buf(diag, KM_SCOPE_INPUT, small, sizeof small);
    check(need == full, "describe_buf returns the full length when truncated");
    check(small[sizeof small - 1] == 0 && strlen(small) == sizeof small - 1,
          "describe_buf always NUL-terminates");
    char *whole = malloc(full + 1);
    check(whole != NULL, "allocate full description");
    if (whole) {
        km_describe_buf(diag, KM_SCOPE_INPUT, whole, full + 1);
        check(strlen(whole) == full && !strcmp(whole, desc),
              "describe_buf matches the writer callback");
        free(whole);
    }
    km_free(diag);

    km_free(km);
    printf("\nchat_keymap: %s (%d failures)\n",
           failures ? "FAILED" : "all checks passed", failures);
    return failures ? 1 : 0;
}
