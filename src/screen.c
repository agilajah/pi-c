#include "screen.h"
#include "settings.h"

#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

static struct termios g_saved_tio;
static bool g_have_saved_tio = false;
static pid_t g_screen_owner_pid = -1;
static bool g_screen_alt_active = false;
static bool g_screen_raw_active = false;
static bool g_screen_atexit_registered = false;
static size_t g_prev_flush_lines = 0;

static void write_all(const char *s, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(STDOUT_FILENO, s + off, len - off);
        if (n <= 0) break;
        off += (size_t)n;
    }
}

static void screen_restore_tty(void) {
    if (g_screen_alt_active) {
        const char *seq = "\x1b[0m\x1b[?25h\x1b[?1006l\x1b[?1002l\x1b[?1000l\x1b[?2004l\x1b[?1049l";
        write_all(seq, strlen(seq));
        g_screen_alt_active = false;
    }
    if (g_screen_raw_active && g_have_saved_tio) {
        void (*old_ttou)(int) = signal(SIGTTOU, SIG_IGN);
        (void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_saved_tio);
        signal(SIGTTOU, old_ttou);
        g_screen_raw_active = false;
    }
}

static void screen_atexit_restore(void) {
    if (g_screen_owner_pid == getpid()) {
        screen_restore_tty();
    }
}

void pi_screen_refresh_size(PiScreen *sc) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 10 && ws.ws_row > 5) {
        sc->cols = (int)ws.ws_col;
        sc->rows = (int)ws.ws_row;
    } else {
        if (sc->cols <= 0) sc->cols = 80;
        if (sc->rows <= 0) sc->rows = 24;
    }
}

bool pi_screen_enter(PiScreen *sc) {
    memset(sc, 0, sizeof(*sc));
    pi_screen_refresh_size(sc);
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) return false;

    if (tcgetattr(STDIN_FILENO, &g_saved_tio) != 0) return false;
    g_have_saved_tio = true;
    g_screen_owner_pid = getpid();
    if (!g_screen_atexit_registered) {
        g_screen_atexit_registered = true;
        atexit(screen_atexit_restore);
    }

    struct termios raw = g_saved_tio;
    raw.c_lflag &= (tcflag_t)~(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_iflag &= (tcflag_t)~(IXON | ICRNL | BRKINT | INPCK | ISTRIP);
    raw.c_oflag &= (tcflag_t)~(OPOST);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) return false;
    sc->raw_active = true;
    g_screen_raw_active = true;

    /* Alternate screen + bracketed paste + SGR mouse wheel + hide cursor during draw */
    const char *seq = "\x1b[?1049h\x1b[?2004h\x1b[?1000h\x1b[?1002h\x1b[?1006h\x1b[?25l\x1b[2J\x1b[H";
    write_all(seq, strlen(seq));
    sc->alt_active = true;
    g_screen_alt_active = true;
    g_prev_flush_lines = 0;
    return true;
}

void pi_screen_suspend(PiScreen *sc) {
    if (!sc) return;
    if (sc->alt_active || g_screen_alt_active) {
        const char *seq = "\x1b[0m\x1b[?25h\x1b[?1006l\x1b[?1002l\x1b[?1000l\x1b[?2004l\x1b[?1049l";
        write_all(seq, strlen(seq));
        sc->alt_active = false;
        g_screen_alt_active = false;
    }
    if ((sc->raw_active || g_screen_raw_active) && g_have_saved_tio) {
        void (*old_ttou)(int) = signal(SIGTTOU, SIG_IGN);
        (void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_saved_tio);
        signal(SIGTTOU, old_ttou);
        sc->raw_active = false;
        g_screen_raw_active = false;
    }
}

