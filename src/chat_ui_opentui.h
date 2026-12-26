// chat_ui_opentui.h — optional OpenTUI render backend for the full-screen UI.
//
// The backend loads OpenTUI's native C ABI at runtime (no link-time
// dependency) and feeds it the ANSI frame the existing renderer already
// produces. The frame is parsed into styled rows, laid out as text nodes of an
// OpenTUI scene and emitted back to the terminal by OpenTUI (synchronized
// output, diffed frames, cursor hiding). When the library is missing or an
// OpenTUI call fails the caller keeps writing the raw frame.
#ifndef KLLM_CHAT_UI_OPENTUI_H
#define KLLM_CHAT_UI_OPENTUI_H

#include <stddef.h>
#include <stdint.h>

typedef struct CuiOt CuiOt;

// One same-style run of text in a parsed frame row.
typedef struct {
    char *text;             // UTF-8, NUL-terminated
    size_t len;
    uint8_t fg_kind;        // 0 default, 1 indexed (xterm-256), 2 RGB
    uint8_t fg[3];          // [0] = index for kind 1, else R,G,B
    uint8_t bg_kind;
    uint8_t bg[3];
    uint8_t attrs;          // OT_ATTR_* bits: 1 bold, 2 dim, 4 italic, ...
} CuiOtRun;

typedef struct {
    CuiOtRun *runs;
    size_t n, cap;
} CuiOtRow;

// Parse an ANSI frame into `rows` styled rows of exactly `cols` display cells.
// Understands what the chat renderer emits: CUP (`ESC[r;cH`), clear (`ESC[2J`,
// `ESC[K`), SGR (0,1,2,3,4,7,22-24,27,30-37,39,40-47,49,90-97,100-107,
// 38;5;n,48;5;n,38;2;r;g;b,48;2;r;g;b), cursor visibility (`ESC[?25h/l`) and
// other private modes (ignored). Returns 0 on success, -1 on allocation
// failure or invalid arguments. `out_rows` must hold `rows` entries; free with
// cui_ot_rows_free().
int cui_ot_parse_frame(const char *ansi, size_t len, int cols, int rows,
                       CuiOtRow *out_rows, int *out_show_cursor,
                       int *out_cur_row, int *out_cur_col);
void cui_ot_rows_free(CuiOtRow *rows, int n);

// Create a backend when KEPLER_TUI_OPENTUI requests one. Values: 1/on/true/yes
// (required; a failure to load is reported on stderr) and auto (enable only
// when the library can be loaded). Returns NULL when disabled or unavailable.
// Library lookup order: KEPLER_OPENTUI_LIB (file or directory),
// OPENTUI_LIB_DIR, then the plain library name through the platform loader.
CuiOt *cui_ot_new(void);

// Render one ANSI frame through OpenTUI and write its output to stdout.
// Returns 1 when the frame was handled (including a cursor restore after the
// OpenTUI output), 0 when the caller must fall back to writing `ansi` itself.
int cui_ot_present(CuiOt *b, const char *ansi, size_t len, int cols, int rows);

// Close the session and release the backend. NULL is a no-op.
void cui_ot_free(CuiOt *b);

#endif
