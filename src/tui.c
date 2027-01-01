#include "tui.h"
#include "acp.h"
#include "context.h"
#include "json.h"
#include "keybindings.h"
#include "oauth.h"
#include "rebuild.h"
#include "screen.h"
#include "settings.h"
#include "theme.h"

#undef PI_BG_USER
#undef PI_BG_TOOL_OK
#undef PI_BG_TOOL_ERR
#undef PI_BG_MODAL
#undef PI_BG_SEL
#undef PI_FG_TEXT
#undef PI_FG_DIM
#undef PI_FG_AMBER
#undef PI_FG_CYAN
#undef PI_FG_GREEN
#undef PI_FG_RED
#undef PI_FG_PURPLE
#undef PI_FG_BLUE
#undef PI_FG_BORDER

#define PI_BG_USER     (pi_theme_active()->bg_user)
#define PI_BG_TOOL_OK  (pi_theme_active()->bg_tool_ok)
#define PI_BG_TOOL_ERR (pi_theme_active()->bg_tool_err)
#define PI_BG_MODAL    (pi_theme_active()->bg_modal)
#define PI_BG_SEL      (pi_theme_active()->bg_sel)
#define PI_FG_TEXT     (pi_theme_active()->fg_text)
#define PI_FG_DIM      (pi_theme_active()->fg_dim)
#define PI_FG_AMBER    (pi_theme_active()->fg_amber)
#define PI_FG_CYAN     (pi_theme_active()->fg_cyan)
#define PI_FG_GREEN    (pi_theme_active()->fg_green)
#define PI_FG_RED      (pi_theme_active()->fg_red)
#define PI_FG_PURPLE   (pi_theme_active()->fg_purple)
#define PI_FG_BLUE     (pi_theme_active()->fg_blue)
#define PI_FG_BORDER   (pi_theme_active()->fg_border)

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "pi_version.h"
#define PI_TUI_VERSION PI_VERSION

/* ---------- Key Decoding (shared enum in keybindings.h) ---------- */
typedef PiKeyKind KeyKind;
#define KEY_NONE        PI_KEY_NONE
#define KEY_CHAR        PI_KEY_CHAR
#define KEY_ENTER       PI_KEY_ENTER
#define KEY_ALT_ENTER   PI_KEY_ALT_ENTER
#define KEY_NEWLINE     PI_KEY_NEWLINE
#define KEY_BACKSPACE   PI_KEY_BACKSPACE
#define KEY_DELETE      PI_KEY_DELETE
#define KEY_TAB         PI_KEY_TAB
#define KEY_SHIFT_TAB   PI_KEY_SHIFT_TAB
#define KEY_ESC         PI_KEY_ESC
#define KEY_UP          PI_KEY_UP
#define KEY_DOWN        PI_KEY_DOWN
#define KEY_LEFT        PI_KEY_LEFT
#define KEY_RIGHT       PI_KEY_RIGHT
#define KEY_HOME        PI_KEY_HOME
#define KEY_END         PI_KEY_END
#define KEY_PGUP        PI_KEY_PGUP
#define KEY_PGDN        PI_KEY_PGDN
#define KEY_ALT_LEFT    PI_KEY_ALT_LEFT
#define KEY_ALT_RIGHT   PI_KEY_ALT_RIGHT
#define KEY_ALT_CHAR    PI_KEY_ALT_CHAR
#define KEY_CTRL_CHAR   PI_KEY_CTRL_CHAR
#define KEY_CTRL_A      PI_KEY_CTRL_A
#define KEY_CTRL_C      PI_KEY_CTRL_C
#define KEY_CTRL_D      PI_KEY_CTRL_D
#define KEY_CTRL_E      PI_KEY_CTRL_E
#define KEY_CTRL_J      PI_KEY_CTRL_J
#define KEY_CTRL_K      PI_KEY_CTRL_K
#define KEY_CTRL_L      PI_KEY_CTRL_L
#define KEY_CTRL_O      PI_KEY_CTRL_O
#define KEY_CTRL_P      PI_KEY_CTRL_P
#define KEY_CTRL_S      PI_KEY_CTRL_S
#define KEY_CTRL_T      PI_KEY_CTRL_T
#define KEY_CTRL_U      PI_KEY_CTRL_U
#define KEY_CTRL_W      PI_KEY_CTRL_W
#define KEY_PASTE_START PI_KEY_PASTE_START
#define KEY_PASTE_END   PI_KEY_PASTE_END
#define KEY_MOUSE_UP      PI_KEY_MOUSE_UP
#define KEY_MOUSE_DOWN    PI_KEY_MOUSE_DOWN
#define KEY_MOUSE_PRESS   PI_KEY_MOUSE_PRESS
#define KEY_MOUSE_DRAG    PI_KEY_MOUSE_DRAG
#define KEY_MOUSE_RELEASE PI_KEY_MOUSE_RELEASE

typedef struct KeyEvent {
    KeyKind kind;
    unsigned char ch;
    int mx;
    int my;
} KeyEvent;

static bool tui_is_foreground_tty(void) {
    pid_t fg = tcgetpgrp(STDIN_FILENO);
    if (fg < 0) return true; /* non-job-control PTY (e.g. test harnesses) */
    pid_t me = getpgrp();
    if (fg == me) return true;
    /* Reclaim controlling TTY if foreground PGID died (e.g. orphaned subprocess). */
    if (fg > 0 && kill(-fg, 0) != 0 && errno == ESRCH) {
        void (*old_ttou)(int) = signal(SIGTTOU, SIG_IGN);
        int rc = tcsetpgrp(STDIN_FILENO, me);
        signal(SIGTTOU, old_ttou);
        if (rc == 0) return true;
    }
    return false;
}

static bool read_byte_timeout(unsigned char *out, int timeout_ms) {
    if (!tui_is_foreground_tty()) {
        if (timeout_ms > 0) {
            struct pollfd pf = { .fd = -1, .events = 0, .revents = 0 };
            (void)poll(&pf, 0, timeout_ms > 50 ? 50 : timeout_ms);
        }
        return false;
    }
    struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN, .revents = 0 };
    int pr = poll(&pfd, 1, timeout_ms);
    if (pr <= 0) return false;
    if (!tui_is_foreground_tty()) return false;
    return read(STDIN_FILENO, out, 1) == 1;
}

static KeyEvent g_pushback_ev = { .kind = KEY_NONE, .ch = 0, .mx = 0, .my = 0 };

static KeyEvent poll_key(int timeout_ms) {
    if (g_pushback_ev.kind != KEY_NONE) {
        KeyEvent saved = g_pushback_ev;
        g_pushback_ev.kind = KEY_NONE;
        return saved;
    }
    KeyEvent ev = { .kind = KEY_NONE, .ch = 0 };
    unsigned char c = 0;
    if (!read_byte_timeout(&c, timeout_ms)) return ev;

    if (c == '\r') { ev.kind = KEY_ENTER; return ev; }
    if (c == '\n') { ev.kind = KEY_CTRL_J; return ev; }
    if (c == '\t') { ev.kind = KEY_TAB; return ev; }
    if (c == 127 || c == 8) { ev.kind = KEY_BACKSPACE; return ev; }
    if (c == 1)  { ev.kind = KEY_CTRL_A; return ev; }
    if (c == 3)  { ev.kind = KEY_CTRL_C; return ev; }
    if (c == 4)  { ev.kind = KEY_CTRL_D; return ev; }
    if (c == 5)  { ev.kind = KEY_CTRL_E; return ev; }
    if (c == 11) { ev.kind = KEY_CTRL_K; return ev; }
    if (c == 12) { ev.kind = KEY_CTRL_L; return ev; }
    if (c == 15) { ev.kind = KEY_CTRL_O; return ev; }
    if (c == 16) { ev.kind = KEY_CTRL_P; return ev; }
    if (c == 19) { ev.kind = KEY_CTRL_S; return ev; }
    if (c == 20) { ev.kind = KEY_CTRL_T; return ev; }
    if (c == 21) { ev.kind = KEY_CTRL_U; return ev; }
    if (c == 23) { ev.kind = KEY_CTRL_W; return ev; }
    if (c >= 1 && c <= 26) {
        ev.kind = KEY_CTRL_CHAR;
        ev.ch = (unsigned char)('a' + (c - 1));
        return ev;
    }

    if (c == 27) {
        unsigned char s1 = 0;
        if (!read_byte_timeout(&s1, 25)) {
            ev.kind = KEY_ESC;
            return ev;
        }
        if (s1 == '\r' || s1 == '\n') { ev.kind = KEY_ALT_ENTER; return ev; }
        if (s1 == 'b') { ev.kind = KEY_ALT_LEFT; return ev; }
        if (s1 == 'f') { ev.kind = KEY_ALT_RIGHT; return ev; }
        if (s1 != '[' && s1 >= 33 && s1 <= 126) {
            ev.kind = KEY_ALT_CHAR;
            ev.ch = s1;
            return ev;
        }
        if (s1 == '[') {
            unsigned char s2 = 0;
            if (!read_byte_timeout(&s2, 25)) { ev.kind = KEY_ESC; return ev; }
            if (s2 == 'A') { ev.kind = KEY_UP; return ev; }
            if (s2 == 'B') { ev.kind = KEY_DOWN; return ev; }
            if (s2 == 'C') { ev.kind = KEY_RIGHT; return ev; }
            if (s2 == 'D') { ev.kind = KEY_LEFT; return ev; }
            if (s2 == 'H') { ev.kind = KEY_HOME; return ev; }
            if (s2 == 'F') { ev.kind = KEY_END; return ev; }
            if (s2 == 'Z') { ev.kind = KEY_SHIFT_TAB; return ev; }
            if (s2 == '<') {
                /* SGR mouse event: ESC[<btn;x;yM or m */
                char mseq[48];
                int mlen = 0;
                while (mlen < 46) {
                    unsigned char nx = 0;
                    if (!read_byte_timeout(&nx, 15)) break;
                    mseq[mlen++] = (char)nx;
                    if (nx == 'M' || nx == 'm') break;
                }
                mseq[mlen] = '\0';
                int btn = 0, mx = 0, my = 0;
                char term = 0;
                if (sscanf(mseq, "%d;%d;%d%c", &btn, &mx, &my, &term) == 4) {
                    ev.mx = mx;
                    ev.my = my;
                    if (btn == 64 && term == 'M') { ev.kind = KEY_MOUSE_UP; return ev; }
                    if (btn == 65 && term == 'M') { ev.kind = KEY_MOUSE_DOWN; return ev; }
                    if (term == 'm') { ev.kind = KEY_MOUSE_RELEASE; return ev; }
                    if ((btn & 3) == 0 && (btn & 32) != 0 && term == 'M') { ev.kind = KEY_MOUSE_DRAG; return ev; }
                    if ((btn & 3) == 0 && (btn & 32) == 0 && term == 'M') { ev.kind = KEY_MOUSE_PRESS; return ev; }
                }
                return ev;
            }
            /* Extended CSI sequences: e.g. 3~, 5~, 6~, 1;3C, 13;2u, 200~ */
            char seq[32];
            int len = 0;
            seq[len++] = (char)s2;
            while (len < 30 && !((unsigned char)seq[len - 1] >= 0x40 && (unsigned char)seq[len - 1] <= 0x7E)) {
                unsigned char nx = 0;
                if (!read_byte_timeout(&nx, 15)) break;
                seq[len++] = (char)nx;
            }
            seq[len] = '\0';
            if (strcmp(seq, "3~") == 0) { ev.kind = KEY_DELETE; return ev; }
            if (strcmp(seq, "5~") == 0) { ev.kind = KEY_PGUP; return ev; }
            if (strcmp(seq, "6~") == 0) { ev.kind = KEY_PGDN; return ev; }
            if (strcmp(seq, "1~") == 0 || strcmp(seq, "7~") == 0) { ev.kind = KEY_HOME; return ev; }
            if (strcmp(seq, "4~") == 0 || strcmp(seq, "8~") == 0) { ev.kind = KEY_END; return ev; }
            if (strcmp(seq, "1;3D") == 0 || strcmp(seq, "1;5D") == 0) { ev.kind = KEY_ALT_LEFT; return ev; }
            if (strcmp(seq, "1;3C") == 0 || strcmp(seq, "1;5C") == 0) { ev.kind = KEY_ALT_RIGHT; return ev; }
            if (strcmp(seq, "13;2u") == 0 || strcmp(seq, "27;2;13~") == 0) { ev.kind = KEY_NEWLINE; return ev; }
            if (strcmp(seq, "13;3u") == 0 || strcmp(seq, "27;3;13~") == 0) { ev.kind = KEY_ALT_ENTER; return ev; }
            if (strcmp(seq, "200~") == 0) { ev.kind = KEY_PASTE_START; return ev; }
            if (strcmp(seq, "201~") == 0) { ev.kind = KEY_PASTE_END; return ev; }
            return ev;
        }
        ev.kind = KEY_ESC;
        return ev;
    }

    if (c >= 32) {
        ev.kind = KEY_CHAR;
        ev.ch = c;
    }
    return ev;
}

/* ---------- Transcript Model ---------- */
typedef enum ItemKind {
    ITEM_USER = 0,
    ITEM_THINKING,
    ITEM_ASSISTANT,
    ITEM_TOOL,
    ITEM_NOTICE,
    ITEM_ERROR
} ItemKind;

typedef struct TuiItem {
    ItemKind kind;
    StrBuf text;
    /* Tool card metadata */
    char tool_id[64];
    char tool_name[64];
    char tool_summary[160];
    bool tool_running;
    bool tool_error;
    int64_t tool_elapsed_ms;
    int64_t tool_start_ms;
    bool tool_is_batch;
    size_t batch_done;
    size_t batch_total;
    size_t batch_ok;
    size_t batch_err;
    double batch_tok_s;
    double batch_cost_usd;
    char pending_todo_action[16];
    char pending_todo_text[128];
    int pending_todo_id;
} TuiItem;

typedef struct TuiWorkerFeedItem {
    char role[48];
    bool ok;
    int64_t elapsed_ms;
    double tok_per_sec;
} TuiWorkerFeedItem;

typedef struct TuiStepItem {
    int id;
    bool done;
    char text[128];
} TuiStepItem;

/* ---------- Slash Commands ---------- */
typedef struct SlashEntry {
    const char *name;
    const char *desc;
} SlashEntry;

static const SlashEntry kBuiltinSlash[] = {
    { "model",    "Open interactive model selector (Ctrl+L)" },
    { "thinking", "Select thinking/reasoning level (Shift+Tab)" },
    { "login",    "Configure provider API key in ~/.pi/auth.json" },
    { "logout",   "Remove saved provider API key" },
    { "resume",   "Browse and load a saved session" },
    { "sessions", "Alias for /resume" },
    { "tree",     "Rewind/branch session to an earlier message" },
    { "rewind",   "Alias for /tree" },
    { "fork",     "Fork current session into a new JSONL file" },
    { "name",     "Set or show session display name" },
    { "cwd",      "Switch working directory/worktree (/cwd <path>)" },
    { "max-turns","Set turn limit per prompt (/max-turns <N|unlimited>)" },
    { "offload",  "Offload heavy commands (/offload <noosfera|none>)" },
    { "mode",     "Switch mode (default|plan|review|fast)" },
    { "theme",    "Switch TUI theme (dark|light|orbital|blood|<file>)" },
    { "copy",     "Copy last assistant reply to clipboard" },
    { "templates","List loaded prompt templates" },
    { "new",      "Start a fresh session" },
    { "clear",    "Clear transcript and start fresh session" },
    { "compact",  "Summarize older messages (/compact [focus])" },
    { "pin",      "Pin context note across compactions (/pin <text>)" },
    { "pins",     "Show pinned context notes" },
    { "unpin",    "Remove pinned note (/unpin <N|all>)" },
    { "steer",    "Steer active run at next turn (/steer <msg>)" },
    { "queue",    "Queue follow-up after current run (/queue <msg>)" },
    { "settings", "Toggle UI preferences and save defaults" },
    { "hotkeys",  "Show keyboard shortcuts" },
    { "paste",    "Attach image from clipboard (macOS) for vision models" },
    { "mcp",      "Show configured MCP servers and connected tools" },
    { "goal",     "Manage active goal (/goal [status|add|done|cancel|<text>])" },
    { "subagents","Show recent subagent runs in this session" },
    { "ext",      "List compiled-in extensions" },
    { "rebuild",  "Recompile pi-c + extensions with FTLC and restart" },
    { "export",   "Export current session to HTML" },
    { "help",     "Show available commands" },
    { "quit",     "Exit pi-c" },
    { NULL, NULL }
};

/* Providers are sourced dynamically from pi_provider_names() */

/* ---------- Modal Overlays ---------- */
typedef enum ModalKind {
    MODAL_NONE = 0,
    MODAL_MODEL,
    MODAL_LOGIN_METHOD,
    MODAL_LOGIN_OAUTH,
    MODAL_OAUTH_FLOW,
    MODAL_LOGIN_PROVIDER,
    MODAL_LOGIN_KEY,
    MODAL_LOGOUT,
    MODAL_THINKING,
    MODAL_RESUME,
    MODAL_TREE,
    MODAL_SETTINGS,
    MODAL_HOTKEYS,
    MODAL_CONFIRM
} ModalKind;

typedef struct TuiState {
    PiAgent *ag;
    PiScreen sc;
    PiSettings settings;
    PiKeybindings kb;
    const char *argv0;

    TuiItem *items;
    size_t item_count;
    size_t item_cap;
    int active_think_idx;
    int active_asst_idx;

    /* Editor state */
    StrBuf editor;
    size_t cursor;
    bool in_paste;
    StrBuf paste_buf;
    char *history[200];
    int hist_count;
    int hist_idx;

    /* Mouse drag-selection state */
    bool sel_active;
    bool sel_has;
    int sel_r0, sel_c0, sel_r1, sel_c1;

    /* Autocomplete state */
    bool ac_active;
    bool ac_is_file;
    int ac_sel;
    char *ac_files[512];
    size_t ac_file_count;
    bool ac_files_loaded;
    char ac_match_buf[64][256];
    char ac_match_desc[64][128];
    size_t ac_match_count;

    /* Scroll state */
    PiScrollState scroll;

    /* Streaming state */
    bool busy;
    int64_t busy_start_ms;
    int spinner_frame;
    int64_t last_tick_ms;
    int64_t turn_start_ms;
    int64_t phase_start_ms;
    int active_turn;
    int64_t first_token_ms;
    int64_t last_render_ms;
    const char *busy_phase;
    char busy_phase_buf[64];
    int64_t last_ttft_ms;
    int64_t last_total_ms;

    /* Live subagent / swarm progress dock */
    bool swarm_live;
    char swarm_label[96];
    size_t swarm_done;
    size_t swarm_total;
    size_t swarm_active;
    size_t swarm_ok;
    size_t swarm_err;
    double swarm_sum_tok_s;
    double swarm_cost_usd;
    int64_t swarm_start_ms;
    int64_t swarm_last_render_ms;
    TuiWorkerFeedItem swarm_feed[4];
    size_t swarm_feed_count;

    /* In-session todo checklist mirror for live Steps dock */
    TuiStepItem tui_todos[32];
    size_t tui_todo_count;
    int tui_todo_next_id;

    /* Toast message in footer */
    char toast[160];
    int64_t toast_until_ms;

    /* Modal state */
    ModalKind modal;
    StrBuf modal_query;
    int modal_sel;
    int modal_scroll;
    bool modal_only_authed;
    char modal_provider[64];
    char oauth_status[256];
    char oauth_url[1024];
    char oauth_code[128];
    bool oauth_cancelled;
    PiSessionMeta resume_items[128];
    size_t resume_count;
    const char *confirm_title;
    const char *confirm_question;
    bool confirm_done;
    bool confirm_answer;

    /* Cached git branch & startup resource summary */
    char git_branch[96];
    StrBuf ctx_summary;
    StrBuf skill_summary;

    /* Dual queues while streaming: steer (next turn) + follow-up/commands (after finish) */
    char *steer_queue[16];
    size_t steer_count;
    char *queued_prompts[16];
    size_t queued_count;

    /* Background AI 1-sentence session title digest */
    int title_fd;
    pid_t title_pid;
    int title_ai_count;
    StrBuf title_buf;

    char last_ui_title[128];
    bool quit;
    int64_t last_ctrl_c_ms;
} TuiState;

static volatile sig_atomic_t g_resized = 0;
static volatile sig_atomic_t g_suspend_req = 0;
static volatile sig_atomic_t g_resumed = 0;
static void on_winch(int s) { (void)s; g_resized = 1; }
static void on_tstp(int s) { (void)s; g_suspend_req = 1; }
static void on_cont(int s) { (void)s; g_resumed = 1; }

static void render_frame(TuiState *ts);

static void tui_handle_suspend_resume(TuiState *ts) {
    if (!ts) return;
    if (g_suspend_req) {
        g_suspend_req = 0;
        pi_screen_suspend(&ts->sc);
        struct sigaction sa_dfl;
        memset(&sa_dfl, 0, sizeof(sa_dfl));
        sa_dfl.sa_handler = SIG_DFL;
        sigaction(SIGTSTP, &sa_dfl, NULL);
        raise(SIGTSTP);
        /* Execution resumes here after SIGCONT (e.g. `fg`). */
        struct sigaction sa_tstp;
        memset(&sa_tstp, 0, sizeof(sa_tstp));
        sa_tstp.sa_handler = on_tstp;
        sigaction(SIGTSTP, &sa_tstp, NULL);
        g_resumed = 0;
        g_resized = 1;
        (void)pi_screen_resume(&ts->sc);
        render_frame(ts);
        return;
    }
    if (g_resumed) {
        g_resumed = 0;
        g_resized = 1;
        if (!ts->sc.raw_active || !ts->sc.alt_active) {
            (void)pi_screen_resume(&ts->sc);
        }
        render_frame(ts);
    }
}

static TuiState *g_tui = NULL;

static const char *kSpinner[] = { "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏" };

static void set_toast(TuiState *ts, const char *msg) {
    snprintf(ts->toast, sizeof(ts->toast), "%s", msg ? msg : "");
    ts->toast_until_ms = pi_now_ms() + 3000;
}

static void save_active_model_settings(TuiState *ts) {
    if (!ts || !ts->ag || !ts->ag->model) return;
    snprintf(ts->settings.default_provider, sizeof(ts->settings.default_provider), "%s", ts->ag->model->provider);
    snprintf(ts->settings.default_model, sizeof(ts->settings.default_model), "%s", ts->ag->model->id);
    snprintf(ts->settings.default_thinking, sizeof(ts->settings.default_thinking), "%s", pi_thinking_name(ts->ag->thinking));
    pi_settings_save(&ts->settings);
}

static const char *thinking_border_color(PiThinkingLevel tl) {
    switch (tl) {
        case PI_THINK_MINIMAL: return PI_FG_DIM;
        case PI_THINK_LOW: return PI_FG_BLUE;
        case PI_THINK_MEDIUM: return PI_FG_AMBER;
        case PI_THINK_HIGH: return PI_FG_PURPLE;
        case PI_THINK_XHIGH: return PI_FG_RED;
        default: return PI_FG_BORDER;
    }
}

static TuiItem *add_item(TuiState *ts, ItemKind kind, const char *text) {
    if (ts->item_count == ts->item_cap) {
        size_t ncap = ts->item_cap ? ts->item_cap * 2 : 32;
        TuiItem *ni = (TuiItem *)realloc(ts->items, ncap * sizeof(TuiItem));
        if (!ni) return NULL;
        ts->items = ni;
        ts->item_cap = ncap;
    }
    TuiItem *it = &ts->items[ts->item_count++];
    memset(it, 0, sizeof(*it));
    sb_init(&it->text);
    it->kind = kind;
    if (text) sb_puts(&it->text, text);
    return it;
}

static void clear_items(TuiState *ts) {
    for (size_t i = 0; i < ts->item_count; i++) sb_free(&ts->items[i].text);
    free(ts->items);
    ts->items = NULL;
    ts->item_count = 0;
    ts->item_cap = 0;
    ts->active_think_idx = -1;
    ts->active_asst_idx = -1;
    pi_scroll_reset(&ts->scroll);
}

static void summarize_tool_args(const char *name, const char *args_json, char *out, size_t cap) {
    pi_tui_format_tool_summary(name, args_json, out, cap);
}

static bool is_compact_ro_tool(const char *name) {
    if (!name || !name[0]) return false;
    return strcmp(name, "read") == 0 || strcmp(name, "grep") == 0 ||
           strcmp(name, "find") == 0 || strcmp(name, "ls") == 0 ||
           strcmp(name, "read_outline") == 0 || strcmp(name, "lsp") == 0 ||
           strcmp(name, "bash_status") == 0 || strcmp(name, "swarm_read") == 0;
}

static size_t count_text_lines(const char *s) {
    if (!s || !s[0]) return 0;
    size_t n = 1;
    for (const char *p = s; *p; p++) {
        if (*p == '\n') n++;
    }
    size_t l = strlen(s);
    if (l > 0 && s[l - 1] == '\n' && n > 1) n--;
    return n;
}

static void populate_items_from_session(TuiState *ts) {
    clear_items(ts);
    for (size_t i = 0; i < ts->ag->session.msg_count; i++) {
        const PiMessage *m = &ts->ag->session.messages[i];
        for (size_t j = 0; j < m->block_count; j++) {
            const PiContentBlock *b = &m->blocks[j];
            if (m->role == PI_ROLE_USER && b->type == PI_BLOCK_TEXT) {
                add_item(ts, ITEM_USER, b->text);
            } else if (m->role == PI_ROLE_ASSISTANT && b->type == PI_BLOCK_THINKING) {
                add_item(ts, ITEM_THINKING, b->text);
            } else if (m->role == PI_ROLE_ASSISTANT && b->type == PI_BLOCK_TEXT) {
                add_item(ts, ITEM_ASSISTANT, b->text);
            } else if (m->role == PI_ROLE_ASSISTANT && b->type == PI_BLOCK_TOOL_CALL) {
                TuiItem *it = add_item(ts, ITEM_TOOL, "");
                if (it) {
                    snprintf(it->tool_id, sizeof(it->tool_id), "%s", b->id ? b->id : "");
                    snprintf(it->tool_name, sizeof(it->tool_name), "%s", b->name ? b->name : "tool");
                    summarize_tool_args(it->tool_name, b->args_json, it->tool_summary, sizeof(it->tool_summary));
                }
            } else if (b->type == PI_BLOCK_TOOL_RESULT) {
                /* Match back to latest tool item with same id */
                TuiItem *target = NULL;
                for (int k = (int)ts->item_count - 1; k >= 0; k--) {
                    if (ts->items[k].kind == ITEM_TOOL && b->id && strcmp(ts->items[k].tool_id, b->id) == 0) {
                        target = &ts->items[k];
                        break;
                    }
                }
                if (!target) {
                    target = add_item(ts, ITEM_TOOL, "");
                    if (target) snprintf(target->tool_name, sizeof(target->tool_name), "%s", b->name ? b->name : "tool");
                }
                if (target) {
                    sb_reset(&target->text);
                    sb_puts(&target->text, b->text ? b->text : "");
                    target->tool_error = b->is_error;
                    target->tool_running = false;
                }
            }
        }
    }
}

static void detect_git_branch(TuiState *ts) {
    ts->git_branch[0] = '\0';
    StrBuf cmd;
    sb_init(&cmd);
    sb_printf(&cmd, "git -C \"%s\" rev-parse --abbrev-ref HEAD 2>/dev/null", ts->ag->cwd);
    FILE *p = popen(cmd.data, "r");
    sb_free(&cmd);
    if (!p) return;
    if (fgets(ts->git_branch, sizeof(ts->git_branch), p)) {
        size_t l = strlen(ts->git_branch);
        while (l > 0 && (ts->git_branch[l - 1] == '\n' || ts->git_branch[l - 1] == '\r')) ts->git_branch[--l] = '\0';
    }
    pclose(p);
}

static void collect_startup_info(TuiState *ts) {
    sb_reset(&ts->ctx_summary);
    const char *files[] = { "AGENTS.md", "CLAUDE.md", ".pi/SYSTEM.md", NULL };
    for (int i = 0; files[i]; i++) {
        char *p = pi_path_join(ts->ag->cwd, files[i]);
        if (pi_file_exists(p)) {
            if (ts->ctx_summary.len > 0) sb_puts(&ts->ctx_summary, ", ");
            sb_puts(&ts->ctx_summary, files[i]);
        }
        free(p);
    }
    sb_reset(&ts->skill_summary);
    StrBuf raw_sk;
    sb_init(&raw_sk);
    pi_context_list_skills(ts->ag->cwd, &raw_sk);
    if (raw_sk.data && raw_sk.len > 0) {
        char *p = raw_sk.data;
        while (*p) {
            if (pi_starts_with(p, "- ")) {
                p += 2;
                const char *sp = strchr(p, ' ');
                if (sp) {
                    if (ts->skill_summary.len > 0) sb_puts(&ts->skill_summary, ", ");
                    sb_putn(&ts->skill_summary, p, (size_t)(sp - p));
                }
            }
            char *nl = strchr(p, '\n');
            if (!nl) break;
            p = nl + 1;
        }
    }
    sb_free(&raw_sk);
}