bool pi_screen_resume(PiScreen *sc) {
    if (!sc || !g_have_saved_tio) return false;
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) return false;

    struct termios raw = g_saved_tio;
    raw.c_lflag &= (tcflag_t)~(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_iflag &= (tcflag_t)~(IXON | ICRNL | BRKINT | INPCK | ISTRIP);
    raw.c_oflag &= (tcflag_t)~(OPOST);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    void (*old_ttou)(int) = signal(SIGTTOU, SIG_IGN);
    int tr = tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
    signal(SIGTTOU, old_ttou);
    if (tr != 0) return false;
    sc->raw_active = true;
    g_screen_raw_active = true;

    const char *seq = "\x1b[?1049h\x1b[?2004h\x1b[?1000h\x1b[?1002h\x1b[?1006h\x1b[?25l\x1b[2J\x1b[H";
    write_all(seq, strlen(seq));
    sc->alt_active = true;
    g_screen_alt_active = true;
    pi_screen_refresh_size(sc);
    g_prev_flush_lines = 0;
    return true;
}

void pi_screen_leave(PiScreen *sc) {
    if (!sc) return;
    for (size_t i = 0; i < sc->line_count; i++) free(sc->lines[i]);
    free(sc->lines);
    sc->lines = NULL;
    sc->line_count = 0;
    sc->line_cap = 0;

    if (sc->alt_active || g_screen_alt_active) {
        const char *seq = "\x1b[0m\x1b[?25h\x1b[?1006l\x1b[?1002l\x1b[?1000l\x1b[?2004l\x1b[?1049l";
        write_all(seq, strlen(seq));
        sc->alt_active = false;
        g_screen_alt_active = false;
    }
    if ((sc->raw_active || g_screen_raw_active) && g_have_saved_tio) {
        void (*old_ttou)(int) = signal(SIGTTOU, SIG_IGN);
        (void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_saved_tio);
        signal(SIGTTOU, old_ttou);
        sc->raw_active = false;
        g_screen_raw_active = false;
    }
}

void pi_screen_begin(PiScreen *sc) {
    for (size_t i = 0; i < sc->line_count; i++) free(sc->lines[i]);
    sc->line_count = 0;
}

void pi_screen_push_line(PiScreen *sc, const char *line) {
    if (sc->line_count == sc->line_cap) {
        size_t ncap = sc->line_cap ? sc->line_cap * 2 : 64;
        char **nl = (char **)realloc(sc->lines, ncap * sizeof(char *));
        if (!nl) return;
        sc->lines = nl;
        sc->line_cap = ncap;
    }
    sc->lines[sc->line_count++] = pi_strdup(line ? line : "");
}

void pi_screen_flush(const PiScreen *sc, int cursor_row, int cursor_col, bool show_cursor) {
    StrBuf frame;
    sb_init(&frame);
    bool hw_cur = show_cursor || pi_settings_show_hardware_cursor();
    bool do_clear = pi_settings_clear_on_shrink() && (sc->line_count < g_prev_flush_lines);
    g_prev_flush_lines = sc->line_count;

    sb_puts(&frame, "\x1b[?2026h\x1b[?25l");
    if (do_clear) sb_puts(&frame, "\x1b[2J");
    sb_puts(&frame, "\x1b[H");
    int max_rows = sc->rows > 0 ? sc->rows : 24;
    for (int r = 0; r < max_rows; r++) {
        if (r > 0) sb_puts(&frame, "\r\n");
        sb_puts(&frame, "\x1b[0m");
        if ((size_t)r < sc->line_count && sc->lines[r]) {
            sb_puts(&frame, sc->lines[r]);
        }
        sb_puts(&frame, "\x1b[K");
    }
    if (hw_cur) {
        int cr = cursor_row < 1 ? 1 : (cursor_row > max_rows ? max_rows : cursor_row);
        int cc = cursor_col < 1 ? 1 : (cursor_col > sc->cols ? sc->cols : cursor_col);
        sb_printf(&frame, "\x1b[%d;%dH\x1b[?25h", cr, cc);
    }
    sb_puts(&frame, "\x1b[?2026l");
    write_all(frame.data, frame.len);

    const char *wlog = getenv("PI_TUI_WRITE_LOG");
    if (wlog && wlog[0]) {
        FILE *lf = fopen(wlog, "ab");
        if (lf) {
            (void)fwrite(frame.data, 1, frame.len, lf);
            fclose(lf);
        }
    }
    sb_free(&frame);
}

