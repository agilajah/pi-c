#ifndef PI_SCREEN_H
#define PI_SCREEN_H

#include "str.h"
#include <stdbool.h>
#include <stddef.h>

/* Truecolor palette matching earendil-works/pi interactive-mode */
#define PI_BG_USER     "\x1b[48;2;43;45;58m"
#define PI_BG_TOOL_OK  "\x1b[48;2;28;41;33m"
#define PI_BG_TOOL_ERR "\x1b[48;2;48;26;29m"
#define PI_BG_MODAL    "\x1b[48;2;26;28;36m"
#define PI_BG_SEL      "\x1b[48;2;54;62;88m"

#define PI_FG_TEXT     "\x1b[38;2;230;234;242m"
#define PI_FG_DIM      "\x1b[38;2;128;134;148m"
#define PI_FG_AMBER    "\x1b[38;2;229;192;123m"
#define PI_FG_CYAN     "\x1b[38;2;110;200;220m"
#define PI_FG_GREEN    "\x1b[38;2;130;210;145m"
#define PI_FG_RED      "\x1b[38;2;235;115;115m"
#define PI_FG_PURPLE   "\x1b[38;2;180;123;224m"
#define PI_FG_BLUE     "\x1b[38;2;91;143;217m"
#define PI_FG_BORDER   "\x1b[38;2;86;92;110m"
#define PI_RST         "\x1b[0m"

typedef struct PiScreen {
    int rows;
    int cols;
    bool alt_active;
    bool raw_active;
    char **lines;
    size_t line_count;
    size_t line_cap;
} PiScreen;

bool pi_screen_enter(PiScreen *sc);
void pi_screen_leave(PiScreen *sc);
void pi_screen_suspend(PiScreen *sc);
bool pi_screen_resume(PiScreen *sc);
void pi_screen_refresh_size(PiScreen *sc);

/* Frame builder: push styled rows, then flush atomically with sync output */
void pi_screen_begin(PiScreen *sc);
void pi_screen_push_line(PiScreen *sc, const char *line);
void pi_screen_flush(const PiScreen *sc, int cursor_row, int cursor_col, bool show_cursor);

/* Mouse drag-selection helpers (ANSI & UTF-8 aware) */
char *pi_screen_extract_selection(const PiScreen *sc, int r0, int c0, int r1, int c1);
void pi_screen_apply_selection(PiScreen *sc, int r0, int c0, int r1, int c1);
void pi_screen_copy_osc52(const char *text);

/* UTF-8 / ANSI helpers */
size_t pi_utf8_display_width(const char *s);
void pi_append_padded_line(StrBuf *dst, const char *text, const char *bg_ansi, int width, int pad_x);
void pi_append_repeat(StrBuf *dst, const char *utf8_ch, int count);

/* Wrap plain text into display lines of at most max_width columns */
char **pi_wrap_text(const char *text, int max_width, size_t *out_count);
void pi_free_wrapped(char **lines, size_t count);

/* Sticky scroll state: pins viewport from the top when scrolled up so streaming
 * tokens never yank the user back to the bottom, and re-engages live auto-follow
 * once the user scrolls back down to the bottom. */
typedef struct PiScrollState {
    bool pinned;
    int top_line;
    int last_max_scroll;
    int from_bottom;
} PiScrollState;

void pi_scroll_reset(PiScrollState *st);
void pi_scroll_up(PiScrollState *st, int lines);
void pi_scroll_down(PiScrollState *st, int lines);
int pi_scroll_resolve(PiScrollState *st, int total_lines, int view_h);

/* Pure TUI visual formatting helpers (Antigravity / Claude Code / Pi style) */
const char *pi_tui_tool_label(const char *tool_name);
void pi_tui_format_tool_summary(const char *name, const char *args_json, char *out, size_t cap);
void pi_tui_format_progress_bar(size_t done, size_t total, int width, char *out, size_t cap);
void pi_tui_format_tok_rate(double tok_per_sec, char *out, size_t cap);

#endif /* PI_SCREEN_H */