static void scan_workspace_files_rec(const char *root, const char *dir, TuiState *ts, int depth) {
    if (depth > 5 || ts->ac_file_count >= 512) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && ts->ac_file_count < 512) {
        if (ent->d_name[0] == '.') continue;
        if (strcmp(ent->d_name, "node_modules") == 0 || strcmp(ent->d_name, "target") == 0 ||
            strcmp(ent->d_name, "dist") == 0 || strcmp(ent->d_name, "__pycache__") == 0) continue;
        char *full = pi_path_join(dir, ent->d_name);
        struct stat st;
        if (lstat(full, &st) == 0) {
            if (S_ISDIR(st.st_mode)) {
                scan_workspace_files_rec(root, full, ts, depth + 1);
            } else {
                const char *rel = full;
                size_t rl = strlen(root);
                if (pi_starts_with(full, root) && full[rl] == '/') rel = full + rl + 1;
                ts->ac_files[ts->ac_file_count++] = pi_strdup(rel);
            }
        }
        free(full);
    }
    closedir(d);
}

static void ensure_files_loaded(TuiState *ts) {
    if (ts->ac_files_loaded) return;
    ts->ac_files_loaded = true;
    ts->ac_file_count = 0;
    scan_workspace_files_rec(ts->ag->cwd, ts->ag->cwd, ts, 0);
}

/* ---------- Inline Markdown & Code Syntax Highlighting ---------- */
static bool is_code_keyword(const char *w, size_t len) {
    static const char *const kWords[] = {
        "if", "else", "for", "while", "do", "switch", "case", "break", "continue",
        "return", "struct", "typedef", "enum", "union", "const", "static", "extern",
        "void", "int", "char", "long", "short", "float", "double", "bool", "size_t",
        "true", "false", "null", "NULL", "nil", "None", "True", "False",
        "function", "async", "await", "let", "var", "import", "export", "from",
        "class", "def", "fn", "pub", "mut", "match", "try", "catch", "throw",
        "new", "this", "self", "sizeof", "include", "define", "ifdef", "endif",
        "package", "func", "defer", "go", "select", "range", "type", "interface",
        "echo", "fi", "then", "done", "esac", "local", NULL
    };
    for (int i = 0; kWords[i]; i++) {
        if (strlen(kWords[i]) == len && strncmp(w, kWords[i], len) == 0) return true;
    }
    return false;
}

static void style_code_line(const char *line, StrBuf *out) {
    for (size_t i = 0; line[i]; ) {
        if ((line[i] == '/' && line[i + 1] == '/') ||
            (line[i] == '#' && (i == 0 || line[i - 1] == ' ' || line[i - 1] == '\t'))) {
            sb_puts(out, PI_FG_DIM);
            sb_puts(out, line + i);
            sb_puts(out, PI_RST);
            return;
        }
        if (line[i] == '"' || line[i] == '\'') {
            char q = line[i];
            size_t j = i + 1;
            while (line[j] && line[j] != q) {
                if (line[j] == '\\' && line[j + 1]) j++;
                j++;
            }
            if (line[j] == q) j++;
            sb_puts(out, PI_FG_GREEN);
            sb_putn(out, line + i, j - i);
            sb_puts(out, PI_RST);
            i = j;
            continue;
        }
        if (isdigit((unsigned char)line[i]) && (i == 0 || (!isalnum((unsigned char)line[i - 1]) && line[i - 1] != '_'))) {
            size_t j = i;
            while (isalnum((unsigned char)line[j]) || line[j] == '.' || line[j] == '_') j++;
            sb_puts(out, PI_FG_PURPLE);
            sb_putn(out, line + i, j - i);
            sb_puts(out, PI_RST);
            i = j;
            continue;
        }
        if (isalpha((unsigned char)line[i]) || line[i] == '_') {
            size_t j = i;
            while (isalnum((unsigned char)line[j]) || line[j] == '_') j++;
            if (is_code_keyword(line + i, j - i)) {
                sb_puts(out, PI_FG_CYAN);
                sb_putn(out, line + i, j - i);
                sb_puts(out, PI_RST);
            } else {
                sb_puts(out, PI_FG_TEXT);
                sb_putn(out, line + i, j - i);
                sb_puts(out, PI_RST);
            }
            i = j;
            continue;
        }
        sb_putc(out, line[i++]);
    }
}

static void style_markdown_line(const char *line, StrBuf *out, bool *in_code) {
    if (pi_starts_with(line, "```")) {
        *in_code = !(*in_code);
        sb_puts(out, PI_FG_DIM);
        sb_puts(out, line);
        sb_puts(out, PI_RST);
        return;
    }
    if (*in_code) {
        style_code_line(line, out);
        return;
    }
    if (pi_starts_with(line, "#")) {
        sb_puts(out, "\x1b[1m");
        sb_puts(out, PI_FG_CYAN);
        sb_puts(out, line);
        sb_puts(out, PI_RST);
        return;
    }
    if (pi_starts_with(line, "> ")) {
        sb_puts(out, PI_FG_DIM);
        sb_puts(out, "\x1b[3m");
        sb_puts(out, line);
        sb_puts(out, PI_RST);
        return;
    }
    const char *body = line;
    if ((pi_starts_with(line, "- ") || pi_starts_with(line, "* ")) && !pi_starts_with(line, "**")) {
        sb_puts(out, PI_FG_AMBER);
        sb_putn(out, line, 2);
        sb_puts(out, PI_RST);
        body = line + 2;
    }
    /* Inline `code` and **bold** */
    for (size_t i = 0; body[i]; i++) {
        if (body[i] == '`') {
            const char *end = strchr(body + i + 1, '`');
            if (end) {
                sb_puts(out, PI_FG_CYAN);
                sb_putn(out, body + i + 1, (size_t)(end - (body + i + 1)));
                sb_puts(out, PI_RST);
                i = (size_t)(end - body);
                continue;
            }
        }
        if (body[i] == '*' && body[i + 1] == '*') {
            const char *end = strstr(body + i + 2, "**");
            if (end) {
                sb_puts(out, "\x1b[1m");
                sb_putn(out, body + i + 2, (size_t)(end - (body + i + 2)));
                sb_puts(out, "\x1b[0m");
                i = (size_t)(end - body + 1);
                continue;
            }
        }
        sb_putc(out, body[i]);
    }
}

/* ---------- Transcript Layout Builder ---------- */
static void push_buf_line(char ***arr, size_t *cnt, size_t *cap, const char *s) {
    if (*cnt == *cap) {
        size_t ncap = *cap ? (*cap * 2) : 64;
        char **na = (char **)realloc(*arr, ncap * sizeof(char *));
        if (!na) return;
        *arr = na;
        *cap = ncap;
    }
    (*arr)[(*cnt)++] = pi_strdup(s ? s : "");
}

static char **build_transcript_lines(const TuiState *ts, int cols, size_t *out_count) {
    char **lines = NULL;
    size_t cnt = 0, cap = 0;
    StrBuf tmp;
    sb_init(&tmp);

    /* Startup Header (exact Pi style) */
    sb_reset(&tmp);
    sb_printf(&tmp, "%s\x1b[1mpi%s %sv%s · C23 + FTLC%s", PI_FG_CYAN, PI_RST, PI_FG_DIM, PI_TUI_VERSION, PI_RST);
    push_buf_line(&lines, &cnt, &cap, tmp.data);

    sb_reset(&tmp);
    sb_printf(&tmp, "%sescape interrupt · ctrl+c/ctrl+d clear/exit · / commands · ! bash · ctrl+l model · shift+tab thinking · ctrl+o expand%s",
        PI_FG_DIM, PI_RST);
    push_buf_line(&lines, &cnt, &cap, tmp.data);

    sb_reset(&tmp);
    sb_printf(&tmp, "%sPi can extend itself: write a C file in .pi/c-extensions/ and run /rebuild.%s", PI_FG_DIM, PI_RST);
    push_buf_line(&lines, &cnt, &cap, tmp.data);
    push_buf_line(&lines, &cnt, &cap, "");

    if (ts->ctx_summary.len > 0) {
        sb_reset(&tmp); sb_printf(&tmp, "%s[Context]%s", PI_FG_AMBER, PI_RST);
        push_buf_line(&lines, &cnt, &cap, tmp.data);
        sb_reset(&tmp); sb_printf(&tmp, "  %s%s%s", PI_FG_DIM, ts->ctx_summary.data, PI_RST);
        push_buf_line(&lines, &cnt, &cap, tmp.data);
        push_buf_line(&lines, &cnt, &cap, "");
    }
    if (ts->skill_summary.len > 0) {
        sb_reset(&tmp); sb_printf(&tmp, "%s[Skills]%s", PI_FG_AMBER, PI_RST);
        push_buf_line(&lines, &cnt, &cap, tmp.data);
        sb_reset(&tmp); sb_printf(&tmp, "  %s%s%s", PI_FG_DIM, ts->skill_summary.data, PI_RST);
        push_buf_line(&lines, &cnt, &cap, tmp.data);
        push_buf_line(&lines, &cnt, &cap, "");
    }
    if (ts->ag->ext.ext_count > 0) {
        sb_reset(&tmp); sb_printf(&tmp, "%s[Extensions]%s", PI_FG_AMBER, PI_RST);
        push_buf_line(&lines, &cnt, &cap, tmp.data);
        sb_reset(&tmp);
        sb_printf(&tmp, "  %s", PI_FG_DIM);
        for (size_t i = 0; i < ts->ag->ext.ext_count; i++) {
            if (i > 0) sb_puts(&tmp, ", ");
            sb_puts(&tmp, ts->ag->ext.exts[i].name);
        }
        sb_puts(&tmp, PI_RST);
        push_buf_line(&lines, &cnt, &cap, tmp.data);
        push_buf_line(&lines, &cnt, &cap, "");
    }

    int inner_w = cols - 2;
    if (inner_w < 16) inner_w = 16;

    for (size_t i = 0; i < ts->item_count; i++) {
        const TuiItem *it = &ts->items[i];
        if (it->kind == ITEM_USER) {
            size_t wn = 0;
            char **wl = pi_wrap_text(it->text.data ? it->text.data : "", inner_w, &wn);
            sb_reset(&tmp); pi_append_padded_line(&tmp, "", PI_BG_USER, cols, 1);
            push_buf_line(&lines, &cnt, &cap, tmp.data);
            for (size_t k = 0; k < wn; k++) {
                StrBuf styled; sb_init(&styled);
                sb_printf(&styled, "%s%s%s", PI_FG_TEXT, wl[k], PI_RST);
                sb_reset(&tmp);
                pi_append_padded_line(&tmp, styled.data, PI_BG_USER, cols, 1);
                sb_free(&styled);
                push_buf_line(&lines, &cnt, &cap, tmp.data);
            }
            sb_reset(&tmp); pi_append_padded_line(&tmp, "", PI_BG_USER, cols, 1);
            push_buf_line(&lines, &cnt, &cap, tmp.data);
            pi_free_wrapped(wl, wn);
            push_buf_line(&lines, &cnt, &cap, "");
        } else if (it->kind == ITEM_THINKING) {
            size_t tlines = count_text_lines(it->text.data ? it->text.data : "");
            if (!ts->settings.show_thinking) {
                sb_reset(&tmp);
                sb_printf(&tmp, "  %s◇ \x1b[3mThought (%zu lines · ctrl+t to show)%s",
                    PI_FG_DIM, tlines, PI_RST);
                push_buf_line(&lines, &cnt, &cap, tmp.data);
            } else {
                bool is_active_think = ts->busy && ((int)i == ts->active_think_idx);
                if (is_active_think) {
                    sb_reset(&tmp);
                    sb_printf(&tmp, "  %s%s Thinking…%s", PI_FG_PURPLE, kSpinner[ts->spinner_frame % 10], PI_RST);
                    push_buf_line(&lines, &cnt, &cap, tmp.data);
                }
                int g_w = inner_w > 2 ? inner_w - 2 : inner_w;
                size_t wn = 0;
                char **wl = pi_wrap_text(it->text.data ? it->text.data : "", g_w, &wn);
                for (size_t k = 0; k < wn; k++) {
                    sb_reset(&tmp);
                    sb_printf(&tmp, "  %s│ \x1b[3m%s%s", PI_FG_DIM, wl[k], PI_RST);
                    push_buf_line(&lines, &cnt, &cap, tmp.data);
                }
                pi_free_wrapped(wl, wn);
            }
            push_buf_line(&lines, &cnt, &cap, "");
        } else if (it->kind == ITEM_ASSISTANT) {
            bool in_code = false;
            size_t wn = 0;
            char **wl = pi_wrap_text(it->text.data ? it->text.data : "", cols, &wn);
            for (size_t k = 0; k < wn; k++) {
                sb_reset(&tmp);
                style_markdown_line(wl[k], &tmp, &in_code);
                push_buf_line(&lines, &cnt, &cap, tmp.data);
            }
            pi_free_wrapped(wl, wn);
            push_buf_line(&lines, &cnt, &cap, "");
        } else if (it->kind == ITEM_TOOL) {
            const char *label = pi_tui_tool_label(it->tool_name);
            bool is_compact_ro = !it->tool_running && !it->tool_error &&
                                 !ts->settings.expand_tools && is_compact_ro_tool(it->tool_name);
            if (is_compact_ro) {
                size_t rlines = count_text_lines(it->text.data ? it->text.data : "");
                StrBuf cl; sb_init(&cl);
                sb_printf(&cl, "  %s✓%s \x1b[1m%s%s%s",
                    PI_FG_GREEN, PI_RST, PI_FG_TEXT, label, PI_RST);
                if (it->tool_summary[0]) {
                    sb_printf(&cl, " %s%s%s", PI_FG_CYAN, it->tool_summary, PI_RST);
                }
                if (rlines > 0) {
                    sb_printf(&cl, " %s· %zu lines · %.1fs%s",
                        PI_FG_DIM, rlines, (double)it->tool_elapsed_ms / 1000.0, PI_RST);
                } else {
                    sb_printf(&cl, " %s· %.1fs%s",
                        PI_FG_DIM, (double)it->tool_elapsed_ms / 1000.0, PI_RST);
                }
                push_buf_line(&lines, &cnt, &cap, cl.data);
                sb_free(&cl);

                bool next_is_compact_ro = false;
                if (i + 1 < ts->item_count) {
                    const TuiItem *nx = &ts->items[i + 1];
                    if (nx->kind == ITEM_TOOL && !nx->tool_running && !nx->tool_error &&
                        !ts->settings.expand_tools && is_compact_ro_tool(nx->tool_name)) {
                        next_is_compact_ro = true;
                    }
                }
                if (!next_is_compact_ro) push_buf_line(&lines, &cnt, &cap, "");
                continue;
            }

            const char *bg = it->tool_error ? PI_BG_TOOL_ERR : PI_BG_TOOL_OK;
            const char *accent = it->tool_running ? PI_FG_AMBER : (it->tool_error ? PI_FG_RED : PI_FG_GREEN);
            const char *glyph = it->tool_running ? kSpinner[ts->spinner_frame % 10] : (it->tool_error ? "✗" : "✓");
            StrBuf hdr; sb_init(&hdr);
            sb_printf(&hdr, "%s┃%s %s%s%s \x1b[1m%s%s\x1b[0m%s",
                accent, bg, accent, glyph, bg,
                it->tool_error ? PI_FG_RED : PI_FG_TEXT, label, bg);
            if (it->tool_summary[0]) {
                sb_printf(&hdr, " %s%s%s", PI_FG_CYAN, it->tool_summary, bg);
            }
            if (it->tool_running) {
                int64_t live_ms = it->tool_start_ms > 0 ? (pi_now_ms() - it->tool_start_ms) : 0;
                if (live_ms < 0) live_ms = 0;
                sb_printf(&hdr, " %s(%.1fs)%s", PI_FG_AMBER, (double)live_ms / 1000.0, bg);
            } else if (it->tool_is_batch) {
                char rbuf[40];
                pi_tui_format_tok_rate(it->batch_tok_s, rbuf, sizeof(rbuf));
                sb_printf(&hdr, " %s(%zu/%zu ok", PI_FG_DIM, it->batch_ok, it->batch_total);
                if (it->batch_err > 0) sb_printf(&hdr, " · %zu err", it->batch_err);
                if (rbuf[0]) sb_printf(&hdr, " · %s", rbuf);
                if (it->batch_cost_usd > 0.0005) sb_printf(&hdr, " · $%.3f", it->batch_cost_usd);
                sb_printf(&hdr, " · %.1fs)%s", (double)it->tool_elapsed_ms / 1000.0, bg);
            } else {
                sb_printf(&hdr, " %s(%.1fs · ctrl+o to %s)%s",
                    PI_FG_DIM, (double)it->tool_elapsed_ms / 1000.0,
                    ts->settings.expand_tools ? "collapse" : "expand", bg);
            }
            sb_reset(&tmp); pi_append_padded_line(&tmp, hdr.data, bg, cols, 1);
            push_buf_line(&lines, &cnt, &cap, tmp.data);
            sb_free(&hdr);

            if (it->text.len > 0) {
                int b_w = inner_w > 5 ? inner_w - 5 : inner_w;
                size_t wn = 0;
                char **wl = pi_wrap_text(it->text.data, b_w, &wn);
                size_t show = wn;
                size_t start = 0;
                if (!ts->settings.expand_tools && wn > 4) {
                    start = wn - 4;
                    show = 4;
                    StrBuf el; sb_init(&el);
                    sb_printf(&el, "%s┃%s %s├ ... (%zu earlier lines, ctrl+o to expand)%s",
                        accent, bg, PI_FG_DIM, start, bg);
                    sb_reset(&tmp); pi_append_padded_line(&tmp, el.data, bg, cols, 1);
                    sb_free(&el);
                    push_buf_line(&lines, &cnt, &cap, tmp.data);
                }
                for (size_t k = 0; k < show; k++) {
                    const char *dl = wl[start + k];
                    const char *fg = it->tool_error ? PI_FG_RED : PI_FG_DIM;
                    if (!it->tool_error && strcmp(it->tool_name, "edit") == 0) {
                        if (pi_starts_with(dl, "--- ") || pi_starts_with(dl, "- ")) fg = PI_FG_RED;
                        else if (pi_starts_with(dl, "+++ ") || pi_starts_with(dl, "+ ")) fg = PI_FG_GREEN;
                        else if (pi_starts_with(dl, "@@") || pi_starts_with(dl, "Edited ") || pi_starts_with(dl, "Applied ")) fg = PI_FG_CYAN;
                    }
                    const char *branch = (k + 1 == show) ? "└" : "├";
                    StrBuf bl; sb_init(&bl);
                    sb_printf(&bl, "%s┃%s %s%s %s%s%s", accent, bg, PI_FG_DIM, branch, fg, dl, bg);
                    sb_reset(&tmp); pi_append_padded_line(&tmp, bl.data, bg, cols, 1);
                    sb_free(&bl);
                    push_buf_line(&lines, &cnt, &cap, tmp.data);
                }
                pi_free_wrapped(wl, wn);
            }
            push_buf_line(&lines, &cnt, &cap, "");
        } else if (it->kind == ITEM_NOTICE) {
            size_t wn = 0;
            char **wl = pi_wrap_text(it->text.data ? it->text.data : "", cols, &wn);
            for (size_t k = 0; k < wn; k++) {
                sb_reset(&tmp);
                sb_printf(&tmp, "%s%s%s", PI_FG_DIM, wl[k], PI_RST);
                push_buf_line(&lines, &cnt, &cap, tmp.data);
            }
            pi_free_wrapped(wl, wn);
            push_buf_line(&lines, &cnt, &cap, "");
        } else if (it->kind == ITEM_ERROR) {
            StrBuf err_full;
            sb_init(&err_full);
            sb_printf(&err_full, "error: %s", it->text.data ? it->text.data : "");
            size_t wn = 0;
            char **wl = pi_wrap_text(err_full.data ? err_full.data : "", cols, &wn);
            for (size_t k = 0; k < wn; k++) {
                sb_reset(&tmp);
                sb_printf(&tmp, "%s%s%s", PI_FG_RED, wl[k], PI_RST);
                push_buf_line(&lines, &cnt, &cap, tmp.data);
            }
            pi_free_wrapped(wl, wn);
            sb_free(&err_full);
            push_buf_line(&lines, &cnt, &cap, "");
        }
    }

    sb_free(&tmp);
    *out_count = cnt;
    return lines;
}

/* ---------- Modal Filtering Helpers ---------- */
static bool matches_all_tokens(const char *haystack, const char *query) {
    if (!query || !query[0]) return true;
    char *copy = pi_strdup(query);
    if (!copy) return false;
    bool ok = true;
    char *p = copy;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        char *start = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        char saved = *p;
        *p = '\0';
        if (!pi_icontains(haystack, start)) {
            ok = false;
            break;
        }
        *p = saved;
    }
    free(copy);
    return ok;
}

static const PiModelInfo **collect_filtered_models(const TuiState *ts, size_t *out_count, size_t *out_total) {
    size_t total = 0;
    const PiModelInfo *all = pi_provider_list_all(&total);
    if (out_total) *out_total = total;
    if (total == 0) {
        if (out_count) *out_count = 0;
        return NULL;
    }
    const PiModelInfo **out = (const PiModelInfo **)malloc(total * sizeof(const PiModelInfo *));
    if (!out) {
        if (out_count) *out_count = 0;
        return NULL;
    }
    const char *q = ts->modal_query.data ? ts->modal_query.data : "";
    size_t n = 0;
    for (size_t i = 0; i < total; i++) {
        if (ts->modal_only_authed && !pi_model_has_auth(&all[i], NULL)) continue;
        if (q[0]) {
            char combo[320];
            snprintf(combo, sizeof(combo), "%s/%s %s", all[i].provider, all[i].id, all[i].alias ? all[i].alias : "");
            if (!matches_all_tokens(combo, q)) continue;
        }
        out[n++] = &all[i];
    }
    if (out_count) *out_count = n;
    return out;
}

static int model_modal_rows(const TuiState *ts) {
    int r = ts->sc.rows - 10;
    if (r < 6) r = 6;
    if (r > 14) r = 14;
    return r;
}

static int login_modal_rows(const TuiState *ts) {
    int r = ts->sc.rows - 10;
    if (r < 6) r = 6;
    if (r > 12) r = 12;
    return r;
}

static void fmt_ctx(int ctx, char *out, size_t cap) {
    if (ctx >= 1000000) {
        if (ctx % 1000000 == 0) snprintf(out, cap, "%dM", ctx / 1000000);
        else snprintf(out, cap, "%.1fM", (double)ctx / 1000000.0);
    } else {
        snprintf(out, cap, "%dk", ctx / 1000);
    }
}

/* ---------- Autocomplete Helper ---------- */
static bool tui_is_instant_busy_slash(const char *trimmed);

static void update_autocomplete(TuiState *ts) {
    ts->ac_active = false;
    ts->ac_match_count = 0;
    if (ts->modal != MODAL_NONE || !ts->editor.data || ts->editor.len == 0) return;

    const char *ed = ts->editor.data;
    if (ed[0] == '/' && strchr(ed, ' ') == NULL && strchr(ed, '\n') == NULL) {
        ts->ac_is_file = false;
        const char *q = ed + 1;
        for (int i = 0; kBuiltinSlash[i].name && ts->ac_match_count < 64; i++) {
            if (!q[0] || pi_icontains(kBuiltinSlash[i].name, q)) {
                snprintf(ts->ac_match_buf[ts->ac_match_count], 256, "/%s", kBuiltinSlash[i].name);
                if (ts->busy) {
                    char probe[96];
                    snprintf(probe, sizeof(probe), "/%s x", kBuiltinSlash[i].name);
                    bool instant = tui_is_instant_busy_slash(probe);
                    snprintf(ts->ac_match_desc[ts->ac_match_count], 128, "%s %s",
                        instant ? "[now]" : "[next]", kBuiltinSlash[i].desc);
                } else {
                    snprintf(ts->ac_match_desc[ts->ac_match_count], 128, "%s", kBuiltinSlash[i].desc);
                }
                ts->ac_match_count++;
            }
        }
        for (size_t i = 0; i < ts->ag->ext.command_count && ts->ac_match_count < 64; i++) {
            const char *en = ts->ag->ext.commands[i].name;
            if (!q[0] || pi_icontains(en, q)) {
                snprintf(ts->ac_match_buf[ts->ac_match_count], 256, "/%s", en);
                snprintf(ts->ac_match_desc[ts->ac_match_count], 128, "%s",
                    ts->ag->ext.commands[i].description ? ts->ag->ext.commands[i].description : "extension command");
                ts->ac_match_count++;
            }
        }
        for (size_t i = 0; i < ts->ag->js_ext.cmd_count && ts->ac_match_count < 64; i++) {
            const char *en = ts->ag->js_ext.commands[i].name;
            if (!q[0] || pi_icontains(en, q)) {
                snprintf(ts->ac_match_buf[ts->ac_match_count], 256, "/%s", en);
                snprintf(ts->ac_match_desc[ts->ac_match_count], 128, "%s",
                    ts->ag->js_ext.commands[i].description ? ts->ag->js_ext.commands[i].description : "js extension command");
                ts->ac_match_count++;
            }
        }
        for (size_t i = 0; i < ts->ag->templates.count && ts->ac_match_count < 64; i++) {
            const char *tn = ts->ag->templates.items[i].name;
            if (!q[0] || pi_icontains(tn, q)) {
                snprintf(ts->ac_match_buf[ts->ac_match_count], 256, "/%s", tn);
                snprintf(ts->ac_match_desc[ts->ac_match_count], 128, "%s",
                    ts->ag->templates.items[i].description ? ts->ag->templates.items[i].description : "prompt template");
                ts->ac_match_count++;
            }
        }
        for (size_t i = 0; i < ts->ag->mcp.prompt_count && ts->ac_match_count < 64; i++) {
            const char *pn = ts->ag->mcp.prompts[i].full_name;
            if (!q[0] || pi_icontains(pn, q)) {
                snprintf(ts->ac_match_buf[ts->ac_match_count], 256, "/%s", pn);
                snprintf(ts->ac_match_desc[ts->ac_match_count], 128, "%s",
                    ts->ag->mcp.prompts[i].description ? ts->ag->mcp.prompts[i].description : "MCP prompt");
                ts->ac_match_count++;
            }
        }
        if (ts->ac_match_count > 0) {
            ts->ac_active = true;
            if (ts->ac_sel >= (int)ts->ac_match_count) ts->ac_sel = 0;
        }
        return;
    }

    /* Check @file token ending at cursor */
    if (ts->cursor > 0) {
        size_t pos = ts->cursor;
        while (pos > 0 && ed[pos - 1] != ' ' && ed[pos - 1] != '\n' && ed[pos - 1] != '@') pos--;
        if (pos > 0 && ed[pos - 1] == '@') {
            ensure_files_loaded(ts);
            char *q = pi_strndup(ed + pos, ts->cursor - pos);
            ts->ac_is_file = true;
            for (size_t i = 0; i < ts->ac_file_count && ts->ac_match_count < 64; i++) {
                if (!q[0] || pi_icontains(ts->ac_files[i], q)) {
                    snprintf(ts->ac_match_buf[ts->ac_match_count], 256, "%s", ts->ac_files[i]);
                    ts->ac_match_desc[ts->ac_match_count][0] = '\0';
                    ts->ac_match_count++;
                }
            }
            free(q);
            if (ts->ac_match_count > 0) {
                ts->ac_active = true;
                if (ts->ac_sel >= (int)ts->ac_match_count) ts->ac_sel = 0;
            }
        }
    }
}

/* Format a model id for display in the model picker.
 * Strips the internal "accounts/fireworks/" routing prefix (display only; m->id
 * is never mutated), appends the alias when it adds information, and finally
 * middle-truncates with ".." while keeping a generous tail so meaningful
 * endings ("-ultrafast", "-us-spot", "-flex-spot", "(nexus)") stay visible. */