size_t pi_utf8_display_width(const char *s) {
    if (!s) return 0;
    size_t w = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        if (*p == 0x1b && p[1] == '[') {
            p += 2;
            while (*p && !(*p >= 0x40 && *p <= 0x7E)) p++;
            if (*p) p++;
            continue;
        }
        if (*p < 0x80) {
            if (*p >= 32) w++;
            p++;
        } else if ((*p & 0xE0) == 0xC0) {
            w++;
            p += (p[1] ? 2 : 1);
        } else if ((*p & 0xF0) == 0xE0) {
            w++;
            p += (p[1] && p[2] ? 3 : 1);
        } else if ((*p & 0xF8) == 0xF0) {
            w++;
            p += (p[1] && p[2] && p[3] ? 4 : 1);
        } else {
            p++;
        }
    }
    return w;
}

void pi_append_repeat(StrBuf *dst, const char *utf8_ch, int count) {
    for (int i = 0; i < count; i++) sb_puts(dst, utf8_ch);
}

void pi_append_padded_line(StrBuf *dst, const char *text, const char *bg_ansi, int width, int pad_x) {
    if (bg_ansi) sb_puts(dst, bg_ansi);
    for (int i = 0; i < pad_x; i++) sb_putc(dst, ' ');
    if (text) sb_puts(dst, text);
    int used = pad_x + (int)pi_utf8_display_width(text ? text : "");
    if (bg_ansi) sb_puts(dst, bg_ansi);
    while (used < width) {
        sb_putc(dst, ' ');
        used++;
    }
    sb_puts(dst, PI_RST);
}

static void push_wrap_line(char ***arr, size_t *count, size_t *cap, const char *s, size_t len) {
    if (*count == *cap) {
        size_t ncap = *cap ? (*cap * 2) : 16;
        char **na = (char **)realloc(*arr, ncap * sizeof(char *));
        if (!na) return;
        *arr = na;
        *cap = ncap;
    }
    (*arr)[(*count)++] = pi_strndup(s, len);
}

