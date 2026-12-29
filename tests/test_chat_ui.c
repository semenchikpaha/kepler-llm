// test_chat_ui — the transcript store stays bounded without a terminal.
//
// The full-screen chat keeps every rendered line in memory and re-wraps the
// store on each redraw, so a session left open for days must drop old blocks
// instead of growing forever. This test feeds far more text than the limits
// and checks the counters. No model, no TTY: cui_start is never called, so
// render_locked is a no-op.
#include "chat_ui.h"
#include "chat_ui_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Render the assistant markdown headlessly and join the visible rows.
static char *render_text(const char *md) {
    ChatUI *u = cui_new();
    if (!u) return NULL;
    u->on = 1;
    u->headless_render = 1;
    u->lang_ru = 0;
    cui_append(u, CUI_ASSIST, md, strlen(md));
    int n = cui_wrap_headless(u);
    size_t cap = 1;
    for (int i = 0; i < n; i++) cap += strlen(cui_visible_row(u, i)) + 1;
    char *out = calloc(1, cap);
    if (out) {
        for (int i = 0; i < n; i++) {
            if (i) strcat(out, "\n");
            strcat(out, cui_visible_row(u, i));
        }
    }
    cui_free(u);
    return out;
}

static int text_has(const char *text, const char *needle) {
    return text && strstr(text, needle) != NULL;
}

static char *wrap_all(ChatUI *u) {
    int n = cui_wrap_headless(u);
    size_t cap = 1;
    for (int i = 0; i < n; i++) cap += strlen(cui_visible_row(u, i)) + 1;
    char *out = calloc(1, cap);
    if (out) {
        for (int i = 0; i < n; i++) {
            if (i) strcat(out, "\n");
            strcat(out, cui_visible_row(u, i));
        }
    }
    return out;
}

static int failures = 0;

// Mirror of the caps in src/chat_ui.c. The byte total may exceed the soft cap
// by one block, because an append can grow the current block between trims.
#define MAX_BLOCKS 2000
#define MAX_BYTES  (2u << 20)
#define MAX_SLACK  (MAX_BYTES + (1u << 20))

static void check(int cond, const char *what) {
    printf("%-62s %s\n", what, cond ? "OK" : "FAIL");
    if (!cond) failures++;
}