static void format_model_display_id(const PiModelInfo *m, int max_w, char *out, size_t out_cap) {
    if (!out || out_cap == 0) return;
    out[0] = '\0';
    if (!m || !m->id) return;

    static const char kPrefix[] = "accounts/fireworks/";
    const size_t prefix_len = sizeof(kPrefix) - 1;
    const char *short_id = m->id;
    if (strncmp(m->id, kPrefix, prefix_len) == 0) short_id += prefix_len;

    char buf[256];
    if (m->alias && m->alias[0] && strcmp(m->alias, short_id) != 0) {
        snprintf(buf, sizeof(buf), "%s (%s)", short_id, m->alias);
    } else {
        snprintf(buf, sizeof(buf), "%s", short_id);
    }

    int w = max_w;
    if (w < 8) w = 8;
    if (w > (int)(out_cap - 1)) w = (int)(out_cap - 1);

    const size_t len = strlen(buf);
    if (len <= (size_t)w) {
        memcpy(out, buf, len + 1);
        return;
    }

    int avail = w - 2;
    if (avail < 0) avail = 0;
    int tail_len = avail * 45 / 100;
    if (tail_len < 4) tail_len = 4;
    if (tail_len > avail) tail_len = avail;
    const int head_len = avail - tail_len;

    memcpy(out, buf, (size_t)head_len);
    out[head_len] = '.';
    out[head_len + 1] = '.';
    memcpy(out + head_len + 2, buf + len - (size_t)tail_len, (size_t)tail_len);
    out[head_len + 2 + tail_len] = '\0';
}

static void fmt_relative_age(int64_t mtime_sec, char *buf, size_t cap) {
    if (mtime_sec <= 0) { snprintf(buf, cap, "-"); return; }
    int64_t diff = (int64_t)time(NULL) - mtime_sec;
    if (diff < 0) diff = 0;
    if (diff < 60) snprintf(buf, cap, "now");
    else if (diff < 3600) snprintf(buf, cap, "%lldm ago", (long long)(diff / 60));
    else if (diff < 86400) snprintf(buf, cap, "%lldh ago", (long long)(diff / 3600));
    else if (diff < 86400 * 14) snprintf(buf, cap, "%lldd ago", (long long)(diff / 86400));
    else snprintf(buf, cap, "%lldw ago", (long long)(diff / (86400 * 7)));
}

static size_t collect_filtered_resumes(const TuiState *ts, size_t *out_indices, size_t cap) {
    const char *q = ts->modal_query.data ? ts->modal_query.data : "";
    size_t n = 0;
    for (size_t i = 0; i < ts->resume_count && n < cap; i++) {
        const PiSessionMeta *m = &ts->resume_items[i];
        if (q[0]) {
            const char *base = m->path ? strrchr(m->path, '/') : NULL;
            base = base ? base + 1 : (m->path ? m->path : "");
            char combo[512];
            snprintf(combo, sizeof(combo), "%s %s %s %s",
                m->name ? m->name : "",
                m->first_prompt ? m->first_prompt : "",
                m->session_id ? m->session_id : "",
                base);
            if (!matches_all_tokens(combo, q)) continue;
        }
        out_indices[n++] = i;
    }
    return n;
}

static void clear_resume_items(TuiState *ts) {
    for (size_t i = 0; i < ts->resume_count; i++) {
        pi_session_free_meta(&ts->resume_items[i]);
    }
    ts->resume_count = 0;
}

static int cmp_resume_meta_desc(const void *a, const void *b) {
    const PiSessionMeta *ma = (const PiSessionMeta *)a;
    const PiSessionMeta *mb = (const PiSessionMeta *)b;
    if (mb->mtime_sec > ma->mtime_sec) return 1;
    if (mb->mtime_sec < ma->mtime_sec) return -1;
    return 0;
}

/* ---------- Modal Renderer ---------- */
static void push_modal_box(PiScreen *sc, int cols, TuiState *ts, int *cur_row_out, int *cur_col_out, bool *show_cur_out, int base_row_1idx) {
    StrBuf ln;
    sb_init(&ln);
    int w = cols;

    if (ts->modal == MODAL_MODEL) {
        size_t n = 0, total = 0;
        const PiModelInfo **list = collect_filtered_models(ts, &n, &total);
        if (ts->modal_sel >= (int)n) ts->modal_sel = n > 0 ? (int)n - 1 : 0;
        if (ts->modal_sel < 0) ts->modal_sel = 0;
        int max_show = model_modal_rows(ts);
        if (ts->modal_sel < ts->modal_scroll) ts->modal_scroll = ts->modal_sel;
        if (ts->modal_sel >= ts->modal_scroll + max_show) ts->modal_scroll = ts->modal_sel - max_show + 1;

        /* Top bar */
        StrBuf hdr; sb_init(&hdr);
        sb_printf(&hdr, "%s\x1b[1mSelect Model (%zu/%zu)%s%s  %s[%s · Ctrl+A authed · Enter select & save · Esc close]%s",
            PI_FG_CYAN, n, total, PI_RST, PI_BG_MODAL, PI_FG_DIM,
            ts->modal_only_authed ? "authed only" : "all models", PI_BG_MODAL);
        sb_reset(&ln); pi_append_padded_line(&ln, hdr.data, PI_BG_MODAL, w, 1);
        pi_screen_push_line(sc, ln.data);
        sb_free(&hdr);

        /* Search input */
        StrBuf srch; sb_init(&srch);
        sb_printf(&srch, "%s> %s%s%s", PI_FG_AMBER, PI_FG_TEXT, ts->modal_query.data ? ts->modal_query.data : "", PI_BG_MODAL);
        sb_reset(&ln); pi_append_padded_line(&ln, srch.data, PI_BG_MODAL, w, 1);
        pi_screen_push_line(sc, ln.data);
        sb_free(&srch);
        *cur_row_out = base_row_1idx + 1;
        *cur_col_out = 4 + (int)ts->modal_query.len;
        *show_cur_out = true;

        if (n == 0) {
            StrBuf em; sb_init(&em);
            sb_printf(&em, "%s(no matching models)", PI_FG_DIM);
            sb_reset(&ln); pi_append_padded_line(&ln, em.data, PI_BG_MODAL, w, 2);
            sb_free(&em);
            pi_screen_push_line(sc, ln.data);
        } else {
            /* Dynamic model-id column width: fill the space left after the
             * fixed provider/ctx/cost columns, clamped to a readable range. */
            int id_w = w - 41;
            if (id_w < 24) id_w = 24;
            if (id_w > 96) id_w = 96;
            for (int i = 0; i < max_show && (size_t)(ts->modal_scroll + i) < n; i++) {
                int idx = ts->modal_scroll + i;
                const PiModelInfo *m = list[idx];
                bool sel = (idx == ts->modal_sel);
                bool active = (ts->ag->model && strcmp(ts->ag->model->provider, m->provider) == 0 && strcmp(ts->ag->model->id, m->id) == 0);
                PiAuthStatus ast = pi_auth_status(m->provider, NULL);
                bool auth = (ast != PI_AUTH_NONE);
                const char *auth_col = (ast == PI_AUTH_OAUTH) ? PI_FG_CYAN : (auth ? PI_FG_GREEN : PI_FG_DIM);
                const char *auth_sym = auth ? "✓" : "○";
                const char *bg = sel ? PI_BG_SEL : PI_BG_MODAL;
                char ctx_buf[16];
                fmt_ctx(m->context_window, ctx_buf, sizeof(ctx_buf));
                char cost_buf[32];
                if (m->input_cost_per_m > 0.0 || m->output_cost_per_m > 0.0) {
                    snprintf(cost_buf, sizeof(cost_buf), "$%.2g/$%.2g", m->input_cost_per_m, m->output_cost_per_m);
                } else {
                    snprintf(cost_buf, sizeof(cost_buf), "free/local");
                }
                char id_disp[128];
                format_model_display_id(m, id_w, id_disp, sizeof(id_disp));
                StrBuf row; sb_init(&row);
                sb_printf(&row, "%s%s%s %s%s%s%s %-14.14s %-*s %s%-5s %-11s%s%s",
                    active ? PI_FG_CYAN : "",
                    active ? "●" : " ",
                    bg,
                    auth_col, auth_sym,
                    bg,
                    sel ? "\x1b[1m" : "",
                    m->provider,
                    id_w, id_disp,
                    PI_FG_DIM,
                    ctx_buf,
                    cost_buf,
                    m->supports_thinking ? " ✦" : "",
                    bg);
                sb_reset(&ln); pi_append_padded_line(&ln, row.data, bg, w, 1);
                pi_screen_push_line(sc, ln.data);
                sb_free(&row);
            }
        }
        free(list);
    } else if (ts->modal == MODAL_LOGIN_METHOD) {
        StrBuf hdr; sb_init(&hdr);
        sb_printf(&hdr, "%s\x1b[1mLogin%s%s  %s[Enter select · Esc close]%s",
            PI_FG_CYAN, PI_RST, PI_BG_MODAL, PI_FG_DIM, PI_BG_MODAL);
        sb_reset(&ln); pi_append_padded_line(&ln, hdr.data, PI_BG_MODAL, w, 1);
        pi_screen_push_line(sc, ln.data);
        sb_free(&hdr);
        const char *opts[2] = {
            "Sign in with an account (OAuth / Subscription)",
            "Sign in with an API key"
        };
        const char *hints[2] = {
            "Antigravity, Vertex AI, Codex, Copilot, Kimi, Claude",
            "Anthropic, OpenAI, Google, OpenRouter, DeepSeek, ..."
        };
        for (int i = 0; i < 2; i++) {
            const char *bg = (i == ts->modal_sel) ? PI_BG_SEL : PI_BG_MODAL;
            StrBuf row; sb_init(&row);
            sb_printf(&row, "%s%-48s %s%s%s", PI_FG_TEXT, opts[i], PI_FG_DIM, hints[i], bg);
            sb_reset(&ln); pi_append_padded_line(&ln, row.data, bg, w, 2);
            pi_screen_push_line(sc, ln.data);
            sb_free(&row);
        }
        *show_cur_out = false;
    } else if (ts->modal == MODAL_LOGIN_OAUTH) {
        size_t oc = 0;
        const PiOAuthProviderInfo *ops = pi_oauth_providers(&oc);
        StrBuf hdr; sb_init(&hdr);
        sb_printf(&hdr, "%s\x1b[1mSign in with an account (OAuth)%s%s  %s[Enter start login · Esc back]%s",
            PI_FG_CYAN, PI_RST, PI_BG_MODAL, PI_FG_DIM, PI_BG_MODAL);
        sb_reset(&ln); pi_append_padded_line(&ln, hdr.data, PI_BG_MODAL, w, 1);
        pi_screen_push_line(sc, ln.data);
        sb_free(&hdr);
        for (size_t i = 0; i < oc; i++) {
            const char *bg = ((int)i == ts->modal_sel) ? PI_BG_SEL : PI_BG_MODAL;
            PiAuthStatus st = pi_auth_status(ops[i].id, NULL);
            StrBuf row; sb_init(&row);
            sb_printf(&row, "%s%s%s %-30s %s%-16s %s%s",
                st == PI_AUTH_OAUTH ? PI_FG_CYAN : (st != PI_AUTH_NONE ? PI_FG_GREEN : PI_FG_DIM),
                st != PI_AUTH_NONE ? "✓" : "○",
                bg, ops[i].label,
                PI_FG_DIM, ops[i].flow_hint,
                st != PI_AUTH_NONE ? PI_FG_CYAN : PI_FG_DIM,
                pi_auth_status_label(st));
            sb_reset(&ln); pi_append_padded_line(&ln, row.data, bg, w, 2);
            pi_screen_push_line(sc, ln.data);
            sb_free(&row);
        }
        {
            static const char *const kIds[3] = { "agy-acp", "gemini-acp", "google-vertex" };
            static const char *const kLabels[3] = {
                "Google Antigravity (Official CLI)",
                "Google Gemini CLI (Official CLI)",
                "Google Vertex AI (gcloud ADC)"
            };
            static const char *const kHints[3] = {
                "agy acp --login (ACP)",
                "gemini (ACP)",
                "gcloud auth login"
            };
            for (int j = 0; j < 3; j++) {
                int idx = (int)oc + j;
                const char *bg = (idx == ts->modal_sel) ? PI_BG_SEL : PI_BG_MODAL;
                bool avail = (j == 2) ? pi_vertex_adc_available() : pi_acp_cli_available(kIds[j], NULL, 0);
                const char *status_lbl = (j == 2) ? (avail ? "ADC ready" : "run login") : (avail ? "CLI ready" : "not installed");
                StrBuf row; sb_init(&row);
                sb_printf(&row, "%s%s%s %-33s %s%-22s %s%s",
                    avail ? PI_FG_CYAN : PI_FG_DIM,
                    avail ? "✓" : "○",
                    bg, kLabels[j],
                    PI_FG_DIM, kHints[j],
                    avail ? PI_FG_CYAN : PI_FG_DIM,
                    status_lbl);
                sb_reset(&ln); pi_append_padded_line(&ln, row.data, bg, w, 2);
                pi_screen_push_line(sc, ln.data);
                sb_free(&row);
            }
        }
        *show_cur_out = false;
    } else if (ts->modal == MODAL_OAUTH_FLOW) {
        StrBuf hdr; sb_init(&hdr);
        sb_printf(&hdr, "%s\x1b[1m%s Signing in to %s%s%s  %s[Esc cancel]%s",
            PI_FG_CYAN, kSpinner[ts->spinner_frame % 10], ts->modal_provider,
            PI_RST, PI_BG_MODAL, PI_FG_DIM, PI_BG_MODAL);
        sb_reset(&ln); pi_append_padded_line(&ln, hdr.data, PI_BG_MODAL, w, 1);
        pi_screen_push_line(sc, ln.data);
        sb_free(&hdr);

        StrBuf st; sb_init(&st);
        sb_printf(&st, "%s%s%s", PI_FG_TEXT, ts->oauth_status[0] ? ts->oauth_status : "Starting OAuth flow...", PI_BG_MODAL);
        sb_reset(&ln); pi_append_padded_line(&ln, st.data, PI_BG_MODAL, w, 2);
        pi_screen_push_line(sc, ln.data);
        sb_free(&st);

        if (ts->oauth_url[0]) {
            char udisp[120];
            snprintf(udisp, sizeof(udisp), "%s", ts->oauth_url);
            StrBuf ul; sb_init(&ul);
            sb_printf(&ul, "%sURL: %s%s%s", PI_FG_DIM, PI_FG_CYAN, udisp, PI_BG_MODAL);
            sb_reset(&ln); pi_append_padded_line(&ln, ul.data, PI_BG_MODAL, w, 2);
            pi_screen_push_line(sc, ln.data);
            sb_free(&ul);
        }
        if (ts->oauth_code[0]) {
            StrBuf cl; sb_init(&cl);
            sb_printf(&cl, "%sCode: %s\x1b[1m%s\x1b[0m%s", PI_FG_AMBER, PI_FG_TEXT, ts->oauth_code, PI_BG_MODAL);
            sb_reset(&ln); pi_append_padded_line(&ln, cl.data, PI_BG_MODAL, w, 2);
            pi_screen_push_line(sc, ln.data);
            sb_free(&cl);
        }
        *show_cur_out = false;
    } else if (ts->modal == MODAL_LOGIN_PROVIDER || ts->modal == MODAL_LOGOUT) {
        size_t pcount = 0;
        const char *const *provs = pi_provider_names(&pcount);
        if (ts->modal_sel >= (int)pcount) ts->modal_sel = pcount > 0 ? (int)pcount - 1 : 0;
        if (ts->modal_sel < 0) ts->modal_sel = 0;
        int max_show = login_modal_rows(ts);
        if (ts->modal_sel < ts->modal_scroll) ts->modal_scroll = ts->modal_sel;
        if (ts->modal_sel >= ts->modal_scroll + max_show) ts->modal_scroll = ts->modal_sel - max_show + 1;

        StrBuf hdr; sb_init(&hdr);
        sb_printf(&hdr, "%s\x1b[1m%s (%d/%zu)%s%s  %s[Enter select · Esc close]%s",
            PI_FG_CYAN, ts->modal == MODAL_LOGOUT ? "Logout Provider" : "Login / Configure API Key",
            ts->modal_sel + 1, pcount,
            PI_RST, PI_BG_MODAL, PI_FG_DIM, PI_BG_MODAL);
        sb_reset(&ln); pi_append_padded_line(&ln, hdr.data, PI_BG_MODAL, w, 1);
        pi_screen_push_line(sc, ln.data);
        sb_free(&hdr);
        for (int i = 0; i < max_show && (size_t)(ts->modal_scroll + i) < pcount; i++) {
            int idx = ts->modal_scroll + i;
            bool sel = (idx == ts->modal_sel);
            const char *bg = sel ? PI_BG_SEL : PI_BG_MODAL;
            PiAuthStatus st = pi_auth_status(provs[idx], NULL);
            StrBuf row; sb_init(&row);
            sb_printf(&row, "%s%s%s %-15s %s%s%s",
                st != PI_AUTH_NONE ? PI_FG_GREEN : PI_FG_DIM,
                st != PI_AUTH_NONE ? "✓" : "○",
                bg, provs[idx],
                st != PI_AUTH_NONE ? PI_FG_GREEN : PI_FG_DIM,
                pi_auth_status_label(st), bg);
            sb_reset(&ln); pi_append_padded_line(&ln, row.data, bg, w, 2);
            pi_screen_push_line(sc, ln.data);
            sb_free(&row);
        }
        *show_cur_out = false;
    } else if (ts->modal == MODAL_LOGIN_KEY) {
        StrBuf hdr; sb_init(&hdr);
        sb_printf(&hdr, "%s\x1b[1mEnter API key for %s%s%s  %s[Enter save to ~/.pi/agent/auth.json · Esc cancel]%s",
            PI_FG_CYAN, ts->modal_provider, PI_RST, PI_BG_MODAL, PI_FG_DIM, PI_BG_MODAL);
        sb_reset(&ln); pi_append_padded_line(&ln, hdr.data, PI_BG_MODAL, w, 1);
        pi_screen_push_line(sc, ln.data);
        sb_free(&hdr);
        StrBuf mask; sb_init(&mask);
        sb_printf(&mask, "%s> %s", PI_FG_AMBER, PI_FG_TEXT);
        for (size_t i = 0; i < ts->modal_query.len; i++) sb_puts(&mask, "•");
        sb_reset(&ln); pi_append_padded_line(&ln, mask.data, PI_BG_MODAL, w, 1);
        pi_screen_push_line(sc, ln.data);
        sb_free(&mask);
        *cur_row_out = base_row_1idx + 1;
        *cur_col_out = 4 + (int)ts->modal_query.len;
        *show_cur_out = true;
    } else if (ts->modal == MODAL_THINKING) {
        const char *levels[] = { "off", "minimal", "low", "medium", "high", "xhigh" };
        const char *desc[] = {
            "No extended reasoning",
            "Minimal reasoning budget (1k)",
            "Light reasoning budget (2k)",
            "Balanced reasoning budget (8k)",
            "Deep reasoning budget (16k)",
            "Maximum reasoning budget (32k)"
        };
        StrBuf hdr; sb_init(&hdr);
        sb_printf(&hdr, "%s\x1b[1mThinking Level%s%s  %s[Enter apply & save · Esc close]%s",
            PI_FG_CYAN, PI_RST, PI_BG_MODAL, PI_FG_DIM, PI_BG_MODAL);
        sb_reset(&ln); pi_append_padded_line(&ln, hdr.data, PI_BG_MODAL, w, 1);
        pi_screen_push_line(sc, ln.data);
        sb_free(&hdr);
        for (int i = 0; i < 6; i++) {
            bool sel = (i == ts->modal_sel);
            bool active = ((int)ts->ag->thinking == i);
            const char *bg = sel ? PI_BG_SEL : PI_BG_MODAL;
            StrBuf row; sb_init(&row);
            sb_printf(&row, "%s%s%s %-9s %s%s%s",
                active ? PI_FG_PURPLE : "", active ? "●" : " ", bg, levels[i], PI_FG_DIM, desc[i], bg);
            sb_reset(&ln); pi_append_padded_line(&ln, row.data, bg, w, 2);
            pi_screen_push_line(sc, ln.data);
            sb_free(&row);
        }
        *show_cur_out = false;
    } else if (ts->modal == MODAL_TREE) {
        StrBuf hdr; sb_init(&hdr);
        sb_printf(&hdr, "%s\x1b[1mSession Tree / Rewind (%zu messages)%s%s  %s[Enter branch here · Esc close]%s",
            PI_FG_CYAN, ts->ag->session.msg_count, PI_RST, PI_BG_MODAL, PI_FG_DIM, PI_BG_MODAL);
        sb_reset(&ln); pi_append_padded_line(&ln, hdr.data, PI_BG_MODAL, w, 1);
        pi_screen_push_line(sc, ln.data);
        sb_free(&hdr);
        if (ts->ag->session.msg_count == 0) {
            StrBuf em; sb_init(&em);
            sb_printf(&em, "%s(empty session)", PI_FG_DIM);
            sb_reset(&ln); pi_append_padded_line(&ln, em.data, PI_BG_MODAL, w, 2);
            sb_free(&em);
            pi_screen_push_line(sc, ln.data);
        } else {
            int max_show = 10;
            if (ts->modal_sel < ts->modal_scroll) ts->modal_scroll = ts->modal_sel;
            if (ts->modal_sel >= ts->modal_scroll + max_show) ts->modal_scroll = ts->modal_sel - max_show + 1;
            for (int i = 0; i < max_show && (size_t)(ts->modal_scroll + i) < ts->ag->session.msg_count; i++) {
                int idx = ts->modal_scroll + i;
                const PiMessage *m = &ts->ag->session.messages[idx];
                char preview[80] = {0};
                for (size_t b = 0; b < m->block_count; b++) {
                    if (m->blocks[b].type == PI_BLOCK_TEXT && m->blocks[b].text) {
                        snprintf(preview, sizeof(preview), "%s", m->blocks[b].text);
                        break;
                    } else if (m->blocks[b].type == PI_BLOCK_TOOL_CALL && m->blocks[b].name) {
                        snprintf(preview, sizeof(preview), "[call %s]", m->blocks[b].name);
                        break;
                    } else if (m->blocks[b].type == PI_BLOCK_TOOL_RESULT && m->blocks[b].name) {
                        snprintf(preview, sizeof(preview), "[result %s]", m->blocks[b].name);
                        break;
                    }
                }
                for (size_t k = 0; preview[k]; k++) if (preview[k] == '\n' || preview[k] == '\r') preview[k] = ' ';
                const char *bg = (idx == ts->modal_sel) ? PI_BG_SEL : PI_BG_MODAL;
                StrBuf row; sb_init(&row);
                sb_printf(&row, "%s#%-3d %-9s %s%s%s", PI_FG_CYAN, idx + 1, pi_role_name(m->role), PI_FG_TEXT, preview, bg);
                sb_reset(&ln); pi_append_padded_line(&ln, row.data, bg, w, 2);
                pi_screen_push_line(sc, ln.data);
                sb_free(&row);
            }
        }
        *show_cur_out = false;
    } else if (ts->modal == MODAL_RESUME) {
        size_t idxs[128];
        size_t fn = collect_filtered_resumes(ts, idxs, 128);
        StrBuf hdr; sb_init(&hdr);
        sb_printf(&hdr, "%s\x1b[1mResume Session (%zu/%zu)%s%s  %s[type to filter · Enter load · Esc close]%s",
            PI_FG_CYAN, fn, ts->resume_count, PI_RST, PI_BG_MODAL, PI_FG_DIM, PI_BG_MODAL);
        sb_reset(&ln); pi_append_padded_line(&ln, hdr.data, PI_BG_MODAL, w, 1);
        pi_screen_push_line(sc, ln.data);
        sb_free(&hdr);

        const char *q = ts->modal_query.data ? ts->modal_query.data : "";
        StrBuf qline; sb_init(&qline);
        sb_printf(&qline, "%s> %s%s", PI_FG_AMBER, PI_FG_TEXT, q);
        sb_reset(&ln); pi_append_padded_line(&ln, qline.data, PI_BG_MODAL, w, 1);
        pi_screen_push_line(sc, ln.data);
        sb_free(&qline);
        *cur_row_out = base_row_1idx + 1;
        *cur_col_out = 4 + (int)pi_utf8_display_width(q);
        *show_cur_out = true;

        if (fn == 0) {
            StrBuf em; sb_init(&em);
            sb_printf(&em, "%s%s", PI_FG_DIM,
                ts->resume_count == 0 ? "(no saved sessions for this directory)" : "(no matching sessions)");
            sb_reset(&ln); pi_append_padded_line(&ln, em.data, PI_BG_MODAL, w, 2);
            sb_free(&em);
            pi_screen_push_line(sc, ln.data);
        } else {
            int max_show = 10;
            if (ts->modal_sel >= (int)fn) ts->modal_sel = (int)fn - 1;
            if (ts->modal_sel < 0) ts->modal_sel = 0;
            if (ts->modal_sel < ts->modal_scroll) ts->modal_scroll = ts->modal_sel;
            if (ts->modal_sel >= ts->modal_scroll + max_show) ts->modal_scroll = ts->modal_sel - max_show + 1;
            int title_w = w - 28;
            if (title_w < 16) title_w = 16;
            for (int i = 0; i < max_show && (size_t)(ts->modal_scroll + i) < fn; i++) {
                const PiSessionMeta *m = &ts->resume_items[idxs[ts->modal_scroll + i]];
                const char *bg = ((ts->modal_scroll + i) == ts->modal_sel) ? PI_BG_SEL : PI_BG_MODAL;
                char age[16];
                fmt_relative_age(m->mtime_sec, age, sizeof(age));
                const char *raw_title = (m->name && m->name[0]) ? m->name : "Untitled session";
                char tbuf[128];
                size_t tlen = strlen(raw_title);
                if ((int)tlen > title_w) {
                    size_t cut = (size_t)(title_w > 3 ? title_w - 3 : title_w);
                    if (cut >= sizeof(tbuf) - 4) cut = sizeof(tbuf) - 4;
                    while (cut > 0 && ((unsigned char)raw_title[cut] & 0xC0) == 0x80) cut--;
                    memcpy(tbuf, raw_title, cut);
                    memcpy(tbuf + cut, "...", 4);
                } else {
                    snprintf(tbuf, sizeof(tbuf), "%s", raw_title);
                }
                char sid[12];
                snprintf(sid, sizeof(sid), "%.8s", (m->session_id && m->session_id[0]) ? m->session_id : "-");
                StrBuf row; sb_init(&row);
                sb_printf(&row, "%s%-7s%s  %s%-*s%s  %s%3zum  %s%s",
                    PI_FG_DIM, age, bg,
                    PI_FG_TEXT, title_w, tbuf, bg,
                    PI_FG_CYAN, m->msg_count, sid, bg);
                sb_reset(&ln); pi_append_padded_line(&ln, row.data, bg, w, 2);
                pi_screen_push_line(sc, ln.data);
                sb_free(&row);
            }
        }
    } else if (ts->modal == MODAL_SETTINGS) {
        StrBuf hdr; sb_init(&hdr);
        sb_printf(&hdr, "%s\x1b[1mSettings%s%s  %s[Enter toggle · Esc close]%s",
            PI_FG_CYAN, PI_RST, PI_BG_MODAL, PI_FG_DIM, PI_BG_MODAL);
        sb_reset(&ln); pi_append_padded_line(&ln, hdr.data, PI_BG_MODAL, w, 1);
        pi_screen_push_line(sc, ln.data);
        sb_free(&hdr);
        const char *labels[3] = { "Expand tool outputs", "Show thinking blocks", "Save current model as default" };
        char vals[3][64];
        snprintf(vals[0], 64, "%s%s", ts->settings.expand_tools ? PI_FG_GREEN : PI_FG_DIM, ts->settings.expand_tools ? "ON" : "OFF");
        snprintf(vals[1], 64, "%s%s", ts->settings.show_thinking ? PI_FG_GREEN : PI_FG_DIM, ts->settings.show_thinking ? "ON" : "OFF");
        snprintf(vals[2], 64, "%s%s/%s", PI_FG_CYAN, ts->ag->model->provider, ts->ag->model->id);
        for (int i = 0; i < 3; i++) {
            const char *bg = (i == ts->modal_sel) ? PI_BG_SEL : PI_BG_MODAL;
            StrBuf row; sb_init(&row);
            sb_printf(&row, "%-30s %s%s", labels[i], vals[i], bg);
            sb_reset(&ln); pi_append_padded_line(&ln, row.data, bg, w, 2);
            pi_screen_push_line(sc, ln.data);
            sb_free(&row);
        }
        *show_cur_out = false;
    } else if (ts->modal == MODAL_HOTKEYS) {
        char hk_buf[13][96];
        snprintf(hk_buf[0], 96, "%-13s Open model selector (/model)", pi_keybindings_label(&ts->kb, PI_ACT_MODEL_SELECTOR));
        snprintf(hk_buf[1], 96, "%-13s Cycle next model", pi_keybindings_label(&ts->kb, PI_ACT_CYCLE_MODEL));
        snprintf(hk_buf[2], 96, "%-13s Cycle thinking level (off..xhigh)", pi_keybindings_label(&ts->kb, PI_ACT_CYCLE_THINKING));
        snprintf(hk_buf[3], 96, "%-13s Expand / collapse tool output", pi_keybindings_label(&ts->kb, PI_ACT_TOGGLE_TOOLS));
        snprintf(hk_buf[4], 96, "%-13s Show / hide thinking blocks", pi_keybindings_label(&ts->kb, PI_ACT_TOGGLE_THINKING));
        snprintf(hk_buf[5], 96, "%s / %s    Scroll transcript (or mouse wheel)", pi_keybindings_label(&ts->kb, PI_ACT_SCROLL_UP), pi_keybindings_label(&ts->kb, PI_ACT_SCROLL_DOWN));
        snprintf(hk_buf[6], 96, "Drag mouse    Select & auto-copy text (Shift+drag for terminal)");
        snprintf(hk_buf[7], 96, "Ctrl+V/Cmd+V  Paste image/file path (or drag-drop videos/files)");
        snprintf(hk_buf[8], 96, "Enter/Alt+Ent Steer now / queue follow-up while AI is running");
        snprintf(hk_buf[9], 96, "%-13s Session tree / rewind (%s) · %s fork", pi_keybindings_label(&ts->kb, PI_ACT_OPEN_TREE), "/tree", pi_keybindings_label(&ts->kb, PI_ACT_FORK));
        snprintf(hk_buf[10], 96, "Esc           Close menu / interrupt active response");
        snprintf(hk_buf[11], 96, "Ctrl+C/D      Clear input / exit when empty");
        snprintf(hk_buf[12], 96, "!cmd / !!cmd  Run bash (attach / local only)");
        StrBuf hdr; sb_init(&hdr);
        sb_printf(&hdr, "%s\x1b[1mKeyboard Shortcuts%s%s  %s[Esc close · custom: keybindings.json]%s",
            PI_FG_CYAN, PI_RST, PI_BG_MODAL, PI_FG_DIM, PI_BG_MODAL);
        sb_reset(&ln); pi_append_padded_line(&ln, hdr.data, PI_BG_MODAL, w, 1);
        pi_screen_push_line(sc, ln.data);
        sb_free(&hdr);
        for (int i = 0; i < 13; i++) {
            sb_reset(&ln); pi_append_padded_line(&ln, hk_buf[i], PI_BG_MODAL, w, 2);
            pi_screen_push_line(sc, ln.data);
        }
        *show_cur_out = false;
    } else if (ts->modal == MODAL_CONFIRM) {
        StrBuf hdr; sb_init(&hdr);
        sb_printf(&hdr, "%s\x1b[1m[%s]%s%s %s%s",
            PI_FG_AMBER, ts->confirm_title ? ts->confirm_title : "Confirm",
            PI_RST, PI_BG_MODAL, ts->confirm_question ? ts->confirm_question : "Allow?", PI_BG_MODAL);
        sb_reset(&ln); pi_append_padded_line(&ln, hdr.data, PI_BG_MODAL, w, 1);
        pi_screen_push_line(sc, ln.data);
        sb_free(&hdr);
        StrBuf pr; sb_init(&pr);
        sb_printf(&pr, "%sPress [y] to allow, [n] or [Esc] to deny", PI_FG_TEXT);
        sb_reset(&ln); pi_append_padded_line(&ln, pr.data, PI_BG_MODAL, w, 2);
        sb_free(&pr);
        pi_screen_push_line(sc, ln.data);
        *show_cur_out = false;
    }
    sb_free(&ln);
}