char **pi_wrap_text(const char *text, int max_width, size_t *out_count) {
    if (max_width < 8) max_width = 8;
    char **lines = NULL;
    size_t count = 0, cap = 0;
    if (!text || !text[0]) {
        push_wrap_line(&lines, &count, &cap, "", 0);
        if (out_count) *out_count = count;
        return lines;
    }

    const char *p = text;
    while (*p) {
        const char *nl = strchr(p, '\n');
        const char *end = nl ? nl : (p + strlen(p));
        size_t seg_len = (size_t)(end - p);
        if (seg_len > 0 && p[seg_len - 1] == '\r') seg_len--;

        if (seg_len == 0) {
            push_wrap_line(&lines, &count, &cap, "", 0);
        } else {
            size_t off = 0;
            while (off < seg_len) {
                /* Skip ANSI codes when measuring column width */
                size_t i = off;
                int cols = 0;
                size_t last_space = (size_t)-1;
                while (i < seg_len && cols < max_width) {
                    if ((unsigned char)p[i] == 0x1b && i + 1 < seg_len && p[i + 1] == '[') {
                        i += 2;
                        while (i < seg_len && !((unsigned char)p[i] >= 0x40 && (unsigned char)p[i] <= 0x7E)) i++;
                        if (i < seg_len) i++;
                        continue;
                    }
                    if (p[i] == ' ') last_space = i;
                    unsigned char c = (unsigned char)p[i];
                    if (c < 0x80) i++;
                    else if ((c & 0xE0) == 0xC0) i += (i + 1 < seg_len ? 2 : 1);
                    else if ((c & 0xF0) == 0xE0) i += (i + 2 < seg_len ? 3 : 1);
                    else if ((c & 0xF8) == 0xF0) i += (i + 3 < seg_len ? 4 : 1);
                    else i++;
                    cols++;
                }
                if (i < seg_len && last_space != (size_t)-1 && last_space > off) {
                    push_wrap_line(&lines, &count, &cap, p + off, last_space - off);
                    off = last_space + 1;
                } else {
                    push_wrap_line(&lines, &count, &cap, p + off, i - off);
                    off = i;
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    if (out_count) *out_count = count;
    return lines;
}

void pi_free_wrapped(char **lines, size_t count) {
    if (!lines) return;
    for (size_t i = 0; i < count; i++) free(lines[i]);
    free(lines);
}

void pi_scroll_reset(PiScrollState *st) {
    if (!st) return;
    st->pinned = false;
    st->top_line = 0;
    st->from_bottom = 0;
}

void pi_scroll_up(PiScrollState *st, int lines) {
    if (!st || lines <= 0) return;
    if (st->last_max_scroll <= 0) return;
    if (!st->pinned) {
        st->pinned = true;
        st->top_line = st->last_max_scroll;
    }
    st->top_line -= lines;
    if (st->top_line < 0) st->top_line = 0;
    st->from_bottom = st->last_max_scroll - st->top_line;
    if (st->from_bottom < 0) st->from_bottom = 0;
}

void pi_scroll_down(PiScrollState *st, int lines) {
    if (!st || lines <= 0 || !st->pinned) return;
    st->top_line += lines;
    if (st->top_line >= st->last_max_scroll) {
        st->pinned = false;
        st->top_line = st->last_max_scroll;
        st->from_bottom = 0;
    } else {
        st->from_bottom = st->last_max_scroll - st->top_line;
    }
}

int pi_scroll_resolve(PiScrollState *st, int total_lines, int view_h) {
    int max_scroll = total_lines > view_h ? total_lines - view_h : 0;
    if (!st) return max_scroll;
    st->last_max_scroll = max_scroll;
    if (max_scroll <= 0) {
        st->pinned = false;
        st->top_line = 0;
        st->from_bottom = 0;
        return 0;
    }
    if (!st->pinned) {
        st->top_line = max_scroll;
        st->from_bottom = 0;
        return max_scroll;
    }
    if (st->top_line < 0) st->top_line = 0;
    if (st->top_line > max_scroll) {
        st->top_line = max_scroll;
        st->pinned = false;
    }
    st->from_bottom = max_scroll - st->top_line;
    return st->top_line;
}

static void normalize_sel_coords(int r0, int c0, int r1, int c1, int max_row,
                                 int *sr0, int *sc0, int *sr1, int *sc1) {
    if (r0 > r1 || (r0 == r1 && c0 > c1)) {
        int tr = r0; r0 = r1; r1 = tr;
        int tc = c0; c0 = c1; c1 = tc;
    }
    if (r0 < 0) { r0 = 0; c0 = 0; }
    if (c0 < 0) c0 = 0;
    if (r1 > max_row) { r1 = max_row; c1 = INT_MAX; }
    if (c1 < 0) c1 = 0;
    *sr0 = r0; *sc0 = c0; *sr1 = r1; *sc1 = c1;
}

static size_t ansi_seq_len(const char *p) {
    if (p[0] != 0x1b) return 0;
    if (p[1] == '[') {
        size_t i = 2;
        while (p[i] && !((unsigned char)p[i] >= 0x40 && (unsigned char)p[i] <= 0x7E)) i++;
        if (p[i]) i++;
        return i;
    }
    if (p[1] == ']') {
        size_t i = 2;
        while (p[i]) {
            if (p[i] == 0x07) { i++; break; }
            if (p[i] == 0x1b && p[i + 1] == '\\') { i += 2; break; }
            i++;
        }
        return i;
    }
    return 0;
}

static size_t utf8_char_len(const unsigned char *p) {
    if (*p < 0x80) return 1;
    if ((*p & 0xE0) == 0xC0) return p[1] ? 2 : 1;
    if ((*p & 0xF0) == 0xE0) return (p[1] && p[2]) ? 3 : 1;
    if ((*p & 0xF8) == 0xF0) return (p[1] && p[2] && p[3]) ? 4 : 1;
    return 1;
}

char *pi_screen_extract_selection(const PiScreen *sc, int r0, int c0, int r1, int c1) {
    if (!sc || sc->line_count == 0) return NULL;
    int max_row = (int)sc->line_count - 1;
    int sr0, sc0, sr1, sc1;
    normalize_sel_coords(r0, c0, r1, c1, max_row, &sr0, &sc0, &sr1, &sc1);
    if (sr0 > max_row || sr1 < 0) return NULL;

    StrBuf out;
    sb_init(&out);
    for (int r = sr0; r <= sr1; r++) {
        if (r > sr0) sb_putc(&out, '\n');
        const char *line = sc->lines[r] ? sc->lines[r] : "";
        int start_col = (r == sr0) ? sc0 : 0;
        int end_col = (r == sr1) ? sc1 : INT_MAX;
        StrBuf rbuf;
        sb_init(&rbuf);
        int col = 0;
        const char *p = line;
        while (*p) {
            size_t alen = ansi_seq_len(p);
            if (alen > 0) {
                p += alen;
                continue;
            }
            size_t clen = utf8_char_len((const unsigned char *)p);
            if (clen == 1 && (unsigned char)*p < 32) {
                p++;
                continue;
            }
            if (col >= start_col && col <= end_col) {
                sb_putn(&rbuf, p, clen);
            }
            col++;
            p += clen;
        }
        while (rbuf.len > 0 && rbuf.data[rbuf.len - 1] == ' ') {
            rbuf.data[--rbuf.len] = '\0';
        }
        if (rbuf.len > 0) sb_putn(&out, rbuf.data, rbuf.len);
        sb_free(&rbuf);
    }
    if (out.len == 0) {
        sb_free(&out);
        return NULL;
    }
    return sb_take(&out);
}

void pi_screen_apply_selection(PiScreen *sc, int r0, int c0, int r1, int c1) {
    if (!sc || sc->line_count == 0) return;
    int max_row = (int)sc->line_count - 1;
    int sr0, sc0, sr1, sc1;
    normalize_sel_coords(r0, c0, r1, c1, max_row, &sr0, &sc0, &sr1, &sc1);
    if (sr0 > max_row || sr1 < 0) return;

    for (int r = sr0; r <= sr1; r++) {
        const char *line = sc->lines[r];
        if (!line) continue;
        int start_col = (r == sr0) ? sc0 : 0;
        int end_col = (r == sr1) ? sc1 : INT_MAX;
        StrBuf nb;
        sb_init(&nb);
        int col = 0;
        bool in_sel = false;
        const char *p = line;
        while (*p) {
            size_t alen = ansi_seq_len(p);
            if (alen > 0) {
                sb_putn(&nb, p, alen);
                /* Re-apply reverse-video if an SGR reset appears inside the selection */
                if (in_sel && alen == 4 && strncmp(p, "\x1b[0m", 4) == 0) {
                    sb_puts(&nb, "\x1b[7m");
                } else if (in_sel && alen == 3 && strncmp(p, "\x1b[m", 3) == 0) {
                    sb_puts(&nb, "\x1b[7m");
                }
                p += alen;
                continue;
            }
            size_t clen = utf8_char_len((const unsigned char *)p);
            if (clen == 1 && (unsigned char)*p < 32) {
                sb_putc(&nb, *p++);
                continue;
            }
            bool want = (col >= start_col && col <= end_col);
            if (want && !in_sel) {
                sb_puts(&nb, "\x1b[7m");
                in_sel = true;
            } else if (!want && in_sel) {
                sb_puts(&nb, "\x1b[27m");
                in_sel = false;
            }
            sb_putn(&nb, p, clen);
            col++;
            p += clen;
        }
        if (in_sel) sb_puts(&nb, "\x1b[27m");
        free(sc->lines[r]);
        sc->lines[r] = sb_take(&nb);
    }
}

void pi_screen_copy_osc52(const char *text) {
    if (!text || !text[0]) return;
    size_t len = strlen(text);
    if (len > 65536) len = 65536;
    char *b64 = pi_base64_encode((const uint8_t *)text, len);
    if (!b64) return;
    StrBuf seq;
    sb_init(&seq);
    sb_printf(&seq, "\x1b]52;c;%s\x07", b64);
    free(b64);
    write_all(seq.data, seq.len);
    sb_free(&seq);
}
