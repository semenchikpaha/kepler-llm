// chat_ui_internal.h — private state and render entry points shared by
// chat_ui.c (transcript store and public API) and chat_ui_render.c.
#ifndef KLLM_CHAT_UI_INTERNAL_H
#define KLLM_CHAT_UI_INTERNAL_H

#include "chat_ui.h"
#include "chat_ui_opentui.h"
#include "kl_platform.h"
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

typedef struct {
    CuiStyle st;
    char *s;
    size_t len, cap;
    // Shell-command card (st == CUI_CARD): header command, expandable body
    // in s, and the exit status shown in the footer.
    char *head;
    int card, expanded, ok;
} Block;

// Bound the in-memory transcript. A chat left open for days must not grow
// without limit, and the renderer re-wraps the whole transcript on every
// streamed token, so a cap also keeps redraws linear in the visible history.
#define CUI_MAX_BLOCKS       2000
#define CUI_MAX_BYTES        (2u << 20)
#define CUI_MAX_BLOCK_BYTES  (1u << 20)

// Recent subagent runs shown in the Ctrl+B Subagents tab. Oldest finished
// entries are evicted first; the id is stable for begin/end pairing.
#define CUI_MAX_SUBAGENTS    16
typedef struct {
    int id;
    char *label;
    char *report;
    int status;              // CUI_SUB_*
    double t0, t1;
} CuiSubagent;

struct ChatUI {
    int on;
    int headless_render;     // tests: wrap the transcript, paint no escape codes
    int no_ot_input;         // keys come from the caller's parser: legacy paint
    int w, h;
    CuiOt *ot;               // optional OpenTUI backend, NULL when disabled

    char version[32];
    char update[64];
    char model[128];
    char backend[16];
    char mode[16];
    int ctx;
    int ctx_used;
    char title[160];
    char tabs[512];
    CuiMcp mcp[CUI_MAX_MCP];
    int nmcp;
    char cwd[160];

    Block *blk;
    int nblk, capblk;
    int cur;                 // block that cui_append extends, -1 = none

    int scroll;
    int total;
    int max_scroll;
    int view_h;
    int view_top;

    int quiet;               // batch edit in progress: do not paint
    KlMutex *mtx;
    KlThread *thr;
    int thr_on;
    volatile int busy;
    int suspended;           // settings panel owns the screen
    char busy_text[64];
    double busy_t0;
    long gen;
    double tps;
    char ask[300];

    char *in;
    size_t inlen, incap, inpos;
    size_t in_start;
    int in_x0;
    int in_y0, in_rows, in_avail;
    size_t in_row_start[4];

    CuiCmd *pcmd;
    int npcmd, pcapcmd;
    int pal_open, pal_sel, pal_n;
    int pal_vis, pal_off, pal_top;
    char pal_title[48];

    int set_x0, set_x1;
    int upd_x0, upd_x1;
    int cur_row, cur_col;
    int show_cursor;

    int lang_ru;
    int prev_w, prev_h;

    char hint[256];

    // Per-viewport hit testing: which transcript block occupies each row.
    int *row_blk;
    int row_blk_cap;
    int jump_x0, jump_x1;
    int shell_x0, shell_x1;
    int tab_new_x0, tab_new_x1;

    // Active shell commands (bottom bar and Shell panel list only these).
    struct { int id; char *cmd; double t0; } shell[16];
    int nshell, shell_next_id;

    // Subagent runs listed on the Subagents panel tab.
    CuiSubagent sub[CUI_MAX_SUBAGENTS];
    int nsub, sub_next_id;

    // Last rendered transcript rows as plain text, used by mouse selection.
    char **vis_text;
    int vis_n, view_w;
    int sel_active, sel_r0, sel_c0, sel_r1, sel_c1;

    // Shell panel overlay.
    int panel_open, panel_tab, panel_sel;
    int panel_top, panel_vis;
    int panel_tab_x0[3], panel_tab_x1[3];
    int panel_sel_blk;
    int *panel_map;
    int panel_map_cap;
};


// Shared internals implemented in chat_ui_render.c.
void cui_vis_text_free(ChatUI *u);
void cui_render(ChatUI *u);
void cui_render_locked(ChatUI *u);
size_t cui_byte_at_col(const char *s, int col);
size_t cui_byte_after_col(const char *s, int col);

// Wrap the stored transcript into the visible plain-text rows without
// painting (tests, headless selection). Returns the visible row count.
int cui_wrap_headless(ChatUI *u);
const char *cui_visible_row(const ChatUI *u, int row);

#endif