static int modal_height(const TuiState *ts) {
    switch (ts->modal) {
        case MODAL_MODEL: {
            size_t n = 0;
            const PiModelInfo **list = collect_filtered_models(ts, &n, NULL);
            free(list);
            int max_r = model_modal_rows(ts);
            int show = n == 0 ? 1 : ((int)n > max_r ? max_r : (int)n);
            return 2 + show;
        }
        case MODAL_LOGIN_METHOD: return 3;
        case MODAL_LOGIN_OAUTH: {
            size_t oc = 0;
            (void)pi_oauth_providers(&oc);
            return 1 + (int)oc + 3;
        }
        case MODAL_OAUTH_FLOW: return 2 + (ts->oauth_url[0] ? 1 : 0) + (ts->oauth_code[0] ? 1 : 0);
        case MODAL_LOGIN_PROVIDER:
        case MODAL_LOGOUT: {
            size_t pcount = 0;
            (void)pi_provider_names(&pcount);
            int max_r = login_modal_rows(ts);
            int show = (int)pcount > max_r ? max_r : (int)pcount;
            return 1 + show;
        }
        case MODAL_LOGIN_KEY: return 2;
        case MODAL_THINKING: return 7;
        case MODAL_TREE: {
            int show = ts->ag->session.msg_count == 0 ? 1 : (ts->ag->session.msg_count > 10 ? 10 : (int)ts->ag->session.msg_count);
            return 1 + show;
        }
        case MODAL_RESUME: {
            size_t idxs[128];
            size_t fn = collect_filtered_resumes(ts, idxs, 128);
            int show = fn == 0 ? 1 : (fn > 10 ? 10 : (int)fn);
            return 2 + show;
        }
        case MODAL_SETTINGS: return 4;
        case MODAL_HOTKEYS: return 14;
        case MODAL_CONFIRM: return 2;
        default: return 0;
    }
}

/* ---------- Full Frame Render ---------- */
static void push_dock_top(PiScreen *sc, int cols, const char *title, const char *border_fg) {
    StrBuf ln; sb_init(&ln);
    sb_printf(&ln, "%s╭─ %s ", border_fg, title);
    int w = (int)pi_utf8_display_width(ln.data);
    int rem = cols - w - 1;
    if (rem > 0) pi_append_repeat(&ln, "─", rem);
    sb_printf(&ln, "%s╮%s", border_fg, PI_RST);
    pi_screen_push_line(sc, ln.data);
    sb_free(&ln);
}

static void push_dock_bot(PiScreen *sc, int cols, const char *border_fg) {
    StrBuf ln; sb_init(&ln);
    sb_printf(&ln, "%s╰", border_fg);
    int rem = cols - 2;
    if (rem > 0) pi_append_repeat(&ln, "─", rem);
    sb_printf(&ln, "╯%s", PI_RST);
    pi_screen_push_line(sc, ln.data);
    sb_free(&ln);
}

static void push_dock_row(PiScreen *sc, int cols, const char *content, const char *border_fg) {
    StrBuf ln; sb_init(&ln);
    sb_printf(&ln, "%s│%s %s", border_fg, PI_RST, content);
    int w = (int)pi_utf8_display_width(ln.data);
    int pad = cols - w - 1;
    if (pad > 0) pi_append_repeat(&ln, " ", pad);
    sb_printf(&ln, "%s│%s", border_fg, PI_RST);
    pi_screen_push_line(sc, ln.data);
    sb_free(&ln);
}

static void render_frame(TuiState *ts) {
    if (g_resized) {
        g_resized = 0;
        pi_screen_refresh_size(&ts->sc);
    }
    int cols = ts->sc.cols > 20 ? ts->sc.cols : 80;
    int rows = ts->sc.rows > 8 ? ts->sc.rows : 24;

    /* Compute editor lines (1..5 visible lines) */
    size_t ed_n = 0;
    char **ed_lines = pi_wrap_text(ts->editor.data ? ts->editor.data : "", cols - 2, &ed_n);
    int ed_vis = (int)ed_n;
    if (ed_vis < 1) ed_vis = 1;
    if (ed_vis > 5) ed_vis = 5;

    int ac_h = 0;
    if (ts->ac_active) ac_h = (int)(ts->ac_match_count > 6 ? 6 : ts->ac_match_count);
    int mod_h = modal_height(ts);

    const char *w_above[6];
    size_t w_above_n = pi_js_ext_collect_widget_lines(&ts->ag->js_ext, "aboveEditor", w_above, 6);
    const char *w_below[4];
    size_t w_below_n = pi_js_ext_collect_widget_lines(&ts->ag->js_ext, "belowEditor", w_below, 4);

    if (strcmp(ts->last_ui_title, ts->ag->js_ext.ui_title) != 0) {
        snprintf(ts->last_ui_title, sizeof(ts->last_ui_title), "%s", ts->ag->js_ext.ui_title);
        if (ts->last_ui_title[0]) {
            char safe_title[sizeof(ts->last_ui_title)];
            size_t sti = 0;
            for (size_t i = 0; ts->last_ui_title[i] && sti + 1 < sizeof(safe_title); i++) {
                unsigned char c = (unsigned char)ts->last_ui_title[i];
                if (c < 0x20 || c == 0x7f) continue;
                safe_title[sti++] = (char)c;
            }
            safe_title[sti] = '\0';
            if (safe_title[0]) {
                fprintf(stdout, "\x1b]2;%s\x07", safe_title);
                fflush(stdout);
            }
        }
    }

    int footer_h = 2;
    int editor_box_h = ed_vis + 2; /* top border + input lines + bottom border */
    size_t qtotal = ts->steer_count + ts->queued_count;
    int queue_h = (int)(qtotal > 3 ? 3 : qtotal);

    /* Measure active background jobs for compact strip */
    PiBgJobSnapshot bg_snaps[16];
    size_t bg_n = pi_bg_jobs_snapshot(bg_snaps, 16);
    size_t bg_running = 0;
    int first_bg = -1;
    for (size_t bi = 0; bi < bg_n; bi++) {
        if (bg_snaps[bi].running) {
            if (first_bg < 0) first_bg = (int)bi;
            bg_running++;
        }
    }

    /* Measure Steps/Goal dock and Live Swarm dock */
    bool use_goal_steps = ts->ag->goal.active && ts->ag->goal.item_count > 0;
    bool use_todo_steps = !use_goal_steps && ts->tui_todo_count > 0;
    size_t step_total = use_goal_steps ? (size_t)ts->ag->goal.item_count : (use_todo_steps ? ts->tui_todo_count : 0);
    int step_show = (int)(step_total > 4 ? 4 : step_total);
    int steps_h = step_show > 0 ? (step_show + 2) : 0;

    int swarm_feed_show = (int)(ts->swarm_feed_count > 2 ? 2 : ts->swarm_feed_count);
    int swarm_h = (ts->swarm_live && ts->swarm_total > 0) ? (3 + (swarm_feed_show > 0 ? swarm_feed_show : 0) + (ts->swarm_active > 0 ? 1 : 0)) : 0;
    int bg_h = bg_running > 0 ? 1 : 0;

    /* Preserve at least 4 transcript rows whenever possible */
    int avail_docks = rows - footer_h - editor_box_h - queue_h - ac_h - mod_h - 4;
    if (avail_docks < 0) avail_docks = 0;
    if (swarm_h > avail_docks) swarm_h = 0;
    avail_docks -= swarm_h;
    if (steps_h > avail_docks) steps_h = 0;
    avail_docks -= steps_h;
    if (bg_h > avail_docks) bg_h = 0;
    avail_docks -= bg_h;

    if ((int)w_above_n > avail_docks) w_above_n = (size_t)avail_docks;
    int rem_widgets = avail_docks - (int)w_above_n;
    if ((int)w_below_n > rem_widgets) w_below_n = (size_t)(rem_widgets > 0 ? rem_widgets : 0);
    int view_h = rows - footer_h - editor_box_h - queue_h - ac_h - mod_h - swarm_h - steps_h - bg_h - (int)w_above_n - (int)w_below_n;
    if (view_h < 2) view_h = 2;

    size_t tr_n = 0;
    char **tr_lines = build_transcript_lines(ts, cols, &tr_n);

    int start_idx = pi_scroll_resolve(&ts->scroll, (int)tr_n, view_h);
    pi_screen_begin(&ts->sc);

    /* 1. Transcript viewport */
    for (int r = 0; r < view_h; r++) {
        size_t idx = (size_t)(start_idx + r);
        if (idx < tr_n) pi_screen_push_line(&ts->sc, tr_lines[idx]);
        else pi_screen_push_line(&ts->sc, "");
    }
    pi_free_wrapped(tr_lines, tr_n);

    int cur_row = 1, cur_col = 1;
    bool show_cur = true;

    /* 2. Modal overlay (if open) */
    if (ts->modal != MODAL_NONE) {
        int base_row = (int)ts->sc.line_count + 1;
        push_modal_box(&ts->sc, cols, ts, &cur_row, &cur_col, &show_cur, base_row);
    }

    /* 3. Autocomplete popup (if active) */
    if (ts->ac_active) {
        int show = (int)(ts->ac_match_count > 6 ? 6 : ts->ac_match_count);
        int start = 0;
        if (ts->ac_sel >= show) start = ts->ac_sel - show + 1;
        StrBuf ln; sb_init(&ln);
        for (int i = 0; i < show; i++) {
            int idx = start + i;
            bool sel = (idx == ts->ac_sel);
            const char *bg = sel ? PI_BG_SEL : PI_BG_MODAL;
            StrBuf row; sb_init(&row);
            if (ts->ac_is_file) {
                sb_printf(&row, "%s%s%s", PI_FG_CYAN, ts->ac_match_buf[idx], bg);
            } else {
                sb_printf(&row, "%s%-14s %s%s%s", PI_FG_CYAN, ts->ac_match_buf[idx], PI_FG_DIM, ts->ac_match_desc[idx], bg);
            }
            sb_reset(&ln); pi_append_padded_line(&ln, row.data, bg, cols, 1);
            pi_screen_push_line(&ts->sc, ln.data);
            sb_free(&row);
        }
        sb_free(&ln);
    }

    /* 3b. Live Swarm / Subagent Progress Card above editor */
    if (swarm_h > 0) {
        int64_t el = pi_now_ms() - ts->swarm_start_ms;
        if (el < 0) el = 0;
        char rbuf[40];
        pi_tui_format_tok_rate(ts->swarm_sum_tok_s, rbuf, sizeof(rbuf));
        StrBuf ttl; sb_init(&ttl);
        sb_printf(&ttl, "%s%s%s %s%s%s · %zu/%zu",
            PI_FG_AMBER, kSpinner[ts->spinner_frame % 10], PI_RST,
            PI_FG_TEXT, ts->swarm_label[0] ? ts->swarm_label : "Subagent", PI_RST,
            ts->swarm_done, ts->swarm_total);
        if (ts->swarm_active > 0) sb_printf(&ttl, " · %s%zu active%s", PI_FG_AMBER, ts->swarm_active, PI_RST);
        sb_printf(&ttl, " · %s%zu ok%s", PI_FG_GREEN, ts->swarm_ok, PI_RST);
        if (ts->swarm_err > 0) sb_printf(&ttl, " · %s%zu err%s", PI_FG_RED, ts->swarm_err, PI_RST);
        sb_printf(&ttl, " · %.1fs", (double)el / 1000.0);
        if (rbuf[0]) sb_printf(&ttl, " · %s%s%s", PI_FG_CYAN, rbuf, PI_RST);
        push_dock_top(&ts->sc, cols, ttl.data, PI_FG_CYAN);
        sb_free(&ttl);

        int bar_w = cols / 3;
        if (bar_w < 10) bar_w = 10;
        if (bar_w > 28) bar_w = 28;
        char bar[160];
        pi_tui_format_progress_bar(ts->swarm_done, ts->swarm_total, bar_w, bar, sizeof(bar));
        StrBuf brow; sb_init(&brow);
        sb_printf(&brow, " %s%s%s", PI_FG_CYAN, bar, PI_RST);
        push_dock_row(&ts->sc, cols, brow.data, PI_FG_CYAN);
        sb_free(&brow);

        int start_f = (int)ts->swarm_feed_count > swarm_feed_show ? (int)ts->swarm_feed_count - swarm_feed_show : 0;
        for (int fi = 0; fi < swarm_feed_show; fi++) {
            const TuiWorkerFeedItem *wf = &ts->swarm_feed[start_f + fi];
            bool last_row = (fi + 1 == swarm_feed_show) && (ts->swarm_active == 0);
            char wr[40];
            pi_tui_format_tok_rate(wf->tok_per_sec, wr, sizeof(wr));
            StrBuf wrow; sb_init(&wrow);
            sb_printf(&wrow, " %s%s%s %s%s%s %s",
                PI_FG_DIM, last_row ? "└" : "├", PI_RST,
                wf->ok ? PI_FG_GREEN : PI_FG_RED, wf->ok ? "✓" : "✗", PI_RST,
                wf->role[0] ? wf->role : "worker");
            sb_printf(&wrow, " %s(%.1fs%s%s)%s", PI_FG_DIM, (double)wf->elapsed_ms / 1000.0,
                wr[0] ? " · " : "", wr, PI_RST);
            push_dock_row(&ts->sc, cols, wrow.data, PI_FG_CYAN);
            sb_free(&wrow);
        }
        if (ts->swarm_active > 0) {
            StrBuf arow; sb_init(&arow);
            sb_printf(&arow, " %s└%s %s%s %zu active…%s",
                PI_FG_DIM, PI_RST, PI_FG_AMBER, kSpinner[ts->spinner_frame % 10], ts->swarm_active, PI_RST);
            push_dock_row(&ts->sc, cols, arow.data, PI_FG_CYAN);
            sb_free(&arow);
        }
        push_dock_bot(&ts->sc, cols, PI_FG_CYAN);
    }

    /* 3b2. Live Steps / Goal Checklist Dock above editor */
    if (steps_h > 0) {
        size_t done_cnt = 0;
        size_t first_undone = step_total;
        for (size_t si = 0; si < step_total; si++) {
            bool d = use_goal_steps ? ts->ag->goal.items[si].done : ts->tui_todos[si].done;
            if (d) done_cnt++;
            else if (first_undone == step_total) first_undone = si;
        }
        StrBuf ttl; sb_init(&ttl);
        const char *obj = (use_goal_steps && ts->ag->goal.objective) ? ts->ag->goal.objective : "";
        sb_printf(&ttl, "%sSteps (%zu/%zu)%s", PI_FG_TEXT, done_cnt, step_total, PI_RST);
        if (obj[0]) {
            char oclip[48];
            snprintf(oclip, sizeof(oclip), "%s", obj);
            for (size_t oi = 0; oclip[oi]; oi++) if (oclip[oi] == '\n' || oclip[oi] == '\r') oclip[oi] = ' ';
            sb_printf(&ttl, " · %s%s%s", PI_FG_DIM, oclip, PI_RST);
        }
        push_dock_top(&ts->sc, cols, ttl.data, PI_FG_PURPLE);
        sb_free(&ttl);

        size_t win_start = 0;
        if (first_undone < step_total && first_undone > 1) win_start = first_undone - 1;
        if (win_start + (size_t)step_show > step_total) {
            win_start = step_total > (size_t)step_show ? step_total - (size_t)step_show : 0;
        }
        for (int k = 0; k < step_show; k++) {
            size_t si = win_start + (size_t)k;
            bool d = use_goal_steps ? ts->ag->goal.items[si].done : ts->tui_todos[si].done;
            const char *txt = use_goal_steps ? (ts->ag->goal.items[si].text ? ts->ag->goal.items[si].text : "") : ts->tui_todos[si].text;
            StrBuf srow; sb_init(&srow);
            if (d) {
                sb_printf(&srow, " %s✓%s %s%s%s", PI_FG_GREEN, PI_RST, PI_FG_DIM, txt, PI_RST);
            } else if (si == first_undone) {
                const char *sym = ts->busy ? kSpinner[ts->spinner_frame % 10] : "▶";
                sb_printf(&srow, " %s%s%s %s%s%s", ts->busy ? PI_FG_AMBER : PI_FG_CYAN, sym, PI_RST, PI_FG_TEXT, txt, PI_RST);
            } else {
                sb_printf(&srow, " %s○ %s%s", PI_FG_DIM, txt, PI_RST);
            }
            push_dock_row(&ts->sc, cols, srow.data, PI_FG_PURPLE);
            sb_free(&srow);
        }
        push_dock_bot(&ts->sc, cols, PI_FG_PURPLE);
    }

    /* 3b3. Active Background Jobs Strip above editor */
    if (bg_h > 0 && first_bg >= 0) {
        const PiBgJobSnapshot *jb = &bg_snaps[first_bg];
        int64_t el = pi_now_ms() - jb->started_ms;
        if (el < 0) el = 0;
        StrBuf bgl; sb_init(&bgl);
        sb_printf(&bgl, "  %s%s%s %s%s%s %s· %.48s (%.1fs)%s",
            PI_FG_AMBER, kSpinner[ts->spinner_frame % 10], PI_RST,
            PI_FG_CYAN, jb->id, PI_RST,
            PI_FG_DIM, jb->cmd[0] ? jb->cmd : "job", (double)el / 1000.0, PI_RST);
        if (bg_running > 1) {
            sb_printf(&bgl, "  %s[+%zu more]%s", PI_FG_DIM, bg_running - 1, PI_RST);
        }
        pi_screen_push_line(&ts->sc, bgl.data);
        sb_free(&bgl);
    }

    /* 3b4. Extension widgets above editor */
    if (w_above_n > 0) {
        StrBuf wl; sb_init(&wl);
        for (size_t wi = 0; wi < w_above_n; wi++) {
            sb_reset(&wl);
            sb_printf(&wl, "%s%s%s", PI_FG_CYAN, w_above[wi], PI_RST);
            pi_screen_push_line(&ts->sc, wl.data);
        }
        sb_free(&wl);
    }

    /* 3c. Queued steer / follow-up preview above editor */
    if (queue_h > 0) {
        StrBuf ql; sb_init(&ql);
        size_t shown = 0;
        bool overflow = (qtotal > 3);
        size_t limit = overflow ? 2 : qtotal;
        for (size_t qi = 0; qi < ts->steer_count && shown < limit; qi++, shown++) {
            sb_reset(&ql);
            const char *txt = ts->steer_queue[qi] ? ts->steer_queue[qi] : "";
            int max_txt = cols - 12;
            if (max_txt < 8) max_txt = 8;
            sb_printf(&ql, "  %s↳ steer:%s %s", PI_FG_AMBER, PI_RST, PI_FG_DIM);
            size_t tlen = strlen(txt);
            int taken = 0;
            for (size_t c = 0; c < tlen && taken < max_txt; c++, taken++) {
                char ch = (txt[c] == '\n' || txt[c] == '\r') ? ' ' : txt[c];
                sb_putc(&ql, ch);
            }
            if ((int)tlen > max_txt) sb_puts(&ql, "…");
            sb_puts(&ql, PI_RST);
            pi_screen_push_line(&ts->sc, ql.data);
        }
        for (size_t qi = 0; qi < ts->queued_count && shown < limit; qi++, shown++) {
            sb_reset(&ql);
            const char *txt = ts->queued_prompts[qi] ? ts->queued_prompts[qi] : "";
            int max_txt = cols - 12;
            if (max_txt < 8) max_txt = 8;
            sb_printf(&ql, "  %s↳ next: %s %s", PI_FG_CYAN, PI_RST, PI_FG_DIM);
            size_t tlen = strlen(txt);
            int taken = 0;
            for (size_t c = 0; c < tlen && taken < max_txt; c++, taken++) {
                char ch = (txt[c] == '\n' || txt[c] == '\r') ? ' ' : txt[c];
                sb_putc(&ql, ch);
            }
            if ((int)tlen > max_txt) sb_puts(&ql, "…");
            sb_puts(&ql, PI_RST);
            pi_screen_push_line(&ts->sc, ql.data);
        }
        if (overflow) {
            sb_reset(&ql);
            sb_printf(&ql, "  %s↳ (+%zu more queued · ↑ to edit)%s", PI_FG_DIM, qtotal - shown, PI_RST);
            pi_screen_push_line(&ts->sc, ql.data);
        }
        sb_free(&ql);
    }

    /* 4. Editor box with thinking-level border + spinner */
    const char *bcol = thinking_border_color(ts->ag->thinking);
    StrBuf top; sb_init(&top);
    sb_puts(&top, bcol);
    if (ts->busy) {
        int64_t now_ms = pi_now_ms();
        int64_t total_ms = now_ms - ts->busy_start_ms;
        if (total_ms < 0) total_ms = 0;
        int64_t phase_ms = (ts->phase_start_ms > 0) ? (now_ms - ts->phase_start_ms) : total_ms;
        if (phase_ms < 0) phase_ms = 0;
        const char *phase = ts->ag->js_ext.ui_working_msg[0] ? ts->ag->js_ext.ui_working_msg
                          : (ts->busy_phase ? ts->busy_phase : "Working");
        if (strcmp(phase, "Connecting") == 0 && phase_ms >= 3000) {
            phase = "Waiting on model";
        }
        char label[360];
        char total_buf[48];
        total_buf[0] = '\0';
        if (ts->active_turn > 1 && total_ms - phase_ms >= 1000) {
            snprintf(total_buf, sizeof(total_buf), " · total %.1fs", (double)total_ms / 1000.0);
        }
        char below_buf[48];
        below_buf[0] = '\0';
        if (ts->scroll.from_bottom > 0) {
            snprintf(below_buf, sizeof(below_buf), " · ↓ %d below", ts->scroll.from_bottom);
        }
        if (ts->steer_count > 0 && ts->queued_count > 0) {
            snprintf(label, sizeof(label), "── %s %s %.1fs%s [steer:%zu · next:%zu]%s (Enter steer · Alt+Enter queue · Esc stop) ",
                kSpinner[ts->spinner_frame % 10], phase, (double)phase_ms / 1000.0, total_buf, ts->steer_count, ts->queued_count, below_buf);
        } else if (ts->steer_count > 0) {
            snprintf(label, sizeof(label), "── %s %s %.1fs%s [steer:%zu]%s (Enter steer · Alt+Enter queue · Esc stop) ",
                kSpinner[ts->spinner_frame % 10], phase, (double)phase_ms / 1000.0, total_buf, ts->steer_count, below_buf);
        } else if (ts->queued_count > 0) {
            snprintf(label, sizeof(label), "── %s %s %.1fs%s [next:%zu]%s (Enter steer · Alt+Enter queue · Esc stop) ",
                kSpinner[ts->spinner_frame % 10], phase, (double)phase_ms / 1000.0, total_buf, ts->queued_count, below_buf);
        } else {
            snprintf(label, sizeof(label), "── %s %s %.1fs%s%s (Enter steer · Alt+Enter queue · Esc stop) ",
                kSpinner[ts->spinner_frame % 10], phase, (double)phase_ms / 1000.0, total_buf, below_buf);
        }
        sb_puts(&top, label);
        int rem = cols - (int)pi_utf8_display_width(label);
        pi_append_repeat(&top, "─", rem > 0 ? rem : 0);
    } else if (ts->scroll.from_bottom > 0) {
        char label[128];
        snprintf(label, sizeof(label), "── ↓ %d lines below (scroll down / End) ", ts->scroll.from_bottom);
        sb_puts(&top, label);
        int rem = cols - (int)pi_utf8_display_width(label);
        pi_append_repeat(&top, "─", rem > 0 ? rem : 0);
    } else {
        pi_append_repeat(&top, "─", cols);
    }
    sb_puts(&top, PI_RST);
    pi_screen_push_line(&ts->sc, top.data);
    sb_free(&top);

    int ed_first_row = (int)ts->sc.line_count + 1;
    int ed_start = (int)ed_n > ed_vis ? (int)ed_n - ed_vis : 0;
    for (int r = 0; r < ed_vis; r++) {
        StrBuf el; sb_init(&el);
        int idx = ed_start + r;
        if (idx < (int)ed_n) {
            sb_printf(&el, "%s%s%s", PI_FG_TEXT, ed_lines[idx], PI_RST);
        }
        pi_screen_push_line(&ts->sc, el.data);
        sb_free(&el);
    }
    pi_free_wrapped(ed_lines, ed_n);

    if (ts->modal == MODAL_NONE) {
        /* Compute simple cursor row/col from newline count and offset */
        int crow = 0, ccol = 0;
        const char *ed = ts->editor.data ? ts->editor.data : "";
        for (size_t i = 0; i < ts->cursor && ed[i]; i++) {
            if (ed[i] == '\n') { crow++; ccol = 0; }
            else {
                ccol++;
                if (ccol >= cols - 2) { crow++; ccol = 0; }
            }
        }
        if (crow >= ed_vis) crow = ed_vis - 1;
        cur_row = ed_first_row + crow;
        cur_col = 1 + ccol;
        show_cur = true;
    }

    StrBuf bot; sb_init(&bot);
    sb_puts(&bot, bcol);
    pi_append_repeat(&bot, "─", cols);
    sb_puts(&bot, PI_RST);
    pi_screen_push_line(&ts->sc, bot.data);
    sb_free(&bot);

    /* 4b. Extension widgets below editor */
    if (w_below_n > 0) {
        StrBuf wl; sb_init(&wl);
        for (size_t wi = 0; wi < w_below_n; wi++) {
            sb_reset(&wl);
            sb_printf(&wl, "%s%s%s", PI_FG_DIM, w_below[wi], PI_RST);
            pi_screen_push_line(&ts->sc, wl.data);
        }
        sb_free(&wl);
    }

    /* 5. Two-line Pi Footer */
    StrBuf f1; sb_init(&f1);
    StrBuf left1; sb_init(&left1);
    sb_printf(&left1, "%s%s", PI_FG_DIM, ts->ag->cwd ? ts->ag->cwd : ".");
    if (ts->git_branch[0]) sb_printf(&left1, " (%s)", ts->git_branch);
    if (ts->ag->session.name && ts->ag->session.name[0]) {
        sb_puts(&left1, " · ");
        size_t sn = strlen(ts->ag->session.name);
        if (sn > 32) {
            size_t cut = 29;
            while (cut > 0 && ((unsigned char)ts->ag->session.name[cut] & 0xC0) == 0x80) cut--;
            sb_putn(&left1, ts->ag->session.name, cut);
            sb_puts(&left1, "...");
        } else {
            sb_puts(&left1, ts->ag->session.name);
        }
    }
    sb_puts(&left1, PI_RST);

    const char *toast = (pi_now_ms() < ts->toast_until_ms && ts->toast[0]) ? ts->toast : "";
    StrBuf ext_st; sb_init(&ext_st);
    const char *right1 = toast;
    const char *r1_col = PI_FG_AMBER;
    if (!toast[0] && ts->ag->js_ext.ui_status_count > 0) {
        pi_js_ext_format_status_bar(&ts->ag->js_ext, &ext_st);
        right1 = ext_st.data ? ext_st.data : "";
        r1_col = PI_FG_CYAN;
    }
    int pad1 = cols - (int)pi_utf8_display_width(left1.data) - (int)pi_utf8_display_width(right1);
    sb_puts(&f1, left1.data);
    if (right1[0] && pad1 > 1) {
        for (int i = 0; i < pad1; i++) sb_putc(&f1, ' ');
        sb_printf(&f1, "%s%s%s", r1_col, right1, PI_RST);
    } else if (right1[0]) {
        sb_printf(&f1, " %s%s%s", r1_col, right1, PI_RST);
    }
    pi_screen_push_line(&ts->sc, f1.data);
    sb_free(&ext_st);
    sb_free(&left1);
    sb_free(&f1);

    StrBuf left2; sb_init(&left2);
    const PiUsage *u = &ts->ag->session.total_usage;
    int ctx_k = ts->ag->model ? ts->ag->model->context_window / 1000 : 128;
    int64_t ctx_used = ts->ag->last_turn_ctx_tokens > 0
        ? ts->ag->last_turn_ctx_tokens
        : (u->input_tokens + u->output_tokens);
    double pct = (ts->ag->model && ts->ag->model->context_window > 0)
        ? 100.0 * (double)ctx_used / (double)ts->ag->model->context_window : 0.0;
    sb_printf(&left2, "%s↑%lld ↓%lld",
        PI_FG_DIM, (long long)u->input_tokens, (long long)u->output_tokens);
    if (u->cache_read_tokens > 0) sb_printf(&left2, " R%lld", (long long)u->cache_read_tokens);
    sb_printf(&left2, " $%.3f %.1f%%/%dk", u->cost_usd, pct, ctx_k);
    if (ts->ag->last_turn_tok_per_sec > 0.0) sb_printf(&left2, " %.0f tok/s", ts->ag->last_turn_tok_per_sec);
    if (ts->ag->last_turn_ttft_ms > 0) sb_printf(&left2, " ttft %.2fs", (double)ts->ag->last_turn_ttft_ms / 1000.0);
    sb_puts(&left2, PI_RST);

    StrBuf right2; sb_init(&right2);
    bool has_key = pi_model_has_auth(ts->ag->model, NULL);
    if (ts->ag->mode_name[0] && strcmp(ts->ag->mode_name, "default") != 0) {
        sb_printf(&right2, "%s[%s]%s ", PI_FG_AMBER, ts->ag->mode_name, PI_RST);
    }
    sb_printf(&right2, "%s(%s) %s • %s%s",
        PI_FG_DIM,
        ts->ag->model ? ts->ag->model->provider : "-",
        ts->ag->model ? ts->ag->model->id : "-",
        pi_thinking_name(ts->ag->thinking),
        PI_RST);
    if (ts->ag->model && ts->ag->model->wire == PI_WIRE_ACP) {
        if (has_key) sb_printf(&right2, " %s[ACP]%s", PI_FG_CYAN, PI_RST);
        else sb_printf(&right2, " %s[CLI not installed]%s", PI_FG_AMBER, PI_RST);
    } else if (!has_key) {
        sb_printf(&right2, " %s[no key · /login]%s", PI_FG_AMBER, PI_RST);
    }

    StrBuf f2; sb_init(&f2);
    int pad2 = cols - 1 - (int)pi_utf8_display_width(left2.data) - (int)pi_utf8_display_width(right2.data);
    sb_puts(&f2, left2.data);
    for (int i = 0; i < (pad2 > 1 ? pad2 : 1); i++) sb_putc(&f2, ' ');
    sb_puts(&f2, right2.data);
    pi_screen_push_line(&ts->sc, f2.data);
    sb_free(&left2);
    sb_free(&right2);
    sb_free(&f2);

    if (ts->sel_has) {
        pi_screen_apply_selection(&ts->sc, ts->sel_r0, ts->sel_c0, ts->sel_r1, ts->sel_c1);
    }
    pi_screen_flush(&ts->sc, cur_row, cur_col, show_cur);
}