int main(void) {
    ChatUI *u = cui_new();
    if (!u) { printf("cui_new failed\n"); return 1; }

    // A short line repeated many times: the block count and byte total must
    // both stay under the caps. 20000 * 2 KB is ~40 MB unbounded.
    char chunk[2048];
    memset(chunk, 'x', sizeof chunk - 1);
    chunk[sizeof chunk - 1] = 0;
    for (int i = 0; i < 20000; i++)
        cui_note(u, CUI_NOTE, "%s", chunk);

    int blocks = 0;
    size_t bytes = 0;
    cui_usage(u, &blocks, &bytes);
    check(blocks > 0, "transcript is not empty");
    check(blocks <= MAX_BLOCKS, "many notes keep the block count bounded");
    check(bytes <= MAX_SLACK, "many notes keep the bytes bounded");

    // One streaming answer that never ends is capped per block as well.
    for (int i = 0; i < 4096; i++)
        cui_append(u, CUI_ASSIST, chunk, strlen(chunk));
    int blocks2 = 0;
    size_t bytes2 = 0;
    cui_usage(u, &blocks2, &bytes2);
    check(blocks2 <= MAX_BLOCKS, "a huge streaming block keeps the block count bounded");
    check(bytes2 <= MAX_SLACK, "a huge streaming block keeps the bytes bounded");
    check(bytes2 >= bytes, "streaming did append something");

    // Clearing really releases the blocks.
    cui_clear(u);
    cui_usage(u, &blocks, &bytes);
    check(blocks == 0 && bytes == 0, "cui_clear drops the whole transcript");

    // The update badge setter is safe headless and can be cleared again.
    cui_set_update(u, "0.2.0");
    cui_set_update(u, NULL);
    check(1, "cui_set_update works without a terminal");

    // The async worker drives these from another thread; they must also be
    // safe without a terminal (render is a no-op when !on).
    cui_set_busy_text(u, "loading model…");
    cui_set_busy_text(u, NULL);
    cui_suspend(u, 1);
    cui_suspend(u, 0);
    check(1, "busy text and suspend setters are safe headless");

    // Sidebar/panel setters and the command-card/panel APIs are safe without
    // a terminal; the panel state machine still tracks open/tabs/selection.
    CuiMcp srv[2] = { { "loople-docs", 1 }, { "postgres", 0 } };
    cui_set_title(u, "Test chat");
    cui_set_context_used(u, 1234);
    cui_set_mcp(u, srv, 2);
    cui_set_mcp(u, NULL, 0);
    cui_command_card(u, "ls -la", "a\nb\nc\nd\ne\nf\ng\nh\n", 1);
    cui_command_card(u, "false", "boom\n", 0);
    int cb = 0;
    size_t bb = 0;
    cui_usage(u, &cb, &bb);
    check(cb == 2 && bb > 0, "cui_command_card adds cards to the transcript");

    check(!cui_panel_on(u), "panel starts closed");
    cui_panel_toggle(u, -1);
    check(cui_panel_on(u) && cui_panel_key(u, CUI_PK_TAB) &&
          cui_panel_key(u, CUI_PK_BACKTAB), "panel toggles and switches tabs");
    cui_panel_toggle(u, -1);
    check(!cui_panel_on(u) && !cui_panel_key(u, CUI_PK_ESC),
          "panel closes and ignores keys while closed");

    // Active shell tracking: begin/end changes the count and panel keys stay
    // safe; historical command cards are not counted as active commands.
    check(cui_shell_count(u) == 0, "shell: starts with no active commands");
    int sid = cui_shell_begin(u, "sleep 2");
    check(sid > 0 && cui_shell_count(u) == 1, "shell: begin adds an active command");
    cui_panel_toggle(u, 1);
    check(cui_panel_key(u, CUI_PK_DOWN) && cui_panel_key(u, CUI_PK_ENTER),
          "shell: panel handles an active command");
    cui_shell_end(u, sid);
    check(cui_shell_count(u) == 0, "shell: end removes the active command");
    cui_panel_toggle(u, -1);

    // Selection APIs are safe headless and return no text without a viewport.
    cui_select_begin(u, 5, 3);
    cui_select_update(u, 12, 4);
    cui_select_end(u, 12, 4);
    size_t slen = 99;
    char *stxt = cui_selection_text(u, &slen);
    check(stxt == NULL && slen == 0, "selection: headless has no transcript text");
    free(stxt);
    cui_select_clear(u);

    // Subagents: the Subagents tab lists runs, Enter opens an expandable
    // report card, and Ctrl+D marks the active run as stopping/cancelled.
    u->on = 1;
    u->headless_render = 1;
    check(cui_subagent_count(u) == 0, "subagent: list starts empty");
    int sub1 = cui_subagent_begin(u, "run_subagent(research, \"Find facts\")");
    check(sub1 > 0 && cui_subagent_count(u) == 1 &&
          cui_subagent_status(u, sub1) == CUI_SUB_RUNNING,
          "subagent: begin tracks a running run");
    cui_panel_toggle(u, 1);
    cui_panel_tab(u, 0);
    check(cui_panel_key(u, CUI_PK_DOWN), "subagent: panel selects the row");
    cui_subagent_end(u, sub1, 1, "Found facts\nsecond line");
    check(cui_subagent_status(u, sub1) == CUI_SUB_DONE,
          "subagent: end records done status");
    check(cui_panel_key(u, CUI_PK_ENTER) && !cui_panel_on(u),
          "subagent: enter opens report card and closes panel");
    char *subtxt = wrap_all(u);
    check(text_has(subtxt, "run_subagent(research, \"Find facts\")") &&
          text_has(subtxt, "Found facts") && text_has(subtxt, "second line"),
          "subagent: report card shows label and full report");
    free(subtxt);

    int sub2 = cui_subagent_begin(u, "run_subagent(camera, \"Look\")");
    cui_panel_toggle(u, 1);
    cui_panel_tab(u, 0);
    check(cui_panel_key(u, CUI_PK_STOP) == 1 &&
          cui_subagent_status(u, sub2) == CUI_SUB_STOPPING,
          "subagent: ctrl+d marks the active run as stopping");
    cui_subagent_end(u, sub2, 0, "{\"status\":\"cancelled\"}");
    check(cui_subagent_status(u, sub2) == CUI_SUB_CANCELLED,
          "subagent: stopping run ends as cancelled");
    int sub3 = cui_subagent_begin(u, "run_subagent(research, \"A\")");
    int sub4 = cui_subagent_begin(u, "run_subagent(files, \"B\")");
    check(cui_panel_key(u, CUI_PK_STOP) == 1 &&
          cui_subagent_status(u, sub3) == CUI_SUB_STOPPING &&
          cui_subagent_status(u, sub4) == CUI_SUB_STOPPING,
          "subagent: ctrl+d marks all active parallel runs as stopping");
    cui_subagent_end(u, sub3, 0, "{\"status\":\"failed\"}");
    cui_subagent_end(u, sub4, 0, "{\"status\":\"failed\"}");
    check(cui_panel_key(u, CUI_PK_STOP) == 0,
          "subagent: stop with no active run is not a cancel request");
    cui_panel_toggle(u, 0);

    for (int i = 0; i < CUI_MAX_SUBAGENTS + 4; i++)
        cui_subagent_begin(u, "extra");
    check(cui_subagent_count(u) == CUI_MAX_SUBAGENTS,
          "subagent: list is capped and evicts old runs");

    // Markdown: inline markers are hidden like heading/bullet signs, code
    // spans match equal backtick runs, and only a real fence line toggles a
    // code block (an inline ```code``` line does not swallow the rest).
    {
        char *md = render_text("## T\n\n**b** and `c` and ``a`b`` and ```x``` end\n"
                               "- i\n\n```c\nint **x** = 0;\n```\n\nafter");
        check(text_has(md, "◆ T"), "md: heading glyph without #");
        check(text_has(md, "b and c and a`b and x end"),
              "md: inline markers hidden, backtick runs matched");
        // A code span keeps its inner backtick (``a`b`` -> a`b); emphasis
        // markers and every other backtick must be gone. Code block bodies
        // stay literal, so only the emphasized sample is checked for "**".
        check(!text_has(md, "**b**") && !text_has(md, "`c`") &&
              !text_has(md, "``a`b``") && !text_has(md, "```x```") &&
              !text_has(md, "```c"),
              "md: no literal emphasis/backtick delimiters on screen");
        check(text_has(md, "a`b") && !text_has(md, "`c`"),
              "md: only the inner backtick of a double-ticked span remains");
        check(text_has(md, "• i"), "md: bullet glyph without dash");
        check(text_has(md, "┌─ c") && text_has(md, "└─"),
              "md: fenced code block has open/close borders");
        check(text_has(md, "int **x** = 0;"),
              "md: code block body stays literal");
        check(text_has(md, "after"), "md: inline fences do not swallow later text");
        free(md);
    }

    cui_free(u);
    printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