/* ---------- Clipboard Copy, Media Paste & Drag-Drop Helpers ---------- */
static bool tui_copy_to_clipboard(const char *text) {
    if (!text || !text[0]) return false;
    pi_screen_copy_osc52(text);
#ifdef __APPLE__
    FILE *cp = popen("pbcopy </dev/null >/dev/null 2>&1", "w");
#else
    FILE *cp = popen("wl-copy 2>/dev/null || xclip -selection clipboard 2>/dev/null || xsel -ib 2>/dev/null", "w");
#endif
    if (!cp) return true; /* OSC 52 already sent */
    fputs(text, cp);
    return pclose(cp) == 0;
}

static void tui_insert_text(TuiState *ts, const char *text) {
    if (!ts || !text || !text[0]) return;
    size_t len = strlen(text);
    sb_reserve(&ts->editor, len + 1);
    if (!ts->editor.data) return;
    if (ts->cursor < ts->editor.len) {
        memmove(ts->editor.data + ts->cursor + len, ts->editor.data + ts->cursor, ts->editor.len - ts->cursor + 1);
    } else {
        ts->editor.data[ts->editor.len + len] = '\0';
    }
    memcpy(ts->editor.data + ts->cursor, text, len);
    ts->editor.len += len;
    ts->cursor += len;
    ts->editor.data[ts->editor.len] = '\0';
}

static void tui_insert_formatted_ref(TuiState *ts, const char *ref_text) {
    if (!ts || !ref_text || !ref_text[0]) return;
    if (ts->cursor > 0 && ts->editor.data &&
        ts->editor.data[ts->cursor - 1] != ' ' &&
        ts->editor.data[ts->cursor - 1] != '\n' &&
        ts->editor.data[ts->cursor - 1] != '\t') {
        tui_insert_text(ts, " ");
    }
    tui_insert_text(ts, ref_text);
}

static void tui_toast_attached(TuiState *ts, size_t count, const char *first_name) {
    char msg[160];
    if (count > 1) {
        snprintf(msg, sizeof(msg), "Attached %zu paths (%s, ...)", count, first_name ? first_name : "");
    } else if (first_name && first_name[0]) {
        const char *kind = pi_media_kind_for_path(first_name);
        if (kind) snprintf(msg, sizeof(msg), "Attached %s: %s", kind, first_name);
        else snprintf(msg, sizeof(msg), "Attached: %s", first_name);
    } else {
        snprintf(msg, sizeof(msg), "Attached path");
    }
    set_toast(ts, msg);
}

static char *read_popen_all(const char *cmd) {
    FILE *p = popen(cmd, "r");
    if (!p) return NULL;
    StrBuf sb;
    sb_init(&sb);
    char buf[1024];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), p)) > 0) sb_putn(&sb, buf, n);
    (void)pclose(p);
    if (sb.len == 0) { sb_free(&sb); return NULL; }
    return sb_take(&sb);
}

static bool tui_paste_clipboard_media(TuiState *ts, bool fallback_text) {
#ifdef __APPLE__
    char tmpl[] = "/tmp/pi_clip_XXXXXX";
    int fd = mkstemp(tmpl);
    char png_path[128] = {0};
    if (fd >= 0) {
        close(fd);
        snprintf(png_path, sizeof(png_path), "%s.png", tmpl);
        unlink(tmpl);
    }
    if (png_path[0]) {
        StrBuf cmd;
        sb_init(&cmd);
        sb_printf(&cmd,
            "osascript -l JavaScript -e '"
            "ObjC.import(\"AppKit\");"
            "var pb=$.NSPasteboard.generalPasteboard;"
            "var f=pb.propertyListForType(\"NSFilenamesPboardType\");"
            "var fu=f?ObjC.unwrap(f):null;"
            "if(Array.isArray(fu) && fu.length>0){fu.map(function(p){return \"FILE:\"+p;}).join(\"\\n\");}"
            "else{var img=$.NSImage.alloc.initWithPasteboard(pb);"
            "if(img && !img.isNil() && img.isValid){var rep=$.NSBitmapImageRep.imageRepWithData(img.TIFFRepresentation);"
            "var d=(rep && !rep.isNil())?rep.representationUsingTypeProperties($.NSBitmapImageFileTypePNG,$({})):null;"
            "if(d && !d.isNil() && d.writeToFileAtomically(\"%s\",true)){\"IMG:%s\";}else{\"\";}}else{\"\";}}' </dev/null 2>/dev/null",
            png_path, png_path);
        char *res = read_popen_all(cmd.data);
        sb_free(&cmd);
        if (res) {
            char *tr = pi_trim_inplace(res);
            if (pi_starts_with(tr, "IMG:")) {
                unlink(tmpl);
                struct stat st;
                if (stat(png_path, &st) == 0 && st.st_size > 0) {
                    StrBuf ref; sb_init(&ref);
                    sb_printf(&ref, "@%s ", png_path);
                    tui_insert_formatted_ref(ts, ref.data);
                    sb_free(&ref);
                    set_toast(ts, "Pasted clipboard image");
                    free(res);
                    return true;
                }
            } else if (pi_starts_with(tr, "FILE:")) {
                unlink(png_path);
                StrBuf raw_paths; sb_init(&raw_paths);
                char *line = tr;
                while (line && *line) {
                    char *nl = strchr(line, '\n');
                    if (nl) *nl = '\0';
                    if (pi_starts_with(line, "FILE:")) {
                        const char *fp = line + 5;
                        sb_putc(&raw_paths, '\'');
                        for (const char *s = fp; *s; s++) {
                            if (*s == '\'') sb_puts(&raw_paths, "'\\''");
                            else sb_putc(&raw_paths, *s);
                        }
                        sb_puts(&raw_paths, "' ");
                    }
                    line = nl ? nl + 1 : NULL;
                }
                StrBuf norm; sb_init(&norm);
                size_t cnt = 0; char fname[128] = {0};
                bool ok = pi_normalize_dropped_paths(raw_paths.data, &norm, &cnt, fname, sizeof(fname));
                sb_free(&raw_paths);
                if (ok) {
                    tui_insert_formatted_ref(ts, norm.data);
                    tui_toast_attached(ts, cnt, fname);
                    sb_free(&norm);
                    free(res);
                    return true;
                }
                sb_free(&norm);
            }
            free(res);
        }
        unlink(png_path);
    }
    if (fallback_text) {
        char *txt = read_popen_all("pbpaste </dev/null 2>/dev/null");
        if (txt && txt[0]) {
            StrBuf norm; sb_init(&norm);
            size_t cnt = 0; char fname[128] = {0};
            if (pi_normalize_dropped_paths(txt, &norm, &cnt, fname, sizeof(fname))) {
                tui_insert_formatted_ref(ts, norm.data);
                tui_toast_attached(ts, cnt, fname);
            } else {
                tui_insert_text(ts, txt);
            }
            sb_free(&norm);
            free(txt);
            return true;
        }
        free(txt);
    }
    if (!fallback_text) set_toast(ts, "No image or file in clipboard");
    return false;
#else
    char tmpl[] = "/tmp/pi_clip_XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd >= 0) {
        close(fd);
        char png_path[128];
        snprintf(png_path, sizeof(png_path), "%s.png", tmpl);
        unlink(tmpl);
        StrBuf cmd; sb_init(&cmd);
        sb_printf(&cmd,
            "(wl-paste --type image/png > \"%s\" 2>/dev/null || "
            "xclip -selection clipboard -t image/png -o > \"%s\" 2>/dev/null) </dev/null",
            png_path, png_path);
        int sr = system(cmd.data);
        sb_free(&cmd);
        struct stat st;
        if (sr == 0 && stat(png_path, &st) == 0 && st.st_size > 0) {
            StrBuf ref; sb_init(&ref);
            sb_printf(&ref, "@%s ", png_path);
            tui_insert_formatted_ref(ts, ref.data);
            sb_free(&ref);
            set_toast(ts, "Pasted clipboard image");
            return true;
        }
        unlink(png_path);
    }
    if (fallback_text) {
        char *txt = read_popen_all("(wl-paste --no-newline 2>/dev/null || xclip -o -selection clipboard 2>/dev/null) </dev/null");
        if (txt && txt[0]) {
            StrBuf norm; sb_init(&norm);
            size_t cnt = 0; char fname[128] = {0};
            if (pi_normalize_dropped_paths(txt, &norm, &cnt, fname, sizeof(fname))) {
                tui_insert_formatted_ref(ts, norm.data);
                tui_toast_attached(ts, cnt, fname);
            } else {
                tui_insert_text(ts, txt);
            }
            sb_free(&norm);
            free(txt);
            return true;
        }
        free(txt);
    }
    if (!fallback_text) set_toast(ts, "No image in clipboard");
    return false;
#endif
}

static bool tui_handle_mouse_select(TuiState *ts, KeyEvent ev) {
    if (ev.kind == KEY_MOUSE_PRESS) {
        ts->sel_active = true;
        ts->sel_has = false;
        ts->sel_r0 = ts->sel_r1 = ev.my - 1;
        ts->sel_c0 = ts->sel_c1 = ev.mx - 1;
        return true;
    }
    if (ev.kind == KEY_MOUSE_DRAG) {
        if (!ts->sel_active) return false;
        ts->sel_r1 = ev.my - 1;
        ts->sel_c1 = ev.mx - 1;
        ts->sel_has = (ts->sel_r0 != ts->sel_r1 || ts->sel_c0 != ts->sel_c1);
        return true;
    }
    if (ev.kind == KEY_MOUSE_RELEASE) {
        if (!ts->sel_active) return false;
        ts->sel_active = false;
        if (ts->sel_has) {
            char *copied = pi_screen_extract_selection(&ts->sc, ts->sel_r0, ts->sel_c0, ts->sel_r1, ts->sel_c1);
            if (copied && copied[0]) {
                (void)tui_copy_to_clipboard(copied);
                size_t lines = 1;
                for (const char *p = copied; *p; p++) if (*p == '\n') lines++;
                char msg[64];
                if (lines > 1) snprintf(msg, sizeof(msg), "Copied %zu lines", lines);
                else snprintf(msg, sizeof(msg), "Copied %zu chars", strlen(copied));
                set_toast(ts, msg);
            }
            free(copied);
        }
        return true;
    }
    return false;
}

/* Forward declarations for mid-stream editor & queue helpers */
static void hist_push(TuiState *ts, const char *line);
static void insert_char(TuiState *ts, char c);
static void apply_autocomplete(TuiState *ts, bool execute_if_slash);
static void run_slash_command(TuiState *ts, const char *line);
static void dispatch_tui_input(TuiState *ts, const char *trimmed);

static bool tui_queue_push(char **arr, size_t *cnt, size_t cap, const char *text) {
    if (!text || !text[0] || !cnt || *cnt >= cap) return false;
    arr[(*cnt)++] = pi_strdup(text);
    return true;
}

static void tui_queue_clear(char **arr, size_t *cnt) {
    if (!cnt) return;
    for (size_t i = 0; i < *cnt; i++) {
        free(arr[i]);
        arr[i] = NULL;
    }
    *cnt = 0;
}

static char *tui_drain_steer(void *ud) {
    TuiState *ts = (TuiState *)ud;
    if (!ts || ts->steer_count == 0) return NULL;
    char *msg = ts->steer_queue[0];
    ts->steer_count--;
    if (ts->steer_count > 0) {
        memmove(&ts->steer_queue[0], &ts->steer_queue[1], ts->steer_count * sizeof(char *));
    }
    ts->steer_queue[ts->steer_count] = NULL;
    if (msg && msg[0]) {
        add_item(ts, ITEM_USER, msg);
        set_toast(ts, "Steer applied");
        render_frame(ts);
    }
    return msg;
}

static bool tui_pop_last_queued_to_editor(TuiState *ts) {
    char *popped = NULL;
    const char *kind = NULL;
    if (ts->queued_count > 0) {
        popped = ts->queued_prompts[--ts->queued_count];
        ts->queued_prompts[ts->queued_count] = NULL;
        kind = "follow-up";
    } else if (ts->steer_count > 0) {
        popped = ts->steer_queue[--ts->steer_count];
        ts->steer_queue[ts->steer_count] = NULL;
        kind = "steer";
    }
    if (!popped) return false;
    sb_reset(&ts->editor);
    sb_puts(&ts->editor, popped);
    ts->cursor = ts->editor.len;
    free(popped);
    char msg[64];
    snprintf(msg, sizeof(msg), "Recalled %s draft", kind);
    set_toast(ts, msg);
    return true;
}

static bool tui_is_instant_busy_slash(const char *trimmed) {
    if (!trimmed || trimmed[0] != '/') return false;
    const char *s = trimmed + 1;
    const char *sp = strchr(s, ' ');
    size_t clen = sp ? (size_t)(sp - s) : strlen(s);
    const char *args = sp ? sp + 1 : "";
    while (*args == ' ' || *args == '\t') args++;

    if (clen == 4 && strncmp(s, "help", 4) == 0) return true;
    if (clen == 4 && strncmp(s, "copy", 4) == 0) return true;
    if (clen == 5 && strncmp(s, "paste", 5) == 0) return true;
    if (clen == 4 && strncmp(s, "pins", 4) == 0) return true;
    if (clen == 3 && strncmp(s, "pin", 3) == 0 && args[0]) return true;
    if (clen == 5 && strncmp(s, "unpin", 5) == 0 && args[0]) return true;
    if (clen == 3 && strncmp(s, "ext", 3) == 0) return true;
    if (clen == 3 && strncmp(s, "mcp", 3) == 0) return true;
    if (clen == 9 && strncmp(s, "subagents", 9) == 0) return true;
    if (clen == 9 && strncmp(s, "templates", 9) == 0) return true;
    if (clen == 4 && strncmp(s, "name", 4) == 0) return true;
    if (clen == 9 && strncmp(s, "max-turns", 9) == 0) return true;
    if (clen == 7 && strncmp(s, "offload", 7) == 0) return true;
    if (clen == 5 && strncmp(s, "theme", 5) == 0) return true;
    if (clen == 4 && strncmp(s, "quit", 4) == 0) return true;
    if (clen == 4 && strncmp(s, "exit", 4) == 0) return true;
    if (clen == 5 && strncmp(s, "steer", 5) == 0 && args[0]) return true;
    if (clen == 5 && strncmp(s, "queue", 5) == 0 && args[0]) return true;
    if (clen == 8 && strncmp(s, "followup", 8) == 0 && args[0]) return true;
    if (clen == 8 && strncmp(s, "thinking", 8) == 0 && args[0]) return true;
    if (clen == 4 && strncmp(s, "mode", 4) == 0 && args[0]) return true;
    if (clen == 4 && strncmp(s, "goal", 4) == 0 && (!args[0] || strcmp(args, "status") == 0)) return true;
    return false;
}

static bool tui_handle_editor_key(TuiState *ts, KeyEvent ev) {
    if (ev.kind == KEY_PASTE_START) {
        ts->in_paste = true;
        sb_reset(&ts->paste_buf);
        return true;
    }
    if (ev.kind == KEY_PASTE_END) {
        ts->in_paste = false;
        if (ts->paste_buf.len == 0) {
            (void)tui_paste_clipboard_media(ts, false);
        } else {
            StrBuf norm; sb_init(&norm);
            size_t cnt = 0; char fname[128] = {0};
            if (pi_normalize_dropped_paths(ts->paste_buf.data, &norm, &cnt, fname, sizeof(fname))) {
                tui_insert_formatted_ref(ts, norm.data);
                tui_toast_attached(ts, cnt, fname);
            } else {
                tui_insert_text(ts, ts->paste_buf.data);
            }
            sb_free(&norm);
        }
        sb_reset(&ts->paste_buf);
        return true;
    }
    if (ts->in_paste) {
        if (ev.kind == KEY_ENTER || ev.kind == KEY_ALT_ENTER || ev.kind == KEY_NEWLINE || ev.kind == KEY_CTRL_J) {
            sb_putc(&ts->paste_buf, '\n');
        } else if (ev.kind == KEY_TAB) {
            sb_putc(&ts->paste_buf, '\t');
        } else if (ev.kind == KEY_CHAR) {
            sb_putc(&ts->paste_buf, (char)ev.ch);
        }
        return true;
    }
    switch (ev.kind) {
        case KEY_NEWLINE:
        case KEY_CTRL_J:
            insert_char(ts, '\n');
            return true;
        case KEY_BACKSPACE:
            if (ts->cursor > 0) {
                memmove(ts->editor.data + ts->cursor - 1, ts->editor.data + ts->cursor, ts->editor.len - ts->cursor + 1);
                ts->editor.len--;
                ts->cursor--;
            }
            return true;
        case KEY_DELETE:
            if (ts->cursor < ts->editor.len) {
                memmove(ts->editor.data + ts->cursor, ts->editor.data + ts->cursor + 1, ts->editor.len - ts->cursor);
                ts->editor.len--;
            }
            return true;
        case KEY_LEFT:
            if (ts->cursor > 0) ts->cursor--;
            return true;
        case KEY_RIGHT:
            if (ts->cursor < ts->editor.len) ts->cursor++;
            return true;
        case KEY_ALT_LEFT:
            while (ts->cursor > 0 && ts->editor.data[ts->cursor - 1] == ' ') ts->cursor--;
            while (ts->cursor > 0 && ts->editor.data[ts->cursor - 1] != ' ') ts->cursor--;
            return true;
        case KEY_ALT_RIGHT:
            while (ts->cursor < ts->editor.len && ts->editor.data[ts->cursor] != ' ') ts->cursor++;
            while (ts->cursor < ts->editor.len && ts->editor.data[ts->cursor] == ' ') ts->cursor++;
            return true;
        case KEY_HOME:
        case KEY_CTRL_A:
            while (ts->cursor > 0 && ts->editor.data[ts->cursor - 1] != '\n') ts->cursor--;
            return true;
        case KEY_END:
        case KEY_CTRL_E:
            while (ts->cursor < ts->editor.len && ts->editor.data[ts->cursor] != '\n') ts->cursor++;
            return true;
        case KEY_CTRL_K:
            if (ts->editor.data) {
                ts->editor.len = ts->cursor;
                ts->editor.data[ts->cursor] = '\0';
            }
            return true;
        case KEY_CTRL_U:
            if (ts->cursor > 0) {
                memmove(ts->editor.data, ts->editor.data + ts->cursor, ts->editor.len - ts->cursor + 1);
                ts->editor.len -= ts->cursor;
                ts->cursor = 0;
            }
            return true;
        case KEY_CTRL_W: {
            size_t end = ts->cursor;
            while (ts->cursor > 0 && ts->editor.data[ts->cursor - 1] == ' ') ts->cursor--;
            while (ts->cursor > 0 && ts->editor.data[ts->cursor - 1] != ' ') ts->cursor--;
            memmove(ts->editor.data + ts->cursor, ts->editor.data + end, ts->editor.len - end + 1);
            ts->editor.len -= (end - ts->cursor);
            return true;
        }
        case KEY_CHAR:
            insert_char(ts, (char)ev.ch);
            return true;
        default:
            return false;
    }
}

static bool tui_maybe_snap_raw_drop(TuiState *ts, int burst_chars) {
    if (!ts || burst_chars < 6 || !ts->editor.data || ts->editor.len < 6) return false;
    char c0 = ts->editor.data[0];
    if (c0 != '/' && c0 != '\'' && c0 != '"' && c0 != '~' && c0 != 'f') return false;
    StrBuf norm;
    sb_init(&norm);
    size_t cnt = 0;
    char fname[128] = {0};
    bool ok = pi_normalize_dropped_paths(ts->editor.data, &norm, &cnt, fname, sizeof(fname));
    if (ok) {
        sb_reset(&ts->editor);
        sb_puts(&ts->editor, norm.data);
        ts->cursor = ts->editor.len;
        tui_toast_attached(ts, cnt, fname);
    }
    sb_free(&norm);
    return ok;
}

static bool tui_try_rewrite_drop_submit(TuiState *ts, const char *tr, StrBuf *out) {
    if (!tr || !tr[0]) return false;
    if (!(tr[0] == '/' || tr[0] == '\'' || tr[0] == '"' ||
          pi_starts_with(tr, "file://") || pi_starts_with(tr, "~/"))) {
        return false;
    }
    size_t cnt = 0;
    char fname[128] = {0};
    bool ok = pi_rewrite_leading_dropped_paths(tr, out, &cnt, fname, sizeof(fname));
    if (ok) tui_toast_attached(ts, cnt, fname);
    return ok;
}

static void tui_submit_busy_line(TuiState *ts, const char *tr, bool force_followup) {
    if (!tr || !tr[0]) return;
    StrBuf drop_rw;
    sb_init(&drop_rw);
    bool was_drop = tui_try_rewrite_drop_submit(ts, tr, &drop_rw);
    const char *eff = was_drop ? drop_rw.data : tr;
    hist_push(ts, eff);
    if (!was_drop && !force_followup && eff[0] == '/') {
        if (tui_is_instant_busy_slash(eff)) {
            if (strcmp(eff, "/quit") == 0 || strcmp(eff, "/exit") == 0) {
                ts->ag->abort_flag = 1;
                ts->quit = true;
                set_toast(ts, "Stopping and exiting...");
            } else {
                run_slash_command(ts, eff);
            }
        } else if (tui_queue_push(ts->queued_prompts, &ts->queued_count, 16, eff)) {
            char qmsg[96];
            snprintf(qmsg, sizeof(qmsg), "Queued %s (runs after turn)", eff);
            set_toast(ts, qmsg);
        } else {
            set_toast(ts, "Queue full (16 max)");
        }
    } else if (!was_drop && !force_followup && eff[0] == '!') {
        if (tui_queue_push(ts->queued_prompts, &ts->queued_count, 16, eff)) {
            set_toast(ts, "Queued shell command (runs after turn)");
        } else {
            set_toast(ts, "Queue full (16 max)");
        }
    } else if (force_followup) {
        if (tui_queue_push(ts->queued_prompts, &ts->queued_count, 16, eff)) {
            char qmsg[96];
            snprintf(qmsg, sizeof(qmsg), "Follow-up queued (%zu)", ts->queued_count);
            set_toast(ts, qmsg);
        } else {
            set_toast(ts, "Follow-up queue full (16 max)");
        }
    } else {
        if (tui_queue_push(ts->steer_queue, &ts->steer_count, 16, eff)) {
            set_toast(ts, "Steer queued (next turn) · Alt+Enter for follow-up");
        } else {
            set_toast(ts, "Steer queue full (16 max)");
        }
    }
    sb_free(&drop_rw);
}

static void tui_maybe_start_title_digest(TuiState *ts) {
    if (!ts || !ts->ag || ts->ag->session.name_is_manual || ts->ag->abort_flag) return;
    if (ts->title_fd >= 0 || ts->ag->session.msg_count < 2) return;
    if (!ts->ag->model || ts->ag->model->wire == PI_WIRE_ACP) return;
    if (ts->title_ai_count >= 2) return;
    if (ts->title_ai_count == 1 && ts->ag->session.msg_count < 12) return;

    bool has_nontrivial = false;
    for (size_t i = 0; i < ts->ag->session.msg_count; i++) {
        const PiMessage *m = &ts->ag->session.messages[i];
        if (m->role != PI_ROLE_USER) continue;
        for (size_t j = 0; j < m->block_count; j++) {
            if (m->blocks[j].type == PI_BLOCK_TEXT && m->blocks[j].text) {
                char *t = pi_session_make_title(m->blocks[j].text);
                if (t && !pi_session_is_trivial_prompt(t)) has_nontrivial = true;
                free(t);
            }
            if (has_nontrivial) break;
        }
        if (has_nontrivial) break;
    }
    if (!has_nontrivial) return;

    int fds[2];
    if (pipe(fds) != 0) return;
    (void)fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]); close(fds[1]);
        return;
    }
    if (pid == 0) {
        if (setsid() < 0) (void)setpgid(0, 0);
        close(fds[0]);
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            dup2(dn, STDIN_FILENO);
            dup2(dn, STDOUT_FILENO);
            dup2(dn, STDERR_FILENO);
            if (dn > STDERR_FILENO) close(dn);
        }
        pi_set_poll_tick(NULL, NULL);
        char *title = pi_agent_digest_session_title(ts->ag);
        if (title && title[0]) {
            size_t len = strlen(title);
            size_t off = 0;
            while (off < len) {
                ssize_t w = write(fds[1], title + off, len - off);
                if (w <= 0) break;
                off += (size_t)w;
            }
        }
        free(title);
        close(fds[1]);
        _exit(0);
    }
    close(fds[1]);
    (void)fcntl(fds[0], F_SETFL, O_NONBLOCK);
    ts->title_fd = fds[0];
    ts->title_pid = pid;
    ts->title_ai_count++;
    sb_reset(&ts->title_buf);
}

static bool tui_poll_title_digest(TuiState *ts) {
    if (!ts || ts->title_fd < 0) return false;
    char buf[256];
    bool eof = false;
    for (;;) {
        ssize_t n = read(ts->title_fd, buf, sizeof(buf));
        if (n > 0) {
            if (ts->title_buf.len < 256) {
                size_t take = (size_t)n;
                if (ts->title_buf.len + take > 256) take = 256 - ts->title_buf.len;
                sb_putn(&ts->title_buf, buf, take);
            }
        } else if (n == 0) {
            eof = true;
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            if (errno != EAGAIN && errno != EWOULDBLOCK) eof = true;
            break;
        }
    }
    if (!eof) return false;
    close(ts->title_fd);
    ts->title_fd = -1;
    if (ts->title_pid > 0) {
        int st = 0;
        (void)waitpid(ts->title_pid, &st, 0);
        ts->title_pid = -1;
    }
    bool updated = false;
    if (ts->title_buf.len > 0 && !ts->ag->session.name_is_manual) {
        char *tr = pi_trim_inplace(ts->title_buf.data);
        if (tr[0] && !pi_session_is_trivial_prompt(tr)) {
            (void)pi_session_set_auto_name(&ts->ag->session, tr);
            updated = true;
        }
    }
    sb_reset(&ts->title_buf);
    return updated;
}

/* ---------- Live Polling During Streaming / Bash ---------- */
static void tui_poll_tick(void *ud) {
    TuiState *ts = (TuiState *)ud;
    if (!ts) return;
    if (g_suspend_req || g_resumed) {
        tui_handle_suspend_resume(ts);
    }
    int64_t now = pi_now_ms();
    bool need_redraw = false;

    if (now - ts->last_tick_ms >= 90) {
        ts->last_tick_ms = now;
        ts->spinner_frame = (ts->spinner_frame + 1) % 10;
        need_redraw = true;
    }

    /* Drain up to 16 queued keypress/wheel events so scrolling & typing stay smooth during fast streaming */
    for (int n_ev = 0; n_ev < 16; n_ev++) {
        KeyEvent ev = poll_key(0);
        if (ev.kind == KEY_NONE) break;
        if (ev.kind == KEY_PASTE_START || ev.kind == KEY_PASTE_END || ts->in_paste) {
            tui_handle_editor_key(ts, ev);
            need_redraw = true;
            continue;
        }
        if (ev.kind == KEY_CTRL_CHAR && ev.ch == 'z') {
            g_suspend_req = 1;
            tui_handle_suspend_resume(ts);
            need_redraw = true;
            continue;
        }
        if (ev.kind == KEY_CTRL_O) {
            ts->settings.expand_tools = !ts->settings.expand_tools;
            need_redraw = true;
            continue;
        }
        if (ev.kind == KEY_CTRL_T) {
            ts->settings.show_thinking = !ts->settings.show_thinking;
            need_redraw = true;
            continue;
        }
        if (ev.kind == KEY_CTRL_CHAR && ev.ch == 'v') {
            (void)tui_paste_clipboard_media(ts, true);
            update_autocomplete(ts);
            need_redraw = true;
            continue;
        }
        if (tui_handle_mouse_select(ts, ev)) { need_redraw = true; continue; }
        if (ev.kind == KEY_PGUP) { ts->sel_has = false; pi_scroll_up(&ts->scroll, 8); need_redraw = true; continue; }
        if (ev.kind == KEY_PGDN) { ts->sel_has = false; pi_scroll_down(&ts->scroll, 8); need_redraw = true; continue; }
        if (ev.kind == KEY_MOUSE_UP) { ts->sel_has = false; pi_scroll_up(&ts->scroll, 3); need_redraw = true; continue; }
        if (ev.kind == KEY_MOUSE_DOWN) { ts->sel_has = false; pi_scroll_down(&ts->scroll, 3); need_redraw = true; continue; }
        ts->sel_has = false;
        if (ev.kind == KEY_END && ts->editor.len == 0 && ts->scroll.pinned) {
            pi_scroll_reset(&ts->scroll);
            need_redraw = true;
            continue;
        }

        if (ts->ac_active) {
            if (ev.kind == KEY_UP) {
                ts->ac_sel = (ts->ac_sel > 0) ? ts->ac_sel - 1 : (int)ts->ac_match_count - 1;
                need_redraw = true;
                continue;
            }
            if (ev.kind == KEY_DOWN) {
                ts->ac_sel = (ts->ac_sel + 1 < (int)ts->ac_match_count) ? ts->ac_sel + 1 : 0;
                need_redraw = true;
                continue;
            }
            if (ev.kind == KEY_TAB) {
                apply_autocomplete(ts, false);
                update_autocomplete(ts);
                need_redraw = true;
                continue;
            }
            if (ev.kind == KEY_ENTER) {
                apply_autocomplete(ts, true);
                update_autocomplete(ts);
                need_redraw = true;
                continue;
            }
            if (ev.kind == KEY_ESC) {
                ts->ac_active = false;
                need_redraw = true;
                continue;
            }
        }

        if (ev.kind == KEY_ESC) {
            ts->ag->abort_flag = 1;
            set_toast(ts, "Interrupting...");
            need_redraw = true;
        } else if (ev.kind == KEY_CTRL_C) {
            if (ts->editor.len > 0) {
                sb_reset(&ts->editor);
                ts->cursor = 0;
                ts->ac_active = false;
                set_toast(ts, "Cleared draft (Esc or Ctrl+C again to stop)");
            } else {
                ts->ag->abort_flag = 1;
                set_toast(ts, "Interrupting...");
            }
            need_redraw = true;
        } else if (ev.kind == KEY_UP && ts->editor.len == 0) {
            if (tui_pop_last_queued_to_editor(ts)) {
                update_autocomplete(ts);
                need_redraw = true;
            }
        } else if ((ev.kind == KEY_ENTER || ev.kind == KEY_ALT_ENTER) && ts->editor.len > 0) {
            if (ev.kind == KEY_ENTER && ts->editor.data[ts->editor.len - 1] == '\\') {
                ts->editor.data[ts->editor.len - 1] = '\n';
                ts->cursor = ts->editor.len;
                need_redraw = true;
                continue;
            }
            char *line = sb_take(&ts->editor);
            ts->cursor = 0;
            ts->ac_active = false;
            char *tr = pi_trim_inplace(line);
            if (tr[0]) tui_submit_busy_line(ts, tr, ev.kind == KEY_ALT_ENTER);
            free(line);
            need_redraw = true;
        } else if (tui_handle_editor_key(ts, ev)) {
            if (ev.kind == KEY_CHAR && !ts->in_paste) {
                int burst = 1;
                while (burst < 512) {
                    KeyEvent nx = poll_key(0);
                    if (nx.kind == KEY_CHAR) {
                        insert_char(ts, (char)nx.ch);
                        burst++;
                    } else if (nx.kind == KEY_NONE) {
                        break;
                    } else {
                        g_pushback_ev = nx;
                        break;
                    }
                }
                (void)tui_maybe_snap_raw_drop(ts, burst);
            }
            update_autocomplete(ts);
            need_redraw = true;
        }
    }

    if (tui_poll_title_digest(ts)) need_redraw = true;
    if (pi_theme_check_reload()) need_redraw = true;
    if (need_redraw || g_resized) render_frame(ts);
}

/* ---------- Agent Event Callbacks ---------- */
static void ev_turn_start(int turn, void *ud) {
    TuiState *ts = (TuiState *)ud;
    int64_t now = pi_now_ms();
    ts->active_turn = turn;
    ts->turn_start_ms = now;
    ts->phase_start_ms = now;
    ts->first_token_ms = 0;
    ts->active_think_idx = -1;
    ts->active_asst_idx = -1;
    ts->busy_phase = "Connecting";
    ts->last_render_ms = now;
    render_frame(ts);
}

static void ev_thinking_delta(const char *delta, void *ud) {
    TuiState *ts = (TuiState *)ud;
    int64_t now = pi_now_ms();
    bool is_first = (ts->first_token_ms == 0);
    if (is_first) ts->first_token_ms = now;
    if (!ts->busy_phase || strcmp(ts->busy_phase, "Thinking") != 0) ts->phase_start_ms = now;
    ts->busy_phase = "Thinking";
    if (ts->active_think_idx < 0) {
        add_item(ts, ITEM_THINKING, "");
        ts->active_think_idx = (int)ts->item_count - 1;
    }
    sb_puts(&ts->items[ts->active_think_idx].text, delta);
    if (is_first || now - ts->last_render_ms >= 16) {
        ts->last_render_ms = now;
        render_frame(ts);
    }
}

static void ev_text_delta(const char *delta, void *ud) {
    TuiState *ts = (TuiState *)ud;
    int64_t now = pi_now_ms();
    bool is_first = (ts->first_token_ms == 0);
    if (is_first) ts->first_token_ms = now;
    if (!ts->busy_phase || strcmp(ts->busy_phase, "Streaming") != 0) ts->phase_start_ms = now;
    ts->busy_phase = "Streaming";
    if (ts->active_asst_idx < 0) {
        add_item(ts, ITEM_ASSISTANT, "");
        ts->active_asst_idx = (int)ts->item_count - 1;
    }
    sb_puts(&ts->items[ts->active_asst_idx].text, delta);
    if (is_first || now - ts->last_render_ms >= 16) {
        ts->last_render_ms = now;
        render_frame(ts);
    }
}

static void tui_apply_pending_todo(TuiState *ts, const TuiItem *it) {
    if (!ts || !it || strcmp(it->tool_name, "todo") != 0) return;
    if (strcmp(it->pending_todo_action, "add") == 0 && it->pending_todo_text[0] && ts->tui_todo_count < 32) {
        TuiStepItem *st = &ts->tui_todos[ts->tui_todo_count++];
        st->id = ++ts->tui_todo_next_id;
        st->done = false;
        snprintf(st->text, sizeof(st->text), "%s", it->pending_todo_text);
    } else if (strcmp(it->pending_todo_action, "done") == 0 && it->pending_todo_id > 0) {
        for (size_t i = 0; i < ts->tui_todo_count; i++) {
            if (ts->tui_todos[i].id == it->pending_todo_id) {
                ts->tui_todos[i].done = true;
                break;
            }
        }
    } else if (strcmp(it->pending_todo_action, "clear") == 0) {
        ts->tui_todo_count = 0;
        ts->tui_todo_next_id = 0;
    }
}

static void ev_subagent_progress(
    size_t done,
    size_t total,
    size_t active,
    size_t ok_count,
    size_t err_count,
    const char *role,
    bool last_ok,
    int64_t elapsed_ms,
    const PiSubagentStats *stats,
    void *ud
) {
    TuiState *ts = (TuiState *)ud;
    size_t prev_done = ts->swarm_done;
    if (!ts->swarm_live) {
        ts->swarm_live = true;
        ts->swarm_start_ms = pi_now_ms();
        ts->swarm_sum_tok_s = 0.0;
        ts->swarm_cost_usd = 0.0;
        ts->swarm_feed_count = 0;
    }
    ts->swarm_done = done;
    ts->swarm_total = total;
    ts->swarm_active = active;
    ts->swarm_ok = ok_count;
    ts->swarm_err = err_count;
    if (done > prev_done && stats) {
        ts->swarm_sum_tok_s += stats->tok_per_sec;
        ts->swarm_cost_usd += stats->cost_usd;
        TuiWorkerFeedItem wf;
        memset(&wf, 0, sizeof(wf));
        snprintf(wf.role, sizeof(wf.role), "%s", (role && role[0]) ? role : "worker");
        wf.ok = last_ok;
        wf.elapsed_ms = elapsed_ms;
        wf.tok_per_sec = stats->tok_per_sec;
        if (ts->swarm_feed_count < 4) {
            ts->swarm_feed[ts->swarm_feed_count++] = wf;
        } else {
            for (size_t i = 0; i < 3; i++) ts->swarm_feed[i] = ts->swarm_feed[i + 1];
            ts->swarm_feed[3] = wf;
        }
    }
    int64_t now = pi_now_ms();
    if (!ts->busy_phase || strncmp(ts->busy_phase, "Subagent ", 9) != 0) ts->phase_start_ms = now;
    snprintf(ts->busy_phase_buf, sizeof(ts->busy_phase_buf), "Subagent %zu/%zu", done, total);
    ts->busy_phase = ts->busy_phase_buf;

    if (done == total || now - ts->swarm_last_render_ms >= 33) {
        ts->swarm_last_render_ms = now;
        render_frame(ts);
    }
}

static void ev_tool_start(const char *id, const char *name, const char *args_json, void *ud) {
    TuiState *ts = (TuiState *)ud;
    ts->active_asst_idx = -1;
    ts->active_think_idx = -1;
    snprintf(ts->busy_phase_buf, sizeof(ts->busy_phase_buf), "%s", pi_tui_tool_label(name));
    ts->busy_phase = ts->busy_phase_buf;
    int64_t now = pi_now_ms();
    ts->phase_start_ms = now;
    ts->last_render_ms = now;
    TuiItem *it = add_item(ts, ITEM_TOOL, "");
    if (it) {
        snprintf(it->tool_id, sizeof(it->tool_id), "%s", id ? id : "");
        snprintf(it->tool_name, sizeof(it->tool_name), "%s", name ? name : "tool");
        summarize_tool_args(it->tool_name, args_json, it->tool_summary, sizeof(it->tool_summary));
        it->tool_running = true;
        it->tool_start_ms = now;
        if (strcmp(it->tool_name, "subagent") == 0) {
            snprintf(ts->swarm_label, sizeof(ts->swarm_label), "Subagent");
            ts->swarm_start_ms = now;
            ts->swarm_sum_tok_s = 0.0;
            ts->swarm_cost_usd = 0.0;
            ts->swarm_done = 0;
            ts->swarm_total = 0;
            ts->swarm_active = 0;
            ts->swarm_ok = 0;
            ts->swarm_err = 0;
            ts->swarm_feed_count = 0;
        } else if (strcmp(it->tool_name, "todo") == 0 && args_json && args_json[0]) {
            char jerr[64];
            JsonVal *v = json_parse(args_json, jerr, sizeof(jerr));
            if (v) {
                snprintf(it->pending_todo_action, sizeof(it->pending_todo_action), "%s", json_get_str(v, "action", ""));
                snprintf(it->pending_todo_text, sizeof(it->pending_todo_text), "%s", json_get_str(v, "text", ""));
                it->pending_todo_id = (int)json_get_num(v, "id", 0);
                json_free(v);
            }
        }
    }
    render_frame(ts);
}

static void ev_tool_end(const char *id, const char *name, const char *result, bool is_error, int64_t elapsed_ms, void *ud) {
    TuiState *ts = (TuiState *)ud;
    for (int i = (int)ts->item_count - 1; i >= 0; i--) {
        if (ts->items[i].kind == ITEM_TOOL && id && strcmp(ts->items[i].tool_id, id) == 0) {
            TuiItem *it = &ts->items[i];
            sb_reset(&it->text);
            sb_puts(&it->text, result ? result : "");
            it->tool_running = false;
            it->tool_error = is_error;
            it->tool_elapsed_ms = elapsed_ms;
            if (!is_error && name && strcmp(name, "todo") == 0) {
                tui_apply_pending_todo(ts, it);
            }
            if (name && strcmp(name, "subagent") == 0 && ts->swarm_total > 0) {
                it->tool_is_batch = true;
                it->batch_done = ts->swarm_done;
                it->batch_total = ts->swarm_total;
                it->batch_ok = ts->swarm_ok;
                it->batch_err = ts->swarm_err;
                it->batch_tok_s = ts->swarm_sum_tok_s;
                it->batch_cost_usd = ts->swarm_cost_usd;
            }
            break;
        }
    }
    if (name && strcmp(name, "subagent") == 0) {
        ts->swarm_live = false;
    }
    render_frame(ts);
}

static void ev_turn_end(const PiUsage *usage, const char *stop_reason, void *ud) {
    (void)usage; (void)stop_reason;
    TuiState *ts = (TuiState *)ud;
    render_frame(ts);
}

static void ev_error(const char *msg, void *ud) {
    TuiState *ts = (TuiState *)ud;
    add_item(ts, ITEM_ERROR, msg ? msg : "unknown error");
    render_frame(ts);
}

static void ev_compact(const char *summary, size_t dropped, size_t kept, bool is_auto, void *ud) {
    (void)summary;
    TuiState *ts = (TuiState *)ud;
    char msg[128];
    snprintf(msg, sizeof(msg), "[%s %zu messages, kept %zu recent]",
        is_auto ? "Auto-compacted" : "Compacted", dropped, kept);
    add_item(ts, ITEM_NOTICE, msg);
    set_toast(ts, is_auto ? "Auto-compacted context" : "Compacted context");
    render_frame(ts);
}

/* ---------- Extension Host Overrides for Fullscreen Mode ---------- */
static void tui_ext_notify(const char *level, const char *msg, void *host_ctx) {
    (void)host_ctx;
    if (!g_tui || !msg) return;
    if (level && strcmp(level, "error") == 0) add_item(g_tui, ITEM_ERROR, msg);
    else set_toast(g_tui, msg);
    render_frame(g_tui);
}

static bool tui_ext_confirm(const char *title, const char *question, void *host_ctx) {
    (void)host_ctx;
    if (!g_tui) return false;
    TuiState *ts = g_tui;
    ts->modal = MODAL_CONFIRM;
    ts->confirm_title = title;
    ts->confirm_question = question;
    ts->confirm_done = false;
    ts->confirm_answer = false;
    render_frame(ts);
    while (!ts->confirm_done) {
        KeyEvent ev = poll_key(50);
        if (ev.kind == KEY_CHAR && (ev.ch == 'y' || ev.ch == 'Y')) {
            ts->confirm_answer = true;
            ts->confirm_done = true;
        } else if ((ev.kind == KEY_CHAR && (ev.ch == 'n' || ev.ch == 'N')) || ev.kind == KEY_ESC || ev.kind == KEY_CTRL_C) {
            ts->confirm_answer = false;
            ts->confirm_done = true;
        }
    }
    ts->modal = MODAL_NONE;
    render_frame(ts);
    return ts->confirm_answer;
}

/* ---------- Open Modals ---------- */
static void open_model_modal(TuiState *ts) {
    ts->modal = MODAL_MODEL;
    sb_reset(&ts->modal_query);
    ts->modal_sel = 0;
    ts->modal_scroll = 0;
    ts->modal_only_authed = false;
    /* Pre-select active model */
    size_t n = 0;
    const PiModelInfo **list = collect_filtered_models(ts, &n, NULL);
    for (size_t i = 0; i < n; i++) {
        if (ts->ag->model && strcmp(list[i]->provider, ts->ag->model->provider) == 0 && strcmp(list[i]->id, ts->ag->model->id) == 0) {
            ts->modal_sel = (int)i;
            break;
        }
    }
    free(list);
}

static void open_resume_modal(TuiState *ts) {
    clear_resume_items(ts);
    size_t cnt = 0;
    char **list = pi_session_list(ts->ag->cwd, &cnt);
    for (size_t i = 0; i < cnt && ts->resume_count < 128; i++) {
        PiSessionMeta meta;
        if (pi_session_read_meta(list[i], &meta)) {
            ts->resume_items[ts->resume_count++] = meta;
        } else {
            pi_session_free_meta(&meta);
        }
    }
    pi_session_free_list(list, cnt);
    if (ts->resume_count > 1) {
        qsort(ts->resume_items, ts->resume_count, sizeof(PiSessionMeta), cmp_resume_meta_desc);
    }
    sb_reset(&ts->modal_query);
    ts->modal = MODAL_RESUME;
    ts->modal_sel = 0;
    ts->modal_scroll = 0;
}

static void open_login_key_modal(TuiState *ts, const char *provider) {
    snprintf(ts->modal_provider, sizeof(ts->modal_provider), "%s", provider ? provider : "openai");
    sb_reset(&ts->modal_query);
    ts->modal = MODAL_LOGIN_KEY;
}

static void oauth_cb_status(const char *msg, void *ud) {
    TuiState *ts = (TuiState *)ud;
    snprintf(ts->oauth_status, sizeof(ts->oauth_status), "%s", msg ? msg : "");
    render_frame(ts);
}

static void oauth_cb_url(const char *url, const char *user_code, void *ud) {
    TuiState *ts = (TuiState *)ud;
    snprintf(ts->oauth_url, sizeof(ts->oauth_url), "%s", url ? url : "");
    snprintf(ts->oauth_code, sizeof(ts->oauth_code), "%s", user_code ? user_code : "");
    render_frame(ts);
}

static bool oauth_cb_tick(void *ud) {
    TuiState *ts = (TuiState *)ud;
    int64_t now = pi_now_ms();
    if (now - ts->last_tick_ms >= 90) {
        ts->last_tick_ms = now;
        ts->spinner_frame = (ts->spinner_frame + 1) % 10;
        render_frame(ts);
    }
    KeyEvent ev = poll_key(0);
    if (ev.kind == KEY_ESC || ev.kind == KEY_CTRL_C) {
        ts->oauth_cancelled = true;
        return false;
    }
    return true;
}

static bool oauth_cb_manual(const char *prompt, char *out_buf, size_t cap, void *ud) {
    TuiState *ts = (TuiState *)ud;
    snprintf(ts->oauth_status, sizeof(ts->oauth_status), "%s", prompt ? prompt : "Paste code:");
    sb_reset(&ts->modal_query);
    ts->modal = MODAL_LOGIN_KEY;
    render_frame(ts);
    for (;;) {
        KeyEvent ev = poll_key(50);
        if (ev.kind == KEY_ESC || ev.kind == KEY_CTRL_C) return false;
        if (ev.kind == KEY_BACKSPACE && ts->modal_query.len > 0) {
            ts->modal_query.data[--ts->modal_query.len] = '\0';
            render_frame(ts);
        } else if (ev.kind == KEY_CHAR) {
            sb_putc(&ts->modal_query, (char)ev.ch);
            render_frame(ts);
        } else if (ev.kind == KEY_ENTER) {
            snprintf(out_buf, cap, "%s", ts->modal_query.data ? ts->modal_query.data : "");
            sb_reset(&ts->modal_query);
            ts->modal = MODAL_OAUTH_FLOW;
            render_frame(ts);
            return out_buf[0] != '\0';
        }
    }
}

static void run_acp_login_from_tui(TuiState *ts, const char *provider) {
    const char *prov = provider;
    if (strcmp(prov, "antigravity") == 0 || strcmp(prov, "agy") == 0) prov = "agy-acp";
    else if (strcmp(prov, "gemini-cli") == 0) prov = "gemini-acp";
    else if (strcmp(prov, "vertex") == 0) prov = "google-vertex";

    ts->modal = MODAL_NONE;
    bool is_vertex = (strcmp(prov, "google-vertex") == 0);
    if (is_vertex) {
        if (!pi_vertex_gcloud_available()) {
            set_toast(ts, "gcloud CLI not found — install Google Cloud SDK first");
            return;
        }
    } else if (!pi_acp_cli_available(prov, NULL, 0)) {
        set_toast(ts, "Official CLI not installed — install 'agy' or 'gemini' first");
        return;
    }

    pi_screen_leave(&ts->sc);
    fflush(stdout);
    int rc = is_vertex ? pi_vertex_run_login() : pi_acp_run_login(prov);
    if ((rc != 0 || strcmp(prov, "gemini-acp") == 0) && isatty(STDIN_FILENO)) {
        printf("\nPress Enter to return to pi-c...");
        fflush(stdout);
        char tmp[64];
        (void)fgets(tmp, sizeof(tmp), stdin);
    }
    if (!is_vertex) pi_acp_close(&ts->ag->acp);
    (void)pi_screen_enter(&ts->sc);
    pi_screen_refresh_size(&ts->sc);

    if (is_vertex && rc == 0) {
        set_toast(ts, "Signed in to Google Vertex AI (gcloud ADC)");
    } else if (strcmp(prov, "gemini-acp") == 0) {
        set_toast(ts, "Official Gemini CLI instructions shown");
    } else if (rc == 0) {
        set_toast(ts, "Signed in via official Antigravity CLI (agy)");
    } else {
        char msg[96];
        snprintf(msg, sizeof(msg), "CLI login exited with code %d", rc);
        set_toast(ts, msg);
    }
}

static void start_oauth_login_modal(TuiState *ts, const char *provider) {
    snprintf(ts->modal_provider, sizeof(ts->modal_provider), "%s", provider);
    ts->oauth_status[0] = '\0';
    ts->oauth_url[0] = '\0';
    ts->oauth_code[0] = '\0';
    ts->oauth_cancelled = false;
    ts->modal = MODAL_OAUTH_FLOW;
    render_frame(ts);

    PiOAuthCallbacks cbs = {
        .on_status = oauth_cb_status,
        .on_url = oauth_cb_url,
        .on_poll_tick = oauth_cb_tick,
        .on_manual_input = oauth_cb_manual,
        .userdata = ts
    };
    StrBuf err; sb_init(&err);
    bool ok = pi_oauth_login(provider, &cbs, &err);
    ts->modal = MODAL_NONE;
    if (ok) {
        if (ts->ag->model && strcmp(ts->ag->model->provider, provider) == 0) {
            free(ts->ag->api_key);
            ts->ag->api_key = pi_get_api_key(provider, NULL);
        }
        char msg[128];
        snprintf(msg, sizeof(msg), "Connected %s (OAuth)", provider);
        set_toast(ts, msg);
    } else if (!ts->oauth_cancelled) {
        add_item(ts, ITEM_ERROR, err.data && err.data[0] ? err.data : "OAuth login failed");
    } else {
        set_toast(ts, "Login cancelled");
    }
    sb_free(&err);
}

static void cycle_thinking(TuiState *ts) {
    int next = ((int)ts->ag->thinking + 1) % 6;
    ts->ag->thinking = (PiThinkingLevel)next;
    save_active_model_settings(ts);
    char msg[64];
    snprintf(msg, sizeof(msg), "Thinking: %s", pi_thinking_name(ts->ag->thinking));
    set_toast(ts, msg);
}

static bool model_matches_cycle_filter(const PiAgent *ag, const PiModelInfo *m) {
    if (!ag || ag->model_cycle_pattern_count == 0) return true;
    char combo[320];
    snprintf(combo, sizeof(combo), "%s/%s", m->provider, m->id);
    for (size_t i = 0; i < ag->model_cycle_pattern_count; i++) {
        const char *pat = ag->model_cycle_patterns[i];
        if (pi_glob_match(pat, combo) || pi_glob_match(pat, m->id) ||
            pi_icontains(combo, pat)) {
            return true;
        }
    }
    return false;
}

static void cycle_model(TuiState *ts) {
    size_t total = 0;
    const PiModelInfo *all = pi_provider_list_all(&total);
    if (total == 0) return;
    int cur = -1;
    bool any_auth = false;
    bool any_pat = (ts->ag->model_cycle_pattern_count > 0);
    for (size_t i = 0; i < total; i++) {
        if (pi_model_has_auth(&all[i], NULL)) any_auth = true;
        if (ts->ag->model && strcmp(all[i].provider, ts->ag->model->provider) == 0 && strcmp(all[i].id, ts->ag->model->id) == 0) {
            cur = (int)i;
        }
    }
    for (size_t step = 1; step <= total; step++) {
        size_t idx = (size_t)((cur + (int)step) % (int)total);
        if (any_pat && !model_matches_cycle_filter(ts->ag, &all[idx])) continue;
        if (!any_auth || pi_model_has_auth(&all[idx], NULL)) {
            char err[128];
            if (pi_agent_set_model(ts->ag, all[idx].provider, all[idx].id, NULL, err, sizeof(err))) {
                save_active_model_settings(ts);
                char msg[128];
                snprintf(msg, sizeof(msg), "Model: %s/%s", all[idx].provider, all[idx].id);
                set_toast(ts, msg);
            }
            break;
        }
    }
}

/* ---------- Modal Key Handling ---------- */
static void handle_modal_key(TuiState *ts, KeyEvent ev) {
    if (ev.kind == KEY_ESC) {
        ts->modal = MODAL_NONE;
        return;
    }

    if (ts->modal == MODAL_MODEL) {
        size_t n = 0;
        const PiModelInfo **list = collect_filtered_models(ts, &n, NULL);
        if (ev.kind == KEY_UP && ts->modal_sel > 0) ts->modal_sel--;
        else if (ev.kind == KEY_DOWN && ts->modal_sel + 1 < (int)n) ts->modal_sel++;
        else if (ev.kind == KEY_PGUP) { ts->modal_sel -= 10; if (ts->modal_sel < 0) ts->modal_sel = 0; }
        else if (ev.kind == KEY_PGDN) { ts->modal_sel += 10; if (ts->modal_sel >= (int)n) ts->modal_sel = n > 0 ? (int)n - 1 : 0; }
        else if (ev.kind == KEY_HOME) { ts->modal_sel = 0; ts->modal_scroll = 0; }
        else if (ev.kind == KEY_END) { ts->modal_sel = n > 0 ? (int)n - 1 : 0; }
        else if (ev.kind == KEY_CTRL_A) {
            ts->modal_only_authed = !ts->modal_only_authed;
            ts->modal_sel = 0;
            ts->modal_scroll = 0;
        } else if (ev.kind == KEY_BACKSPACE && ts->modal_query.len > 0) {
            ts->modal_query.data[--ts->modal_query.len] = '\0';
            ts->modal_sel = 0;
            ts->modal_scroll = 0;
        } else if (ev.kind == KEY_CHAR) {
            sb_putc(&ts->modal_query, (char)ev.ch);
            ts->modal_sel = 0;
            ts->modal_scroll = 0;
        } else if ((ev.kind == KEY_ENTER || ev.kind == KEY_CTRL_S) && n > 0) {
            const PiModelInfo *pick = list[ts->modal_sel];
            char err[128];
            if (pi_agent_set_model(ts->ag, pick->provider, pick->id, NULL, err, sizeof(err))) {
                save_active_model_settings(ts);
                if (ev.kind == KEY_CTRL_S) {
                    set_toast(ts, "Saved default model");
                } else {
                    char msg[128];
                    snprintf(msg, sizeof(msg), "Switched to %s/%s (saved)", pick->provider, pick->id);
                    set_toast(ts, msg);
                }
                if (!pi_model_has_auth(pick, NULL)) {
                    if (pick->wire == PI_WIRE_ACP) {
                        set_toast(ts, "Install official CLI ('agy' or 'gemini') to use ACP");
                    } else if (pi_oauth_supports_provider(pick->provider)) {
                        ts->modal = MODAL_LOGIN_METHOD;
                        ts->modal_sel = 0;
                    } else {
                        open_login_key_modal(ts, pick->provider);
                    }
                    free(list);
                    return;
                }
            }
            ts->modal = MODAL_NONE;
        }
        free(list);
    } else if (ts->modal == MODAL_LOGIN_METHOD) {
        if (ev.kind == KEY_UP && ts->modal_sel > 0) ts->modal_sel--;
        else if (ev.kind == KEY_DOWN && ts->modal_sel < 1) ts->modal_sel++;
        else if (ev.kind == KEY_ENTER) {
            if (ts->modal_sel == 0) {
                ts->modal = MODAL_LOGIN_OAUTH;
                ts->modal_sel = 0;
            } else {
                ts->modal = MODAL_LOGIN_PROVIDER;
                ts->modal_sel = 0;
                ts->modal_scroll = 0;
            }
        }
    } else if (ts->modal == MODAL_LOGIN_OAUTH) {
        size_t oc = 0;
        const PiOAuthProviderInfo *ops = pi_oauth_providers(&oc);
        int total = (int)oc + 3;
        if (ev.kind == KEY_UP && ts->modal_sel > 0) ts->modal_sel--;
        else if (ev.kind == KEY_DOWN && ts->modal_sel + 1 < total) ts->modal_sel++;
        else if (ev.kind == KEY_ENTER && ts->modal_sel >= 0 && ts->modal_sel < total) {
            if ((size_t)ts->modal_sel < oc) {
                start_oauth_login_modal(ts, ops[ts->modal_sel].id);
            } else {
                int j = ts->modal_sel - (int)oc;
                const char *cli_prov = (j == 0) ? "agy-acp" : ((j == 1) ? "gemini-acp" : "google-vertex");
                run_acp_login_from_tui(ts, cli_prov);
            }
        }
    } else if (ts->modal == MODAL_LOGIN_PROVIDER || ts->modal == MODAL_LOGOUT) {
        size_t pcount = 0;
        const char *const *provs = pi_provider_names(&pcount);
        if (ev.kind == KEY_UP && ts->modal_sel > 0) ts->modal_sel--;
        else if (ev.kind == KEY_DOWN && ts->modal_sel + 1 < (int)pcount) ts->modal_sel++;
        else if (ev.kind == KEY_ENTER && ts->modal_sel >= 0 && (size_t)ts->modal_sel < pcount) {
            const char *p = provs[ts->modal_sel];
            if (ts->modal == MODAL_LOGOUT) {
                pi_auth_remove_key(p);
                char msg[96];
                snprintf(msg, sizeof(msg), "Removed stored key for %s", p);
                set_toast(ts, msg);
                ts->modal = MODAL_NONE;
            } else if (pi_acp_is_provider(p)) {
                run_acp_login_from_tui(ts, p);
            } else {
                open_login_key_modal(ts, p);
            }
        }
    } else if (ts->modal == MODAL_LOGIN_KEY) {
        if (ev.kind == KEY_BACKSPACE && ts->modal_query.len > 0) {
            ts->modal_query.data[--ts->modal_query.len] = '\0';
        } else if (ev.kind == KEY_CHAR) {
            sb_putc(&ts->modal_query, (char)ev.ch);
        } else if (ev.kind == KEY_ENTER) {
            if (ts->modal_query.len > 0) {
                if (pi_auth_set_key(ts->modal_provider, ts->modal_query.data)) {
                    /* Reload key if active model matches provider */
                    if (ts->ag->model && strcmp(ts->ag->model->provider, ts->modal_provider) == 0) {
                        free(ts->ag->api_key);
                        ts->ag->api_key = pi_get_api_key(ts->modal_provider, NULL);
                    }
                    char msg[96];
                    snprintf(msg, sizeof(msg), "Saved API key for %s", ts->modal_provider);
                    set_toast(ts, msg);
                } else {
                    add_item(ts, ITEM_ERROR, "Failed to save ~/.pi/agent/auth.json");
                }
            }
            sb_reset(&ts->modal_query);
            ts->modal = MODAL_NONE;
        }
    } else if (ts->modal == MODAL_THINKING) {
        if (ev.kind == KEY_UP && ts->modal_sel > 0) ts->modal_sel--;
        else if (ev.kind == KEY_DOWN && ts->modal_sel < 5) ts->modal_sel++;
        else if (ev.kind == KEY_ENTER || ev.kind == KEY_CTRL_S) {
            ts->ag->thinking = (PiThinkingLevel)ts->modal_sel;
            save_active_model_settings(ts);
            char msg[64];
            snprintf(msg, sizeof(msg), "Thinking: %s (saved)", pi_thinking_name(ts->ag->thinking));
            set_toast(ts, msg);
            ts->modal = MODAL_NONE;
        }
    } else if (ts->modal == MODAL_TREE) {
        if (ev.kind == KEY_UP && ts->modal_sel > 0) ts->modal_sel--;
        else if (ev.kind == KEY_DOWN && ts->modal_sel + 1 < (int)ts->ag->session.msg_count) ts->modal_sel++;
        else if (ev.kind == KEY_ENTER && ts->ag->session.msg_count > 0) {
            size_t keep = (size_t)(ts->modal_sel + 1);
            char detail[32];
            snprintf(detail, sizeof(detail), "%zu", keep);
            if (pi_js_ext_fire_session_before(&ts->ag->js_ext, "session_before_tree", detail)) {
                pi_session_rewind(&ts->ag->session, keep);
                pi_js_ext_fire_session_event(&ts->ag->js_ext, "session_tree", detail);
                populate_items_from_session(ts);
                char msg[64];
                snprintf(msg, sizeof(msg), "Branched at message #%zu", keep);
                set_toast(ts, msg);
            } else {
                set_toast(ts, "Tree navigation cancelled by extension");
            }
            ts->modal = MODAL_NONE;
        }
    } else if (ts->modal == MODAL_RESUME) {
        size_t idxs[128];
        size_t fn = collect_filtered_resumes(ts, idxs, 128);
        if (ev.kind == KEY_UP && ts->modal_sel > 0) ts->modal_sel--;
        else if (ev.kind == KEY_DOWN && ts->modal_sel + 1 < (int)fn) ts->modal_sel++;
        else if (ev.kind == KEY_PGUP) { ts->modal_sel -= 8; if (ts->modal_sel < 0) ts->modal_sel = 0; }
        else if (ev.kind == KEY_PGDN) { ts->modal_sel += 8; if (ts->modal_sel >= (int)fn) ts->modal_sel = fn > 0 ? (int)fn - 1 : 0; }
        else if (ev.kind == KEY_HOME) { ts->modal_sel = 0; ts->modal_scroll = 0; }
        else if (ev.kind == KEY_END) { ts->modal_sel = fn > 0 ? (int)fn - 1 : 0; }
        else if (ev.kind == KEY_BACKSPACE && ts->modal_query.len > 0) {
            ts->modal_query.data[--ts->modal_query.len] = '\0';
            ts->modal_sel = 0;
            ts->modal_scroll = 0;
        } else if (ev.kind == KEY_CHAR) {
            sb_putc(&ts->modal_query, (char)ev.ch);
            ts->modal_sel = 0;
            ts->modal_scroll = 0;
        } else if (ev.kind == KEY_ENTER && fn > 0 && ts->modal_sel >= 0 && (size_t)ts->modal_sel < fn) {
            const PiSessionMeta *pick = &ts->resume_items[idxs[ts->modal_sel]];
            if (pi_session_load(&ts->ag->session, pick->path)) {
                StrBuf wwarn; sb_init(&wwarn);
                (void)pi_agent_apply_session_workspace(ts->ag, &wwarn);
                ts->ag->last_turn_ctx_tokens = (int64_t)pi_agent_estimate_tokens(ts->ag);
                populate_items_from_session(ts);
                if (wwarn.len > 0) add_item(ts, ITEM_ERROR, wwarn.data);
                sb_free(&wwarn);
                char msg[128];
                snprintf(msg, sizeof(msg), "Resumed: %s", (pick->name && pick->name[0]) ? pick->name : "session");
                set_toast(ts, msg);
            }
            ts->modal = MODAL_NONE;
        }
    } else if (ts->modal == MODAL_SETTINGS) {
        if (ev.kind == KEY_UP && ts->modal_sel > 0) ts->modal_sel--;
        else if (ev.kind == KEY_DOWN && ts->modal_sel < 2) ts->modal_sel++;
        else if (ev.kind == KEY_ENTER || (ev.kind == KEY_CHAR && ev.ch == ' ')) {
            if (ts->modal_sel == 0) {
                ts->settings.expand_tools = !ts->settings.expand_tools;
                pi_settings_save(&ts->settings);
            } else if (ts->modal_sel == 1) {
                ts->settings.show_thinking = !ts->settings.show_thinking;
                pi_settings_save(&ts->settings);
            } else if (ts->modal_sel == 2) {
                snprintf(ts->settings.default_provider, sizeof(ts->settings.default_provider), "%s", ts->ag->model->provider);
                snprintf(ts->settings.default_model, sizeof(ts->settings.default_model), "%s", ts->ag->model->id);
                snprintf(ts->settings.default_thinking, sizeof(ts->settings.default_thinking), "%s", pi_thinking_name(ts->ag->thinking));
                pi_settings_save(&ts->settings);
                set_toast(ts, "Saved default model");
            }
        }
    } else if (ts->modal == MODAL_HOTKEYS) {
        if (ev.kind == KEY_ENTER || (ev.kind == KEY_CHAR && ev.ch == 'q')) {
            ts->modal = MODAL_NONE;
        }
    }
}

/* ---------- Execute Prompt Turn / Slash Command ---------- */
static void run_prompt_turn(TuiState *ts, const char *prompt) {
    if (!prompt || !prompt[0]) return;
    char *expanded = pi_context_expand_at_files(ts->ag->cwd, prompt, NULL, 0);
    add_item(ts, ITEM_USER, prompt);
    if (!ts->scroll.pinned) {
        pi_scroll_reset(&ts->scroll);
    }
    ts->busy = true;
    ts->busy_start_ms = pi_now_ms();
    ts->turn_start_ms = ts->busy_start_ms;
    ts->phase_start_ms = ts->busy_start_ms;
    ts->active_turn = 1;
    ts->first_token_ms = 0;
    ts->last_render_ms = ts->busy_start_ms;
    ts->busy_phase = "Connecting";
    ts->active_think_idx = -1;
    ts->active_asst_idx = -1;
    render_frame(ts);

    PiAgentEvents evs = {
        .on_turn_start = ev_turn_start,
        .on_text_delta = ev_text_delta,
        .on_thinking_delta = ev_thinking_delta,
        .on_tool_start = ev_tool_start,
        .on_tool_end = ev_tool_end,
        .on_turn_end = ev_turn_end,
        .on_error = ev_error,
        .on_subagent_progress = ev_subagent_progress,
        .on_compact = ev_compact,
        .userdata = ts
    };
    StrBuf err; sb_init(&err);
    pi_agent_prompt(ts->ag, expanded, &evs, NULL, &err);
    sb_free(&err);
    free(expanded);
    ts->busy = false;
    ts->last_total_ms = pi_now_ms() - ts->turn_start_ms;
    ts->last_ttft_ms = (ts->first_token_ms > 0) ? (ts->first_token_ms - ts->turn_start_ms) : 0;
    if (ts->last_ttft_ms > 0) {
        char tmsg[96];
        snprintf(tmsg, sizeof(tmsg), "ttft %.2fs · total %.2fs",
            (double)ts->last_ttft_ms / 1000.0, (double)ts->last_total_ms / 1000.0);
        set_toast(ts, tmsg);
    }
    ts->active_think_idx = -1;
    ts->active_asst_idx = -1;
    render_frame(ts);
    tui_maybe_start_title_digest(ts);
}

static void run_slash_command(TuiState *ts, const char *line) {
    char *copy = pi_strdup(line + 1);
    char *sp = strchr(copy, ' ');
    char *args = "";
    if (sp) { *sp = '\0'; args = pi_trim_inplace(sp + 1); }

    if (strcmp(copy, "quit") == 0 || strcmp(copy, "exit") == 0) {
        ts->quit = true;
    } else if (strcmp(copy, "model") == 0) {
        if (!args[0]) open_model_modal(ts);
        else {
            char err[256];
            if (pi_agent_set_model(ts->ag, NULL, args, NULL, err, sizeof(err))) {
                save_active_model_settings(ts);
                char msg[128];
                snprintf(msg, sizeof(msg), "Switched to %s/%s (saved)", ts->ag->model->provider, ts->ag->model->id);
                set_toast(ts, msg);
            } else {
                add_item(ts, ITEM_ERROR, err);
            }
        }
    } else if (strcmp(copy, "thinking") == 0) {
        if (!args[0]) {
            ts->modal = MODAL_THINKING;
            ts->modal_sel = (int)ts->ag->thinking;
        } else {
            PiThinkingLevel tl;
            if (pi_parse_thinking(args, &tl)) {
                ts->ag->thinking = tl;
                save_active_model_settings(ts);
                char msg[64];
                snprintf(msg, sizeof(msg), "Thinking: %s (saved)", pi_thinking_name(tl));
                set_toast(ts, msg);
            } else {
                add_item(ts, ITEM_ERROR, "Valid thinking levels: off, minimal, low, medium, high, xhigh");
            }
        }
    } else if (strcmp(copy, "tree") == 0 || strcmp(copy, "rewind") == 0) {
        ts->modal = MODAL_TREE;
        ts->modal_sel = ts->ag->session.msg_count > 0 ? (int)ts->ag->session.msg_count - 1 : 0;
        ts->modal_scroll = ts->modal_sel > 9 ? ts->modal_sel - 9 : 0;
    } else if (strcmp(copy, "fork") == 0) {
        char ferr[128];
        if (pi_session_fork(&ts->ag->session, ts->ag->model ? ts->ag->model->id : "", ferr, sizeof(ferr))) {
            char msg[128];
            snprintf(msg, sizeof(msg), "Forked session -> %s", ts->ag->session.session_id ? ts->ag->session.session_id : "new");
            set_toast(ts, msg);
        } else {
            add_item(ts, ITEM_ERROR, ferr);
        }
    } else if (strcmp(copy, "name") == 0) {
        if (strcmp(args, "auto") == 0) {
            char *dt = pi_agent_digest_session_title(ts->ag);
            if (dt && dt[0]) {
                ts->ag->session.name_is_manual = false;
                (void)pi_session_set_auto_name(&ts->ag->session, dt);
                char msg[128];
                snprintf(msg, sizeof(msg), "Digested title: %s", dt);
                set_toast(ts, msg);
            } else {
                add_item(ts, ITEM_NOTICE, "Not enough conversation yet to digest a title.");
            }
            free(dt);
        } else if (args[0]) {
            pi_session_set_name(&ts->ag->session, args);
            char msg[128];
            snprintf(msg, sizeof(msg), "Session named: %s", args);
            set_toast(ts, msg);
        } else {
            char msg[128];
            snprintf(msg, sizeof(msg), "Session name: %s", ts->ag->session.name ? ts->ag->session.name : "(unnamed)");
            add_item(ts, ITEM_NOTICE, msg);
        }
    } else if (strcmp(copy, "cwd") == 0) {
        if (!args[0]) {
            char msg[1024];
            snprintf(msg, sizeof(msg), "Current working directory: %s", ts->ag->cwd ? ts->ag->cwd : ".");
            add_item(ts, ITEM_NOTICE, msg);
        } else {
            char *target = NULL;
            if (args[0] == '~' && (args[1] == '/' || args[1] == '\0')) {
                char *home = pi_home_dir();
                if (home) {
                    target = (args[1] == '/') ? pi_path_join(home, args + 2) : pi_strdup(home);
                    free(home);
                }
            } else {
                target = pi_path_resolve(ts->ag->cwd, args);
            }
            char cerr[256] = {0};
            if (target && pi_agent_set_cwd(ts->ag, target, cerr, sizeof(cerr))) {
                char msg[1024];
                snprintf(msg, sizeof(msg), "Working dir: %s", ts->ag->cwd);
                set_toast(ts, msg);
            } else {
                add_item(ts, ITEM_ERROR, cerr[0] ? cerr : "Could not change working directory.");
            }
            free(target);
        }
    } else if (strcmp(copy, "metrics") == 0) {
        if (strncmp(args, "export ", 7) == 0 && args[7]) {
            const char *outp = pi_trim_inplace(args + 7);
            if (pi_agent_export_metrics(ts->ag, outp)) {
                char msg[512];
                snprintf(msg, sizeof(msg), "Exported metrics to %s", outp);
                set_toast(ts, msg);
            } else {
                add_item(ts, ITEM_ERROR, "Failed to export metrics.");
            }
        } else {
            char *mj = pi_agent_metrics_json(ts->ag);
            add_item(ts, ITEM_NOTICE, mj ? mj : "{}");
            free(mj);
        }
    } else if (strcmp(copy, "capabilities") == 0) {
        char *cj = pi_agent_capabilities_json(ts->ag);
        add_item(ts, ITEM_NOTICE, cj ? cj : "{}");
        free(cj);
    } else if (strcmp(copy, "worktree") == 0) {
        if (!args[0]) {
            char msg[192];
            snprintf(msg, sizeof(msg), "Worktree policy: %s (options: auto, ask, sticky) · effective: %s",
                ts->ag->worktree_policy[0] ? ts->ag->worktree_policy : "ask",
                pi_agent_effective_cwd(ts->ag));
            add_item(ts, ITEM_NOTICE, msg);
        } else if (pi_agent_set_worktree_policy(ts->ag, args)) {
            char msg[96];
            snprintf(msg, sizeof(msg), "Worktree policy: %s", ts->ag->worktree_policy);
            set_toast(ts, msg);
        } else {
            add_item(ts, ITEM_ERROR, "Usage: /worktree [auto|ask|sticky]");
        }
    } else if (strcmp(copy, "max-turns") == 0) {
        if (!args[0]) {
            char msg[96];
            if (ts->ag->max_turns <= 0) snprintf(msg, sizeof(msg), "Turn limit: unlimited (matches upstream pi)");
            else snprintf(msg, sizeof(msg), "Turn limit: %d", ts->ag->max_turns);
            add_item(ts, ITEM_NOTICE, msg);
        } else if (pi_strcasecmp(args, "unlimited") == 0 || pi_strcasecmp(args, "off") == 0 || strcmp(args, "0") == 0) {
            ts->ag->max_turns = 0;
            set_toast(ts, "Turn limit: unlimited");
        } else {
            int n = atoi(args);
            if (n >= 1 && n <= 500) {
                ts->ag->max_turns = n;
                char msg[64];
                snprintf(msg, sizeof(msg), "Turn limit: %d", n);
                set_toast(ts, msg);
            } else {
                add_item(ts, ITEM_ERROR, "Usage: /max-turns <1..500|0|unlimited>");
            }
        }
    } else if (strcmp(copy, "offload") == 0) {
        if (!args[0]) {
            char msg[96];
            snprintf(msg, sizeof(msg), "Heavy command offload: %s (options: noosfera, none)",
                ts->ag->offload_mode[0] ? ts->ag->offload_mode : "none");
            add_item(ts, ITEM_NOTICE, msg);
        } else if (pi_strcasecmp(args, "noosfera") == 0) {
            snprintf(ts->ag->offload_mode, sizeof(ts->ag->offload_mode), "noosfera");
            snprintf(ts->settings.offload, sizeof(ts->settings.offload), "noosfera");
            pi_settings_save(&ts->settings);
            set_toast(ts, "Offload: noosfera (saved)");
        } else if (pi_strcasecmp(args, "none") == 0 || pi_strcasecmp(args, "off") == 0) {
            ts->ag->offload_mode[0] = '\0';
            snprintf(ts->settings.offload, sizeof(ts->settings.offload), "none");
            pi_settings_save(&ts->settings);
            set_toast(ts, "Offload: none (saved)");
        } else {
            add_item(ts, ITEM_ERROR, "Usage: /offload <noosfera|none>");
        }
    } else if (strcmp(copy, "mode") == 0) {
        if (!args[0]) {
            char msg[128];
            snprintf(msg, sizeof(msg), "Active mode: %s (available: default, plan, review, fast)", ts->ag->mode_name);
            add_item(ts, ITEM_NOTICE, msg);
        } else if (pi_agent_set_mode(ts->ag, args)) {
            char msg[64];
            snprintf(msg, sizeof(msg), "Mode: %s", ts->ag->mode_name);
            set_toast(ts, msg);
        } else {
            add_item(ts, ITEM_ERROR, "Valid modes: default, plan, review, fast");
        }
    } else if (strcmp(copy, "theme") == 0) {
        if (!args[0]) {
            StrBuf tlist; sb_init(&tlist);
            pi_theme_list_names(ts->ag->cwd, &tlist);
            add_item(ts, ITEM_NOTICE, tlist.data);
            sb_free(&tlist);
        } else {
            PiTheme nt;
            if (pi_theme_resolve(ts->ag->cwd, args, NULL, false, &nt)) {
                pi_theme_set_active(&nt);
                snprintf(ts->settings.theme, sizeof(ts->settings.theme), "%s", nt.name);
                pi_settings_save(&ts->settings);
                char msg[96];
                snprintf(msg, sizeof(msg), "Theme: %s (saved)", nt.name);
                set_toast(ts, msg);
            } else {
                add_item(ts, ITEM_ERROR, "Theme not found. Use /theme to list available themes.");
            }
        }
    } else if (strcmp(copy, "copy") == 0) {
        const char *last = NULL;
        for (int i = (int)ts->item_count - 1; i >= 0; i--) {
            if (ts->items[i].kind == ITEM_ASSISTANT && ts->items[i].text.len > 0) {
                last = ts->items[i].text.data;
                break;
            }
        }
        if (!last) {
            add_item(ts, ITEM_NOTICE, "No assistant reply to copy yet.");
        } else {
            bool ok = tui_copy_to_clipboard(last);
            set_toast(ts, ok ? "Copied last reply to clipboard" : "Copied via OSC 52");
        }
    } else if (strcmp(copy, "templates") == 0) {
        StrBuf tlist; sb_init(&tlist);
        pi_templates_list(&ts->ag->templates, &tlist);
        add_item(ts, ITEM_NOTICE, tlist.data);
        sb_free(&tlist);
    } else if (strcmp(copy, "login") == 0) {
        if (args[0]) {
            if (strcmp(args, "agy-acp") == 0 || strcmp(args, "antigravity") == 0 || strcmp(args, "agy") == 0 ||
                strcmp(args, "gemini-acp") == 0 || strcmp(args, "gemini-cli") == 0 ||
                strcmp(args, "google-vertex") == 0 || strcmp(args, "vertex") == 0) {
                run_acp_login_from_tui(ts, args);
            } else if (pi_oauth_supports_provider(args)) start_oauth_login_modal(ts, args);
            else open_login_key_modal(ts, args);
        } else {
            ts->modal = MODAL_LOGIN_METHOD;
            ts->modal_sel = 0;
        }
    } else if (strcmp(copy, "logout") == 0) {
        ts->modal = MODAL_LOGOUT;
        ts->modal_sel = 0;
    } else if (strcmp(copy, "resume") == 0 || strcmp(copy, "sessions") == 0) {
        open_resume_modal(ts);
    } else if (strcmp(copy, "settings") == 0) {
        ts->modal = MODAL_SETTINGS;
        ts->modal_sel = 0;
    } else if (strcmp(copy, "hotkeys") == 0) {
        ts->modal = MODAL_HOTKEYS;
    } else if (strcmp(copy, "new") == 0 || strcmp(copy, "clear") == 0) {
        pi_session_clear_messages(&ts->ag->session);
        free(ts->ag->session.path);
        ts->ag->session.path = NULL;
        free(ts->ag->session.session_id);
        ts->ag->session.session_id = pi_rand_id();
        memset(&ts->ag->session.total_usage, 0, sizeof(ts->ag->session.total_usage));
        ts->ag->last_turn_ctx_tokens = 0;
        ts->ag->last_turn_tok_per_sec = 0.0;
        ts->ag->last_turn_ttft_ms = 0;
        clear_items(ts);
        set_toast(ts, "Started fresh session");
    } else if (strcmp(copy, "compact") == 0) {
        bool was_busy = ts->busy;
        ts->busy = true;
        ts->busy_start_ms = pi_now_ms();
        ts->busy_phase = "Compacting";
        render_frame(ts);
        StrBuf sum; sb_init(&sum);
        bool ok = pi_agent_compact_ex(ts->ag, args[0] ? args : NULL, &sum);
        ts->busy = was_busy;
        if (sum.len > 0) add_item(ts, ok ? ITEM_NOTICE : ITEM_ERROR, sum.data);
        set_toast(ts, ok ? "Compacted context" : "Compaction cancelled");
        sb_free(&sum);
        render_frame(ts);
    } else if (strcmp(copy, "pin") == 0) {
        if (!args[0]) {
            add_item(ts, ITEM_NOTICE, "Usage: /pin <important context, roadmap path, or rule>");
        } else if (pi_session_add_pin(&ts->ag->session, args)) {
            char msg[96];
            snprintf(msg, sizeof(msg), "Pinned context (%zu active)", ts->ag->session.pin_count);
            set_toast(ts, msg);
        } else {
            add_item(ts, ITEM_ERROR, "Could not add pin (max 16 active pins).");
        }
    } else if (strcmp(copy, "pins") == 0) {
        if (ts->ag->session.pin_count == 0) {
            add_item(ts, ITEM_NOTICE, "No pinned context yet. Use /pin <text> to persist notes across compaction.");
        } else {
            StrBuf pl; sb_init(&pl);
            sb_printf(&pl, "Pinned context (%zu):\n", ts->ag->session.pin_count);
            for (size_t i = 0; i < ts->ag->session.pin_count; i++) {
                sb_printf(&pl, "  %zu. %s\n", i + 1, ts->ag->session.pins[i]);
            }
            add_item(ts, ITEM_NOTICE, pl.data);
            sb_free(&pl);
        }
    } else if (strcmp(copy, "unpin") == 0) {
        if (!args[0]) {
            add_item(ts, ITEM_NOTICE, "Usage: /unpin <number|all>");
        } else if (pi_strcasecmp(args, "all") == 0) {
            pi_session_clear_pins(&ts->ag->session);
            set_toast(ts, "Cleared all pinned context");
        } else {
            int idx = atoi(args);
            if (idx > 0 && pi_session_remove_pin(&ts->ag->session, (size_t)idx)) {
                char msg[64];
                snprintf(msg, sizeof(msg), "Removed pin #%d", idx);
                set_toast(ts, msg);
            } else {
                add_item(ts, ITEM_ERROR, "Pin number not found. Use /pins to view active pins.");
            }
        }
    } else if (strcmp(copy, "steer") == 0) {
        if (!args[0]) {
            add_item(ts, ITEM_NOTICE, "Usage: /steer <message>");
        } else if (ts->busy) {
            if (tui_queue_push(ts->steer_queue, &ts->steer_count, 16, args)) {
                set_toast(ts, "Steer queued (next turn)");
            } else {
                set_toast(ts, "Steer queue full (16 max)");
            }
        } else {
            run_prompt_turn(ts, args);
        }
    } else if (strcmp(copy, "queue") == 0 || strcmp(copy, "followup") == 0) {
        if (!args[0]) {
            add_item(ts, ITEM_NOTICE, "Usage: /queue <message or /command>");
        } else if (ts->busy) {
            if (tui_queue_push(ts->queued_prompts, &ts->queued_count, 16, args)) {
                char qmsg[64];
                snprintf(qmsg, sizeof(qmsg), "Follow-up queued (%zu)", ts->queued_count);
                set_toast(ts, qmsg);
            } else {
                set_toast(ts, "Follow-up queue full (16 max)");
            }
        } else {
            dispatch_tui_input(ts, args);
        }
    } else if (strcmp(copy, "paste") == 0) {
        if (!tui_paste_clipboard_media(ts, false)) {
            add_item(ts, ITEM_NOTICE, "No image or file in clipboard (you can also Ctrl+V, Cmd+V, or drag-drop files/videos).");
        }
    } else if (strcmp(copy, "mcp") == 0) {
        char *st = pi_mcp_format_status(&ts->ag->mcp);
        add_item(ts, ITEM_NOTICE, st);
        free(st);
    } else if (strcmp(copy, "subagents") == 0) {
        char *log = pi_subagent_format_log(&ts->ag->subagent_log);
        add_item(ts, ITEM_NOTICE, log);
        free(log);
    } else if (strcmp(copy, "goal") == 0) {
        if (!args[0] || strcmp(args, "status") == 0) {
            char *st = pi_goal_format_status(&ts->ag->goal);
            add_item(ts, ITEM_NOTICE, st);
            free(st);
        } else if (strcmp(args, "cancel") == 0) {
            pi_goal_cancel(&ts->ag->goal);
            pi_agent_refresh_system(ts->ag);
            set_toast(ts, "Goal cancelled");
        } else if (strcmp(args, "done") == 0) {
            pi_goal_complete(&ts->ag->goal, "Completed via /goal done");
            pi_agent_refresh_system(ts->ag);
            set_toast(ts, "Goal marked done");
        } else if (pi_starts_with(args, "add ")) {
            StrBuf j; sb_init(&j);
            sb_puts(&j, "{\"action\":\"add\",\"text\":");
            json_write_escaped(&j, args + 4);
            sb_putc(&j, '}');
            bool gerr = false;
            char *gr = pi_goal_exec_tool(&ts->ag->goal, "goal_update", j.data, &gerr);
            add_item(ts, gerr ? ITEM_ERROR : ITEM_NOTICE, gr);
            free(gr); sb_free(&j);
            pi_agent_refresh_system(ts->ag);
        } else {
            pi_goal_start(&ts->ag->goal, args);
            pi_agent_refresh_system(ts->ag);
            set_toast(ts, "Goal activated");
        }
    } else if (strcmp(copy, "ext") == 0) {
        StrBuf msg; sb_init(&msg);
        sb_printf(&msg, "Compiled-in extensions (%zu):\n", ts->ag->ext.ext_count);
        for (size_t i = 0; i < ts->ag->ext.ext_count; i++) {
            sb_printf(&msg, "  - %s %s\n", ts->ag->ext.exts[i].name, ts->ag->ext.exts[i].description);
        }
        add_item(ts, ITEM_NOTICE, msg.data);
        sb_free(&msg);
    } else if (strcmp(copy, "help") == 0) {
        StrBuf msg; sb_init(&msg);
        sb_puts(&msg, "Commands:\n");
        for (int i = 0; kBuiltinSlash[i].name; i++) {
            sb_printf(&msg, "  /%-12s %s\n", kBuiltinSlash[i].name, kBuiltinSlash[i].desc);
        }
        for (size_t i = 0; i < ts->ag->ext.command_count; i++) {
            sb_printf(&msg, "  /%-12s %s\n", ts->ag->ext.commands[i].name,
                ts->ag->ext.commands[i].description ? ts->ag->ext.commands[i].description : "");
        }
        for (size_t i = 0; i < ts->ag->js_ext.cmd_count; i++) {
            sb_printf(&msg, "  /%-12s %s\n", ts->ag->js_ext.commands[i].name,
                ts->ag->js_ext.commands[i].description ? ts->ag->js_ext.commands[i].description : "");
        }
        for (size_t i = 0; i < ts->ag->templates.count; i++) {
            sb_printf(&msg, "  /%-12s %s\n", ts->ag->templates.items[i].name,
                ts->ag->templates.items[i].description ? ts->ag->templates.items[i].description : "");
        }
        for (size_t i = 0; i < ts->ag->mcp.prompt_count; i++) {
            sb_printf(&msg, "  /%-12s %s\n", ts->ag->mcp.prompts[i].full_name,
                ts->ag->mcp.prompts[i].description ? ts->ag->mcp.prompts[i].description : "");
        }
        add_item(ts, ITEM_NOTICE, msg.data);
        sb_free(&msg);
    } else if (strcmp(copy, "export") == 0) {
        if (!ts->ag->session.path) {
            add_item(ts, ITEM_NOTICE, "No persistent session file to export yet.");
        } else {
            const char *out = args[0] ? args : "pi-session.html";
            char err[256];
            bool ok = (pi_ends_with(out, ".md") || pi_ends_with(out, ".markdown"))
                ? pi_session_export_md(ts->ag->session.path, out, err, sizeof(err))
                : pi_session_export_html(ts->ag->session.path, out, err, sizeof(err));
            if (ok) {
                char msg[256];
                snprintf(msg, sizeof(msg), "Exported session to %s", out);
                add_item(ts, ITEM_NOTICE, msg);
            } else {
                add_item(ts, ITEM_ERROR, err);
            }
        }
    } else if (strcmp(copy, "rebuild") == 0) {
        PiRebuildOptions ropts = {0};
        ropts.cwd = ts->ag->cwd;
        ropts.target_bin = ts->argv0;
        StrBuf log; sb_init(&log);
        bool ok = pi_rebuild_self(&ropts, &log);
        if (ok && ts->argv0) {
            pi_screen_leave(&ts->sc);
            fputs(log.data ? log.data : "", stdout);
            printf("Restarting into newly compiled binary...\n");
            fflush(stdout);
            sb_free(&log);
            char *new_argv[] = { (char *)ts->argv0, (char *)"--continue", NULL };
            execv(ts->argv0, new_argv);
            perror("execv");
        } else {
            add_item(ts, ITEM_ERROR, log.data ? log.data : "rebuild failed");
            sb_free(&log);
        }
    } else {
        const PiExtCommand *ec = pi_ext_find_command(&ts->ag->ext, copy);
        if (ec) {
            /* Capture extension stdout cleanly into a TUI notice */
            int pfd[2];
            if (pipe(pfd) == 0) {
                int saved = dup(STDOUT_FILENO);
                fflush(stdout);
                dup2(pfd[1], STDOUT_FILENO);
                close(pfd[1]);
                ec->execute(args, ec->userdata);
                fflush(stdout);
                dup2(saved, STDOUT_FILENO);
                close(saved);
                StrBuf out; sb_init(&out);
                char buf[1024];
                ssize_t n;
                while ((n = read(pfd[0], buf, sizeof(buf))) > 0) sb_putn(&out, buf, (size_t)n);
                close(pfd[0]);
                if (out.len > 0) add_item(ts, ITEM_NOTICE, out.data);
                sb_free(&out);
            }
        } else {
            bool js_found = false, js_err = false;
            char *jres = pi_js_ext_run_command(&ts->ag->js_ext, copy, args, &js_found, &js_err);
            if (js_found) {
                if (jres && jres[0]) add_item(ts, js_err ? ITEM_ERROR : ITEM_NOTICE, jres);
                free(jres);
            } else {
                free(jres);
                const PiPromptTemplate *tpl = pi_templates_find(&ts->ag->templates, copy);
                if (tpl) {
                    char *exp = pi_templates_expand(tpl, args);
                    run_prompt_turn(ts, exp);
                    free(exp);
                } else if (pi_mcp_find_prompt(&ts->ag->mcp, copy)) {
                    bool perr = false;
                    char *pres = pi_mcp_get_prompt(&ts->ag->mcp, copy, NULL, &perr);
                    if (perr) add_item(ts, ITEM_ERROR, pres);
                    else run_prompt_turn(ts, pres);
                    free(pres);
                } else {
                    char msg[128];
                    snprintf(msg, sizeof(msg), "Unknown command '/%s'. Type /help for commands.", copy);
                    add_item(ts, ITEM_ERROR, msg);
                }
            }
        }
    }
    free(copy);
}

static void run_bang_bash(TuiState *ts, const char *cmd, bool attach_to_llm) {
    TuiItem *it = add_item(ts, ITEM_TOOL, "");
    if (it) {
        snprintf(it->tool_name, sizeof(it->tool_name), "bash");
        snprintf(it->tool_summary, sizeof(it->tool_summary), "$ %s", cmd);
        it->tool_running = true;
    }
    render_frame(ts);

    StrBuf j; sb_init(&j);
    sb_puts(&j, "{\"command\":");
    json_write_escaped(&j, cmd);
    sb_putc(&j, '}');

    int64_t t0 = pi_now_ms();
    bool err = false;
    char *res = pi_tool_bash(ts->ag->cwd, j.data, &ts->ag->abort_flag, &err);
    int64_t elapsed = pi_now_ms() - t0;
    sb_free(&j);

    if (it) {
        sb_reset(&it->text);
        sb_puts(&it->text, res ? res : "");
        it->tool_running = false;
        it->tool_error = err;
        it->tool_elapsed_ms = elapsed;
    }
    if (attach_to_llm && res) {
        StrBuf mtxt; sb_init(&mtxt);
        sb_printf(&mtxt, "Ran `$ %s`:\n```\n%s\n```", cmd, res);
        PiMessage um;
        pi_msg_init(&um, PI_ROLE_USER);
        pi_msg_add_text(&um, mtxt.data);
        pi_session_append_msg(&ts->ag->session, &um, NULL);
        pi_msg_free(&um);
        sb_free(&mtxt);
    }
    free(res);
}

static void dispatch_tui_input(TuiState *ts, const char *trimmed) {
    if (!trimmed || !trimmed[0]) return;
    StrBuf drop_rw;
    sb_init(&drop_rw);
    bool was_drop = tui_try_rewrite_drop_submit(ts, trimmed, &drop_rw);
    if (was_drop) {
        run_prompt_turn(ts, drop_rw.data);
    } else if (trimmed[0] == '/') run_slash_command(ts, trimmed);
    else if (pi_starts_with(trimmed, "!!")) run_bang_bash(ts, trimmed + 2, false);
    else if (trimmed[0] == '!') run_bang_bash(ts, trimmed + 1, true);
    else run_prompt_turn(ts, trimmed);
    sb_free(&drop_rw);
}

static void dispatch_and_drain(TuiState *ts, const char *trimmed) {
    dispatch_tui_input(ts, trimmed);
    while (!ts->quit && !ts->ag->abort_flag && ts->queued_count > 0) {
        char *next = ts->queued_prompts[0];
        ts->queued_count--;
        if (ts->queued_count > 0) {
            memmove(&ts->queued_prompts[0], &ts->queued_prompts[1], ts->queued_count * sizeof(char *));
        }
        ts->queued_prompts[ts->queued_count] = NULL;
        if (next && next[0]) {
            dispatch_tui_input(ts, next);
        }
        free(next);
    }
    if (ts->ag->abort_flag && (ts->steer_count > 0 || ts->queued_count > 0)) {
        if (ts->editor.len == 0) {
            char *restore = NULL;
            if (ts->steer_count > 0) {
                restore = ts->steer_queue[0];
                ts->steer_count--;
                if (ts->steer_count > 0) {
                    memmove(&ts->steer_queue[0], &ts->steer_queue[1], ts->steer_count * sizeof(char *));
                }
                ts->steer_queue[ts->steer_count] = NULL;
            } else if (ts->queued_count > 0) {
                restore = ts->queued_prompts[0];
                ts->queued_count--;
                if (ts->queued_count > 0) {
                    memmove(&ts->queued_prompts[0], &ts->queued_prompts[1], ts->queued_count * sizeof(char *));
                }
                ts->queued_prompts[ts->queued_count] = NULL;
            }
            if (restore) {
                sb_puts(&ts->editor, restore);
                ts->cursor = ts->editor.len;
                free(restore);
            }
            set_toast(ts, "Interrupted · restored queued draft to editor");
        }
        tui_queue_clear(ts->steer_queue, &ts->steer_count);
        tui_queue_clear(ts->queued_prompts, &ts->queued_count);
    }
}

/* ---------- Main TUI Loop ---------- */
static void hist_push(TuiState *ts, const char *line) {
    if (!line || !line[0]) return;
    if (ts->hist_count > 0 && strcmp(ts->history[ts->hist_count - 1], line) == 0) return;
    if (ts->hist_count >= 200) {
        free(ts->history[0]);
        memmove(&ts->history[0], &ts->history[1], 199 * sizeof(char *));
        ts->hist_count = 199;
    }
    ts->history[ts->hist_count++] = pi_strdup(line);
    ts->hist_idx = ts->hist_count;
}

static void insert_char(TuiState *ts, char c) {
    sb_reserve(&ts->editor, 1);
    if (!ts->editor.data) { sb_putc(&ts->editor, c); ts->cursor = ts->editor.len; return; }
    if (ts->cursor < ts->editor.len) {
        memmove(ts->editor.data + ts->cursor + 1, ts->editor.data + ts->cursor, ts->editor.len - ts->cursor + 1);
        ts->editor.data[ts->cursor] = c;
        ts->editor.len++;
        ts->cursor++;
    } else {
        sb_putc(&ts->editor, c);
        ts->cursor = ts->editor.len;
    }
}

static void apply_autocomplete(TuiState *ts, bool execute_if_slash) {
    if (!ts->ac_active || ts->ac_match_count == 0) return;
    const char *pick = ts->ac_match_buf[ts->ac_sel];
    if (!ts->ac_is_file) {
        sb_reset(&ts->editor);
        sb_puts(&ts->editor, pick);
        ts->cursor = ts->editor.len;
        ts->ac_active = false;
        bool needs_arg = (strcmp(pick, "/steer") == 0 || strcmp(pick, "/queue") == 0 ||
                          strcmp(pick, "/name") == 0 || strcmp(pick, "/goal") == 0 ||
                          strcmp(pick, "/cwd") == 0 || strcmp(pick, "/max-turns") == 0 ||
                          strcmp(pick, "/offload") == 0 ||
                          strcmp(pick, "/pin") == 0 || strcmp(pick, "/unpin") == 0);
        if (execute_if_slash && !needs_arg) {
            char *line = pi_strdup(ts->editor.data);
            sb_reset(&ts->editor);
            ts->cursor = 0;
            if (ts->busy) tui_submit_busy_line(ts, line, false);
            else dispatch_and_drain(ts, line);
            free(line);
        } else {
            insert_char(ts, ' ');
        }
    } else {
        /* Replace @query with @path */
        const char *ed = ts->editor.data ? ts->editor.data : "";
        size_t pos = ts->cursor;
        while (pos > 0 && ed[pos - 1] != ' ' && ed[pos - 1] != '\n' && ed[pos - 1] != '@') pos--;
        StrBuf nb; sb_init(&nb);
        sb_putn(&nb, ed, pos);
        sb_puts(&nb, pick);
        sb_putc(&nb, ' ');
        size_t new_cur = nb.len;
        if (ts->cursor < ts->editor.len) sb_puts(&nb, ed + ts->cursor);
        sb_free(&ts->editor);
        ts->editor = nb;
        ts->cursor = new_cur;
        ts->ac_active = false;
    }
}

int pi_run_tui(PiAgent *ag, const char *initial_prompt, const char *argv0) {
    TuiState ts;
    memset(&ts, 0, sizeof(ts));
    ts.ag = ag;
    ts.argv0 = argv0;
    ts.active_think_idx = -1;
    ts.active_asst_idx = -1;
    ts.title_fd = -1;
    ts.title_pid = -1;
    sb_init(&ts.editor);
    sb_init(&ts.paste_buf);
    sb_init(&ts.title_buf);
    sb_init(&ts.modal_query);
    sb_init(&ts.ctx_summary);
    sb_init(&ts.skill_summary);
    pi_settings_load(&ts.settings);
    pi_keybindings_load(&ts.kb, ag->cwd);

    if (!pi_screen_enter(&ts.sc)) {
        fprintf(stderr, "error: terminal does not support interactive fullscreen TUI\n");
        return 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_winch;
    sigaction(SIGWINCH, &sa, NULL);
    struct sigaction sa_tstp;
    memset(&sa_tstp, 0, sizeof(sa_tstp));
    sa_tstp.sa_handler = on_tstp;
    sigaction(SIGTSTP, &sa_tstp, NULL);
    struct sigaction sa_cont;
    memset(&sa_cont, 0, sizeof(sa_cont));
    sa_cont.sa_handler = on_cont;
    sigaction(SIGCONT, &sa_cont, NULL);

    g_tui = &ts;
    void (*old_notify)(const char *, const char *, void *) = ag->ext.ctx.notify;
    bool (*old_confirm)(const char *, const char *, void *) = ag->ext.ctx.confirm;
    char *(*old_steer)(void *) = ag->drain_steer;
    void *old_steer_ud = ag->steer_userdata;
    ag->ext.ctx.notify = tui_ext_notify;
    ag->ext.ctx.confirm = tui_ext_confirm;
    ag->drain_steer = tui_drain_steer;
    ag->steer_userdata = &ts;
    pi_set_poll_tick(tui_poll_tick, &ts);

    detect_git_branch(&ts);
    collect_startup_info(&ts);
    populate_items_from_session(&ts);

    render_frame(&ts);

    if (initial_prompt && initial_prompt[0]) {
        dispatch_and_drain(&ts, initial_prompt);
    }

    bool dirty = true;
    bool was_fg = true;
    bool toast_was_active = false;
    while (!ts.quit) {
        if (g_suspend_req || g_resumed) {
            tui_handle_suspend_resume(&ts);
            dirty = true;
        }
        bool is_fg = tui_is_foreground_tty();
        if (!is_fg) {
            struct pollfd pf = { .fd = -1, .events = 0, .revents = 0 };
            (void)poll(&pf, 0, 100);
            was_fg = false;
            continue;
        }
        if (!was_fg) {
            was_fg = true;
            dirty = true;
        }
        bool toast_now = (pi_now_ms() < ts.toast_until_ms && ts.toast[0]);
        if (toast_was_active && !toast_now) dirty = true;
        if (tui_poll_title_digest(&ts)) dirty = true;
        if (g_resized || pi_theme_check_reload()) dirty = true;
        if (dirty) {
            update_autocomplete(&ts);
            render_frame(&ts);
            dirty = false;
            toast_was_active = (pi_now_ms() < ts.toast_until_ms && ts.toast[0]);
        }
        KeyEvent ev = poll_key(100);
        if (ev.kind == KEY_NONE) {
            if (g_suspend_req || g_resumed) {
                tui_handle_suspend_resume(&ts);
                dirty = true;
            }
            if (g_resized) dirty = true;
            continue;
        }
        dirty = true;
        if (ev.kind == KEY_CTRL_CHAR && ev.ch == 'z') {
            g_suspend_req = 1;
            tui_handle_suspend_resume(&ts);
            continue;
        }
        if (ev.kind == KEY_CTRL_CHAR && ev.ch == 'v') {
            ts.sel_has = false;
            (void)tui_paste_clipboard_media(&ts, true);
            continue;
        }
        if (tui_handle_mouse_select(&ts, ev)) {
            continue;
        }
        if (ev.kind == KEY_MOUSE_UP) { ts.sel_has = false; pi_scroll_up(&ts.scroll, 3); continue; }
        if (ev.kind == KEY_MOUSE_DOWN) { ts.sel_has = false; pi_scroll_down(&ts.scroll, 3); continue; }
        ts.sel_has = false;

        if (ts.modal != MODAL_NONE) {
            handle_modal_key(&ts, ev);
            continue;
        }

        /* Bracketed paste handling */
        if (ev.kind == KEY_PASTE_START || ev.kind == KEY_PASTE_END || ts.in_paste) {
            tui_handle_editor_key(&ts, ev);
            continue;
        }

        /* Global shortcuts (customizable via keybindings.json) */
        PiAction gact = pi_keybindings_match(&ts.kb, ev.kind, ev.ch);
        if (gact == PI_ACT_MODEL_SELECTOR) { open_model_modal(&ts); continue; }
        if (gact == PI_ACT_CYCLE_MODEL) { cycle_model(&ts); continue; }
        if (gact == PI_ACT_CYCLE_THINKING) { cycle_thinking(&ts); continue; }
        if (gact == PI_ACT_TOGGLE_TOOLS) {
            ts.settings.expand_tools = !ts.settings.expand_tools;
            pi_settings_save(&ts.settings);
            set_toast(&ts, ts.settings.expand_tools ? "Expanded tool outputs" : "Collapsed tool outputs");
            continue;
        }
        if (gact == PI_ACT_TOGGLE_THINKING) {
            ts.settings.show_thinking = !ts.settings.show_thinking;
            pi_settings_save(&ts.settings);
            set_toast(&ts, ts.settings.show_thinking ? "Showing thinking blocks" : "Hidden thinking blocks");
            continue;
        }
        if (gact == PI_ACT_SCROLL_UP) { pi_scroll_up(&ts.scroll, 8); continue; }
        if (gact == PI_ACT_SCROLL_DOWN) {
            pi_scroll_down(&ts.scroll, 8);
            continue;
        }
        if (gact == PI_ACT_OPEN_TREE) {
            ts.modal = MODAL_TREE;
            ts.modal_sel = ts.ag->session.msg_count > 0 ? (int)ts.ag->session.msg_count - 1 : 0;
            ts.modal_scroll = ts.modal_sel > 9 ? ts.modal_sel - 9 : 0;
            continue;
        }
        if (gact == PI_ACT_FORK) {
            char ferr[128];
            if (pi_session_fork(&ts.ag->session, ts.ag->model ? ts.ag->model->id : "", ferr, sizeof(ferr))) {
                char msg[128];
                snprintf(msg, sizeof(msg), "Forked session -> %s", ts.ag->session.session_id ? ts.ag->session.session_id : "new");
                set_toast(&ts, msg);
            } else {
                add_item(&ts, ITEM_ERROR, ferr);
            }
            continue;
        }
        if (ev.kind == KEY_END && ts.editor.len == 0 && ts.scroll.pinned) {
            pi_scroll_reset(&ts.scroll);
            continue;
        }

        /* Autocomplete navigation */
        if (ts.ac_active) {
            if (ev.kind == KEY_UP) {
                ts.ac_sel = (ts.ac_sel > 0) ? ts.ac_sel - 1 : (int)ts.ac_match_count - 1;
                continue;
            }
            if (ev.kind == KEY_DOWN) {
                ts.ac_sel = (ts.ac_sel + 1 < (int)ts.ac_match_count) ? ts.ac_sel + 1 : 0;
                continue;
            }
            if (ev.kind == KEY_TAB) {
                apply_autocomplete(&ts, false);
                continue;
            }
            if (ev.kind == KEY_ENTER) {
                apply_autocomplete(&ts, true);
                continue;
            }
            if (ev.kind == KEY_ESC) {
                ts.ac_active = false;
                continue;
            }
        }

        switch (ev.kind) {
            case KEY_CTRL_D:
                if (ts.editor.len == 0) ts.quit = true;
                else if (ts.cursor < ts.editor.len) {
                    memmove(ts.editor.data + ts.cursor, ts.editor.data + ts.cursor + 1, ts.editor.len - ts.cursor);
                    ts.editor.len--;
                }
                break;
            case KEY_CTRL_C:
                if (ts.editor.len > 0) {
                    sb_reset(&ts.editor);
                    ts.cursor = 0;
                } else {
                    int64_t now = pi_now_ms();
                    if (now - ts.last_ctrl_c_ms < 1500) ts.quit = true;
                    else {
                        ts.last_ctrl_c_ms = now;
                        set_toast(&ts, "Press Ctrl+C again or Ctrl+D to exit");
                    }
                }
                break;
            case KEY_ALT_ENTER:
                insert_char(&ts, '\n');
                break;
            case KEY_ENTER: {
                if (ts.editor.len > 0 && ts.editor.data[ts.editor.len - 1] == '\\') {
                    ts.editor.data[ts.editor.len - 1] = '\n';
                    ts.cursor = ts.editor.len;
                    break;
                }
                char *line = sb_take(&ts.editor);
                ts.cursor = 0;
                char *trimmed = pi_trim_inplace(line);
                if (trimmed[0]) {
                    hist_push(&ts, trimmed);
                    dispatch_and_drain(&ts, trimmed);
                }
                free(line);
                break;
            }
            case KEY_UP:
                if (ts.hist_idx > 0) {
                    ts.hist_idx--;
                    sb_reset(&ts.editor);
                    sb_puts(&ts.editor, ts.history[ts.hist_idx]);
                    ts.cursor = ts.editor.len;
                }
                break;
            case KEY_DOWN:
                if (ts.hist_idx + 1 < ts.hist_count) {
                    ts.hist_idx++;
                    sb_reset(&ts.editor);
                    sb_puts(&ts.editor, ts.history[ts.hist_idx]);
                } else {
                    ts.hist_idx = ts.hist_count;
                    sb_reset(&ts.editor);
                }
                ts.cursor = ts.editor.len;
                break;
            default:
                if (tui_handle_editor_key(&ts, ev) && ev.kind == KEY_CHAR && !ts.in_paste) {
                    int burst = 1;
                    while (burst < 512) {
                        KeyEvent nx = poll_key(0);
                        if (nx.kind == KEY_CHAR) {
                            insert_char(&ts, (char)nx.ch);
                            burst++;
                        } else if (nx.kind == KEY_NONE) {
                            break;
                        } else {
                            g_pushback_ev = nx;
                            break;
                        }
                    }
                    (void)tui_maybe_snap_raw_drop(&ts, burst);
                }
                break;
        }
    }

    pi_set_poll_tick(NULL, NULL);
    signal(SIGTSTP, SIG_DFL);
    signal(SIGCONT, SIG_DFL);
    ag->ext.ctx.notify = old_notify;
    ag->ext.ctx.confirm = old_confirm;
    ag->drain_steer = old_steer;
    ag->steer_userdata = old_steer_ud;
    g_tui = NULL;

    pi_screen_leave(&ts.sc);

    if (ts.title_fd >= 0) {
        close(ts.title_fd);
        ts.title_fd = -1;
    }
    if (ts.title_pid > 0) {
        (void)kill(ts.title_pid, SIGTERM);
        int wst = 0;
        (void)waitpid(ts.title_pid, &wst, WNOHANG);
        ts.title_pid = -1;
    }
    sb_free(&ts.title_buf);
    clear_items(&ts);
    sb_free(&ts.editor);
    sb_free(&ts.paste_buf);
    sb_free(&ts.modal_query);
    sb_free(&ts.ctx_summary);
    sb_free(&ts.skill_summary);
    for (int i = 0; i < ts.hist_count; i++) free(ts.history[i]);
    for (size_t i = 0; i < ts.ac_file_count; i++) free(ts.ac_files[i]);
    clear_resume_items(&ts);
    tui_queue_clear(ts.steer_queue, &ts.steer_count);
    tui_queue_clear(ts.queued_prompts, &ts.queued_count);
    return 0;
}
