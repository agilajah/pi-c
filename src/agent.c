#include "agent.h"
#include "context.h"
#include "json.h"
#include "packages.h"

#include <ctype.h>
#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void free_str_arr(char **arr, size_t n) {
    if (!arr) return;
    for (size_t i = 0; i < n; i++) free(arr[i]);
    free(arr);
}

static void push_str_arr(char ***arr, size_t *n, const char *val) {
    if (!val || !val[0]) return;
    char **na = (char **)realloc(*arr, (*n + 1) * sizeof(char *));
    if (!na) return;
    *arr = na;
    (*arr)[(*n)++] = pi_strdup(val);
}

static bool is_builtin_tool_name(const char *name) {
    if (!name) return false;
    return strcmp(name, "read") == 0 || strcmp(name, "write") == 0 ||
           strcmp(name, "edit") == 0 || strcmp(name, "bash") == 0 ||
           strcmp(name, "bash_status") == 0 || strcmp(name, "bash_kill") == 0 ||
           strcmp(name, "grep") == 0 || strcmp(name, "find") == 0 ||
           strcmp(name, "ls") == 0 || strcmp(name, "codemode") == 0 ||
           strcmp(name, "subagent") == 0;
}

static inline volatile sig_atomic_t *agent_abort_ptr(PiAgent *ag) {
    return (ag && ag->abort_ptr) ? ag->abort_ptr : &ag->abort_flag;
}

static inline bool agent_is_aborted(const PiAgent *ag) {
    return ag && (ag->abort_flag || (ag->abort_ptr && *ag->abort_ptr));
}

static bool is_readonly_tool_name(const char *name) {
    if (!name) return false;
    return strcmp(name, "read") == 0 || strcmp(name, "grep") == 0 ||
           strcmp(name, "find") == 0 || strcmp(name, "ls") == 0 ||
           strcmp(name, "goal_update") == 0 || strcmp(name, "goal_complete") == 0 ||
           strcmp(name, "mcp_list_resources") == 0 || strcmp(name, "mcp_read_resource") == 0;
}

static bool is_tracked_readonly_tool(const char *name) {
    if (!name) return false;
    return strcmp(name, "read") == 0 || strcmp(name, "grep") == 0 ||
           strcmp(name, "find") == 0 || strcmp(name, "ls") == 0 ||
           strcmp(name, "read_outline") == 0 || strcmp(name, "lsp") == 0 ||
           strcmp(name, "lsp_diagnostics") == 0 || strcmp(name, "lsp_definition") == 0 ||
           strcmp(name, "lsp_references") == 0;
}

static bool ro_tok_eq(const char *tok, size_t len, const char *lit) {
    size_t l = strlen(lit);
    return len == l && strncmp(tok, lit, len) == 0;
}

static bool ro_is_word_char(char c) {
    return isalnum((unsigned char)c) || c == '_' || c == '-' || c == '.';
}

static bool ro_has_forbidden_token(const char *cmd) {
    static const char *const kBlocked[] = {
        "rm ", "mv ", "cp ", "mkdir", "touch", "chmod", "chown",
        "sed ", "awk ", "tee ", "cargo", "bun ", "npm ", "pnpm",
        "yarn ", "make", "python", "node ", "kill", "pkill",
        "curl", "wget", "nc.ts", NULL
    };
    for (int i = 0; kBlocked[i]; i++) {
        if (strstr(cmd, kBlocked[i]) != NULL) return true;
    }
    return false;
}

static bool ro_check_git_segment(const char *p, const char *end) {
    while (p < end) {
        while (p < end && isspace((unsigned char)*p)) p++;
        if (p >= end) return true;
        if (strncmp(p, "-C", 2) == 0 && (p + 2 == end || isspace((unsigned char)p[2]))) {
            p += 2;
            while (p < end && isspace((unsigned char)*p)) p++;
            if (p < end && (*p == '"' || *p == '\'')) {
                char q = *p++;
                while (p < end && *p != q) { if (*p == '\\' && q == '"' && p + 1 < end) p++; p++; }
                if (p < end) p++;
            } else {
                while (p < end && !isspace((unsigned char)*p)) p++;
            }
            continue;
        }
        if (strncmp(p, "--no-pager", 10) == 0 && (p + 10 == end || isspace((unsigned char)p[10]))) {
            p += 10;
            continue;
        }
        break;
    }
    while (p < end && isspace((unsigned char)*p)) p++;
    if (p >= end) return false;
    const char *ws = p;
    while (p < end && ro_is_word_char(*p)) p++;
    size_t wl = (size_t)(p - ws);
    while (p < end && isspace((unsigned char)*p)) p++;

    if (ro_tok_eq(ws, wl, "status") || ro_tok_eq(ws, wl, "rev-parse") ||
        ro_tok_eq(ws, wl, "log") || ro_tok_eq(ws, wl, "diff") ||
        ro_tok_eq(ws, wl, "show") || ro_tok_eq(ws, wl, "ls-files") ||
        ro_tok_eq(ws, wl, "remote") || ro_tok_eq(ws, wl, "describe") ||
        ro_tok_eq(ws, wl, "tag")) {
        return true;
    }
    if (ro_tok_eq(ws, wl, "worktree")) {
        if (p >= end) return true;
        const char *sub = p;
        while (p < end && ro_is_word_char(*p)) p++;
        return ro_tok_eq(sub, (size_t)(p - sub), "list");
    }
    if (ro_tok_eq(ws, wl, "branch")) {
        while (p < end) {
            while (p < end && isspace((unsigned char)*p)) p++;
            if (p >= end) break;
            if (*p == '-') {
                const char *fl = p;
                while (p < end && !isspace((unsigned char)*p)) p++;
                size_t flen = (size_t)(p - fl);
                if (ro_tok_eq(fl, flen, "-d") || ro_tok_eq(fl, flen, "-D") ||
                    ro_tok_eq(fl, flen, "-m") || ro_tok_eq(fl, flen, "-M")) {
                    return false;
                }
            } else {
                while (p < end && !isspace((unsigned char)*p)) p++;
            }
        }
        return true;
    }
    return false;
}

static bool ro_check_segment(const char *start, const char *end) {
    const char *p = start;
    while (p < end && isspace((unsigned char)*p)) p++;
    if (p >= end) return true;

    /* Skip leading VAR=... environment assignments */
    while (p < end) {
        const char *q = p;
        if (isalpha((unsigned char)*q) || *q == '_') {
            q++;
            while (q < end && (isalnum((unsigned char)*q) || *q == '_')) q++;
            if (q < end && *q == '=') {
                p = q + 1;
                if (p < end && (*p == '"' || *p == '\'')) {
                    char qc = *p++;
                    while (p < end && *p != qc) { if (*p == '\\' && qc == '"' && p + 1 < end) p++; p++; }
                    if (p < end) p++;
                } else {
                    while (p < end && !isspace((unsigned char)*p)) p++;
                }
                while (p < end && isspace((unsigned char)*p)) p++;
                continue;
            }
        }
        break;
    }
    if (p >= end) return true;

    const char *ws = p;
    while (p < end && !isspace((unsigned char)*p)) p++;
    size_t wl = (size_t)(p - ws);

    if (ro_tok_eq(ws, wl, "git")) return ro_check_git_segment(p, end);

    static const char *const kAllowed[] = {
        "cd", "pwd", "ls", "find", "rg", "grep", "cat", "head", "tail",
        "wc", "stat", "file", "command", "which", "env", "printenv",
        "echo", "true", "pi-c", "sort", "uniq", "cut", "tr",
        "basename", "dirname", "realpath", NULL
    };
    for (int i = 0; kAllowed[i]; i++) {
        if (ro_tok_eq(ws, wl, kAllowed[i])) return true;
    }
    return false;
}

bool pi_agent_is_readonly_bash(const char *cmd) {
    if (!cmd || !cmd[0]) return false;
    if (strchr(cmd, '>') != NULL || strchr(cmd, '`') != NULL || strstr(cmd, "$(") != NULL) {
        return false;
    }
    if (ro_has_forbidden_token(cmd)) return false;

    const char *p = cmd;
    const char *seg_start = cmd;
    int seg_count = 0;
    char quote = 0;

    while (*p) {
        if (quote) {
            if (*p == '\\' && quote == '"' && p[1]) { p += 2; continue; }
            if (*p == quote) quote = 0;
            p++;
            continue;
        }
        if (*p == '\'' || *p == '"') {
            quote = *p++;
            continue;
        }
        if (*p == '\\' && p[1]) {
            p += 2;
            continue;
        }
        if (*p == ';' || *p == '|' || (*p == '&' && p[1] == '&')) {
            const char *q = seg_start;
            while (q < p && isspace((unsigned char)*q)) q++;
            if (q < p) {
                if (!ro_check_segment(q, p)) return false;
                seg_count++;
            }
            if ((*p == '|' && p[1] == '|') || (*p == '&' && p[1] == '&')) p += 2;
            else p += 1;
            seg_start = p;
            continue;
        }
        p++;
    }
    if (quote) return false;
    {
        const char *q = seg_start;
        while (q < p && isspace((unsigned char)*q)) q++;
        if (q < p) {
            if (!ro_check_segment(q, p)) return false;
            seg_count++;
        }
    }
    return seg_count > 0;
}

static uint64_t agent_fnv1a64(const char *s) {
    uint64_t h = 14695981039346656037ULL;
    if (!s) return h;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= (uint64_t)(*p);
        h *= 1099511628211ULL;
    }
    return h;
}

static bool is_test_runner_bash_cmd(const char *cmd);
static char *unwrap_shell_wrapper(const char *cmd, const char *cwd);
static void sync_bg_jobs_to_checkpoint(PiAgent *ag);
static void emit_state_event(const PiAgent *ag, const char *kind, const char *payload_json);

const char *pi_agent_tool_purpose_class(const char *name, const char *args_json) {
    if (!name || !name[0]) return NULL;
    if (strcmp(name, "read") == 0) return "file_read";
    if (strcmp(name, "grep") == 0 || strcmp(name, "find") == 0 || strcmp(name, "ls") == 0) return "code_search";
    if (strcmp(name, "lsp_definition") == 0 || strcmp(name, "lsp_references") == 0 ||
        strcmp(name, "lsp_diagnostics") == 0 || strcmp(name, "read_outline") == 0) return "code_inspect";
    if (strcmp(name, "bash") != 0) return NULL;

    char jerr[64];
    JsonVal *v = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    const char *cmd = v ? json_get_str(v, "command", NULL) : NULL;
    const char *cls = NULL;
    if (cmd && cmd[0] && pi_agent_is_readonly_bash(cmd) &&
        !is_test_runner_bash_cmd(cmd) &&
        !pi_icontains(cmd, "ps ") && !pi_icontains(cmd, "pgrep")) {
        char *unw = unwrap_shell_wrapper(cmd, NULL);
        if (pi_icontains(unw, "pwd") || pi_icontains(unw, "rev-parse") ||
            pi_icontains(unw, "worktree") || pi_icontains(unw, "git branch")) {
            cls = "workspace_inspect";
        } else if (pi_icontains(unw, "git status") || pi_icontains(unw, "git diff") ||
                   pi_icontains(unw, "git log")) {
            cls = "git_status";
        } else if (pi_icontains(unw, "ls") || pi_icontains(unw, "find") ||
                   pi_icontains(unw, "rg ") || pi_icontains(unw, "grep") ||
                   pi_icontains(unw, "cat ") || pi_icontains(unw, "head") ||
                   pi_icontains(unw, "tail")) {
            cls = "code_search";
        }
        free(unw);
    }
    json_free(v);
    return cls;
}

bool pi_agent_detect_cycle_history(
    const char *const *sigs,
    const char *const *purposes,
    const uint64_t *res_hashes,
    size_t count,
    char *reason_out,
    size_t reason_cap
) {
    if (reason_out && reason_cap > 0) reason_out[0] = '\0';
    if (!sigs || !purposes || !res_hashes || count < 3) return false;

    /* Pattern 1: 3+ identical (sig, result_hash) in history without progress. */
    const char *last_sig = sigs[count - 1];
    uint64_t last_hash = res_hashes[count - 1];
    if (last_sig && last_sig[0]) {
        int same_cnt = 0;
        for (size_t i = 0; i < count; i++) {
            if (sigs[i] && strcmp(sigs[i], last_sig) == 0 && res_hashes[i] == last_hash) {
                same_cnt++;
            }
        }
        if (same_cnt >= 3) {
            if (reason_out && reason_cap > 0) {
                snprintf(reason_out, reason_cap,
                    "repeated equivalent call (%s) %d times with identical output",
                    (purposes[count - 1] && purposes[count - 1][0]) ? purposes[count - 1] : "read",
                    same_cnt);
            }
            return true;
        }
    }

    /* Pattern 2: alternating A -> B -> A -> B cycle sharing same non-NULL purpose with unchanged outputs. */
    if (count >= 4) {
        size_t i0 = count - 4, i1 = count - 3, i2 = count - 2, i3 = count - 1;
        const char *p = purposes[i3];
        if (p && p[0] &&
            purposes[i0] && strcmp(purposes[i0], p) == 0 &&
            purposes[i1] && strcmp(purposes[i1], p) == 0 &&
            purposes[i2] && strcmp(purposes[i2], p) == 0 &&
            sigs[i0] && sigs[i1] && sigs[i2] && sigs[i3] &&
            strcmp(sigs[i0], sigs[i2]) == 0 &&
            strcmp(sigs[i1], sigs[i3]) == 0 &&
            strcmp(sigs[i0], sigs[i1]) != 0 &&
            res_hashes[i0] == res_hashes[i2] &&
            res_hashes[i1] == res_hashes[i3]) {
            if (reason_out && reason_cap > 0) {
                snprintf(reason_out, reason_cap,
                    "alternating A->B->A->B %s cycle with unchanged outputs", p);
            }
            return true;
        }
    }
    return false;
}

typedef struct LoopHistBuf {
    char *sigs[24];
    char *purposes[24];
    uint64_t hashes[24];
    size_t count;
} LoopHistBuf;

static void loop_hist_clear(LoopHistBuf *hb) {
    if (!hb) return;
    for (size_t i = 0; i < hb->count; i++) {
        free(hb->sigs[i]);
        free(hb->purposes[i]);
    }
    memset(hb, 0, sizeof(*hb));
}

static bool loop_hist_record(
    LoopHistBuf *hb,
    const char *cwd,
    const char *name,
    const char *args_json,
    const char *result_text,
    char *reason_out,
    size_t reason_cap
) {
    if (!hb) return false;
    const char *purpose = pi_agent_tool_purpose_class(name, args_json);
    if (!purpose) return false;
    char *sig = pi_agent_fuzzy_tool_sig_ex(cwd, name, args_json);
    uint64_t h = agent_fnv1a64(result_text ? result_text : "");
    if (hb->count == 24) {
        free(hb->sigs[0]);
        free(hb->purposes[0]);
        for (size_t i = 0; i < 23; i++) {
            hb->sigs[i] = hb->sigs[i + 1];
            hb->purposes[i] = hb->purposes[i + 1];
            hb->hashes[i] = hb->hashes[i + 1];
        }
        hb->count = 23;
    }
    hb->sigs[hb->count] = sig;
    hb->purposes[hb->count] = pi_strdup(purpose);
    hb->hashes[hb->count] = h;
    hb->count++;
    return pi_agent_detect_cycle_history(
        (const char *const *)hb->sigs,
        (const char *const *)hb->purposes,
        hb->hashes,
        hb->count,
        reason_out,
        reason_cap
    );
}

static void detect_git_head_short(const char *dir, char *out, size_t cap) {
    out[0] = '\0';
    if (!dir || !dir[0] || cap < 2) return;
    StrBuf esc; sb_init(&esc);
    for (const char *s = dir; *s; s++) {
        if (*s == '\'') sb_puts(&esc, "'\\''");
        else sb_putc(&esc, *s);
    }
    StrBuf cmd; sb_init(&cmd);
    sb_printf(&cmd, "git -C '%s' rev-parse --short HEAD </dev/null 2>/dev/null", esc.data);
    FILE *fp = popen(cmd.data, "r");
    sb_free(&cmd);
    sb_free(&esc);
    if (fp) {
        if (fgets(out, (int)cap, fp)) pi_trim_inplace(out);
        (void)pclose(fp);
    }
}

static bool detect_git_toplevel(const char *dir, char *out, size_t cap) {
    out[0] = '\0';
    if (!dir || !dir[0] || cap < 2) return false;
    StrBuf esc; sb_init(&esc);
    for (const char *s = dir; *s; s++) {
        if (*s == '\'') sb_puts(&esc, "'\\''");
        else sb_putc(&esc, *s);
    }
    StrBuf cmd; sb_init(&cmd);
    sb_printf(&cmd, "git -C '%s' rev-parse --show-toplevel </dev/null 2>/dev/null", esc.data);
    FILE *fp = popen(cmd.data, "r");
    sb_free(&cmd);
    sb_free(&esc);
    if (!fp) return false;
    char raw[PATH_MAX] = {0};
    bool ok = (fgets(raw, sizeof(raw), fp) != NULL);
    int rc = pclose(fp);
    if (!ok || rc != 0) return false;
    pi_trim_inplace(raw);
    if (!raw[0]) return false;
    /* Ignore a stray ~/.git dotfile repo when dir is a subdir inside $HOME */
    char *home = pi_home_dir();
    char raw_c[PATH_MAX] = {0}, dir_c[PATH_MAX] = {0}, home_c[PATH_MAX] = {0};
    (void)pi_context_canonical_path(raw, raw_c, sizeof(raw_c));
    (void)pi_context_canonical_path(dir, dir_c, sizeof(dir_c));
    bool ignore_home = false;
    if (home && home[0]) {
        (void)pi_context_canonical_path(home, home_c, sizeof(home_c));
        if (strcmp(raw_c, home_c) == 0 && strcmp(dir_c, home_c) != 0) {
            ignore_home = true;
        }
    }
    free(home);
    if (ignore_home) return false;
    snprintf(out, cap, "%s", raw_c[0] ? raw_c : raw);
    return true;
}

static bool cmd_is_focused_test(const char *cmd, const char *output) {
    if (output && strstr(output, "filtered out") != NULL) return true;
    if (!cmd || !cmd[0]) return false;
    if (strstr(cmd, " -t ") || strstr(cmd, "--test ") || strstr(cmd, "::") || strstr(cmd, " -run ")) {
        return true;
    }
    const char *ct = strstr(cmd, "cargo test");
    if (ct && !strstr(ct, "--all") && !strstr(ct, "--workspace")) {
        const char *p = ct + 10;
        while (*p == ' ' || *p == '\t') p++;
        if (*p && *p != '-' && *p != ';' && *p != '&' && *p != '|') {
            return true;
        }
    }
    return false;
}

char *pi_agent_bg_job_events_json(uint64_t since_seq) {
    PiBgJobEvent evs[32];
    uint64_t latest = 0;
    size_t n = pi_bg_jobs_poll_events(since_seq, evs, 32, &latest);
    StrBuf sb; sb_init(&sb);
    sb_printf(&sb, "{\"latest_seq\":%llu,\"events\":[", (unsigned long long)latest);
    for (size_t i = 0; i < n; i++) {
        if (i > 0) sb_putc(&sb, ',');
        sb_printf(&sb, "{\"seq\":%llu,\"kind\":", (unsigned long long)evs[i].seq);
        json_write_escaped(&sb, evs[i].kind);
        sb_puts(&sb, ",\"job_id\":");
        json_write_escaped(&sb, evs[i].job_id);
        sb_puts(&sb, ",\"workspace\":");
        json_write_escaped(&sb, evs[i].workspace);
        sb_puts(&sb, ",\"log_path\":");
        json_write_escaped(&sb, evs[i].log_path);
        sb_printf(&sb, ",\"exit_code\":%d,\"running\":%s,\"timestamp_ms\":%lld}",
            evs[i].exit_code, evs[i].running ? "true" : "false", (long long)evs[i].timestamp_ms);
    }
    sb_puts(&sb, "]}");
    return sb_take(&sb);
}

char *pi_agent_format_coalesced_job_events(const PiBgJobEvent *evs, size_t n) {
    if (!evs || n == 0) return NULL;
    StrBuf jb; sb_init(&jb);
    if (n == 1) {
        sb_printf(&jb, "[%s] %s (exit=%d, workspace=%s, log=%s)",
            evs[0].kind, evs[0].job_id, evs[0].exit_code,
            evs[0].workspace[0] ? evs[0].workspace : ".",
            evs[0].log_path);
    } else {
        sb_printf(&jb, "[jobs.completed (%zu)]", n);
        for (size_t i = 0; i < n; i++) {
            sb_printf(&jb, "\n- [%s] %s (exit=%d, workspace=%s, log=%s)",
                evs[i].kind, evs[i].job_id, evs[i].exit_code,
                evs[i].workspace[0] ? evs[i].workspace : ".",
                evs[i].log_path);
        }
    }
    return sb_take(&jb);
}

static bool agent_drain_bg_job_events(PiAgent *ag, bool inject_msg, bool *had_terminal_out) {
    if (had_terminal_out) *had_terminal_out = false;
    if (!ag) return false;
    PiBgJobEvent evs[16];
    uint64_t latest = ag->bg_event_cursor;
    size_t n = pi_bg_jobs_poll_events(ag->bg_event_cursor, evs, 16, &latest);
    ag->bg_event_cursor = latest;
    if (n == 0) return false;
    PiBgJobEvent terms[16];
    size_t term_n = 0;
    for (size_t i = 0; i < n; i++) {
        StrBuf pj; sb_init(&pj);
        sb_printf(&pj, "{\"seq\":%llu,\"job_id\":", (unsigned long long)evs[i].seq);
        json_write_escaped(&pj, evs[i].job_id);
        sb_puts(&pj, ",\"workspace\":");
        json_write_escaped(&pj, evs[i].workspace);
        sb_puts(&pj, ",\"log_path\":");
        json_write_escaped(&pj, evs[i].log_path);
        sb_printf(&pj, ",\"exit_code\":%d,\"running\":%s}",
            evs[i].exit_code, evs[i].running ? "true" : "false");
        emit_state_event(ag, evs[i].kind, pj.data);
        sb_free(&pj);

        bool is_term = strcmp(evs[i].kind, "job.completed") == 0 ||
                       strcmp(evs[i].kind, "job.failed") == 0 ||
                       strcmp(evs[i].kind, "job.cancelled") == 0;
        if (is_term && term_n < 16) {
            terms[term_n++] = evs[i];
        }
    }
    bool had_terminal = (term_n > 0);
    if (had_terminal && inject_msg && ag->depth == 0) {
        char *msg = pi_agent_format_coalesced_job_events(terms, term_n);
        if (msg && msg[0]) {
            PiMessage jm;
            pi_msg_init(&jm, PI_ROLE_USER);
            pi_msg_add_text(&jm, msg);
            pi_session_append_msg(&ag->session, &jm, NULL);
            pi_msg_free(&jm);
        }
        free(msg);
    }
    if (had_terminal && ag->depth == 0) {
        sync_bg_jobs_to_checkpoint(ag);
        (void)pi_session_checkpoint_save(&ag->session);
        char *bj = pi_agent_bg_jobs_json();
        emit_state_event(ag, "bg_job_updated", bj);
        free(bj);
    }
    if (had_terminal_out) *had_terminal_out = had_terminal;
    return true;
}

const char *pi_agent_effective_cwd(const PiAgent *ag) {
    if (!ag) return ".";
    const char *wt = ag->session.checkpoint.active_worktree;
    if (wt && wt[0] && pi_is_dir(wt)) return wt;
    return (ag->cwd && ag->cwd[0]) ? ag->cwd : ".";
}

bool pi_agent_set_worktree_policy(PiAgent *ag, const char *policy) {
    if (!ag || !policy || !policy[0]) return false;
    if (strcmp(policy, "auto") == 0 || strcmp(policy, "ask") == 0 ||
        strcmp(policy, "sticky") == 0 || strcmp(policy, "keep_a") == 0 ||
        strcmp(policy, "multi") == 0) {
        snprintf(ag->worktree_policy, sizeof(ag->worktree_policy), "%s", policy);
        return true;
    }
    return false;
}

char *pi_agent_format_salvage(const PiAgent *ag, const char *reason, int64_t elapsed_ms) {
    if (!ag) return pi_strdup("files_written=[] last_tools=[]");
    StrBuf sb; sb_init(&sb);
    if (reason && reason[0]) sb_printf(&sb, "reason=%s ", reason);
    sb_puts(&sb, "files_written=[");
    const PiTaskCheckpoint *cp = &ag->session.checkpoint;
    for (size_t i = 0; i < cp->recent_file_count; i++) {
        if (i > 0) sb_puts(&sb, ", ");
        sb_puts(&sb, cp->recent_files[i] ? cp->recent_files[i] : "");
    }
    sb_puts(&sb, "] last_tools=[");
    const char *tools[6];
    size_t tn = 0;
    const char *snippet = NULL;
    for (size_t i = ag->session.msg_count; i > 0; i--) {
        const PiMessage *m = &ag->session.messages[i - 1];
        if (m->role != PI_ROLE_ASSISTANT) continue;
        for (size_t j = m->block_count; j > 0; j--) {
            const PiContentBlock *b = &m->blocks[j - 1];
            if (b->type == PI_BLOCK_TOOL_CALL && b->name && tn < 6) {
                tools[tn++] = b->name;
            } else if (b->type == PI_BLOCK_TEXT && b->text && b->text[0] && !snippet) {
                snippet = b->text;
            }
        }
        if (tn >= 6 && snippet) break;
    }
    for (size_t i = tn; i > 0; i--) {
        if (i < tn) sb_puts(&sb, ", ");
        sb_puts(&sb, tools[i - 1]);
    }
    sb_printf(&sb, "] elapsed_ms=%lld", (long long)(elapsed_ms >= 0 ? elapsed_ms : 0));
    if (snippet && snippet[0]) {
        char sbuf[240];
        size_t l = strlen(snippet);
        if (l >= sizeof(sbuf)) l = sizeof(sbuf) - 1;
        size_t k = 0;
        for (size_t i = 0; i < l; i++) {
            char c = snippet[i];
            sbuf[k++] = (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
        }
        sbuf[k] = '\0';
        sb_printf(&sb, " snippet=\"%s\"", sbuf);
    }
    return sb_take(&sb);
}

static void agent_persist_salvage(const PiAgent *ag, int64_t t0_ms) {
    if (!ag || !ag->salvage_path[0]) return;
    char *s = pi_agent_format_salvage(ag, "in_progress", pi_now_ms() - t0_ms);
    if (s) {
        (void)pi_write_file_atomic(ag->salvage_path, s, strlen(s), 0600);
        free(s);
    }
}

bool pi_agent_reconcile_edit_worktree(PiAgent *ag, const char *edited_path, StrBuf *note_out) {
    if (!ag || !edited_path || !edited_path[0]) return false;
    if (strcmp(ag->worktree_policy, "keep_a") == 0 ||
        strcmp(ag->worktree_policy, "sticky") == 0 ||
        strcmp(ag->worktree_policy, "multi") == 0) {
        return false;
    }
    char *abs_path = pi_path_resolve(ag->cwd, edited_path);
    if (!abs_path) return false;
    char *dir = pi_strdup(abs_path);
    free(abs_path);
    if (!pi_is_dir(dir)) {
        char *slash = strrchr(dir, '/');
        if (slash && slash != dir) *slash = '\0';
        else if (slash == dir) slash[1] = '\0';
    }
    if (!pi_is_dir(dir)) {
        free(dir);
        return false;
    }
    char target_wt[PATH_MAX] = {0};
    bool in_repo = detect_git_toplevel(dir, target_wt, sizeof(target_wt));
    free(dir);
    /* Loose files outside any git repository never move the workspace. */
    if (!in_repo || !target_wt[0]) return false;

    char active_wt[PATH_MAX] = {0};
    if (!detect_git_toplevel(ag->cwd, active_wt, sizeof(active_wt))) {
        (void)pi_context_canonical_path(ag->cwd, active_wt, sizeof(active_wt));
    }
    if (strcmp(target_wt, active_wt) == 0) {
        ag->drift_edit_count = 0;
        free(ag->drift_target_wt);
        ag->drift_target_wt = NULL;
        return false;
    }

    if (ag->drift_decided_wt && strcmp(ag->drift_decided_wt, target_wt) == 0) {
        return false;
    }
    if (ag->drift_target_wt && strcmp(ag->drift_target_wt, target_wt) == 0) {
        ag->drift_edit_count++;
    } else {
        free(ag->drift_target_wt);
        ag->drift_target_wt = pi_strdup(target_wt);
        ag->drift_edit_count = 1;
    }
    if (ag->drift_edit_count < 2) return false;

    /* Emit structured drift event for UI/Nala clients. */
    {
        StrBuf dj; sb_init(&dj);
        sb_puts(&dj, "{\"active_worktree\":");
        json_write_escaped(&dj, active_wt);
        sb_puts(&dj, ",\"target_worktree\":");
        json_write_escaped(&dj, target_wt);
        sb_printf(&dj, ",\"edit_count\":%d}", ag->drift_edit_count);
        emit_state_event(ag, "workspace_drift", dj.data);
        sb_free(&dj);
    }

    if (ag->ext.ctx.confirm) {
        StrBuf q; sb_init(&q);
        sb_printf(&q,
            "Edits in this task consistently target worktree %s (active is %s). Switch active workspace to %s? (No = Keep %s)",
            target_wt, active_wt, target_wt, active_wt);
        bool yes = ag->ext.ctx.confirm("Workspace drift detected", q.data, ag->ext.ctx.host_ctx);
        sb_free(&q);
        free(ag->drift_decided_wt);
        ag->drift_decided_wt = pi_strdup(target_wt);
        if (yes) {
            bool switched = pi_agent_set_cwd(ag, target_wt, NULL, 0);
            if (switched && note_out) {
                sb_printf(note_out, "[workspace] Switched active workspace to %s", target_wt);
            }
            return switched;
        } else {
            snprintf(ag->worktree_policy, sizeof(ag->worktree_policy), "keep_a");
            if (note_out) {
                sb_printf(note_out, "[workspace] Keeping active workspace %s per user choice", active_wt);
            }
            return false;
        }
    }

    if (strcmp(ag->worktree_policy, "auto") == 0 && !ag->ext.ctx.confirm) {
        free(ag->drift_decided_wt);
        ag->drift_decided_wt = pi_strdup(target_wt);
        bool switched = pi_agent_set_cwd(ag, target_wt, NULL, 0);
        if (switched && note_out) {
            sb_printf(note_out, "[workspace] Auto-switched active workspace to %s", target_wt);
        }
        return switched;
    }

    free(ag->drift_decided_wt);
    ag->drift_decided_wt = pi_strdup(target_wt);
    if (note_out) {
        sb_printf(note_out,
            "[workspace] Drift detected: 2+ edits targeted %s while active workspace is %s. Run /cwd %s to switch, or keep %s.",
            target_wt, active_wt, target_wt, active_wt);
    }
    return false;
}

char *pi_agent_metrics_json(const PiAgent *ag) {
    if (!ag) return pi_strdup("{}");
    const PiTaskMetrics *m = &ag->metrics;
    const PiTaskCheckpoint *cp = &ag->session.checkpoint;
    bool has_price = ag->model && (ag->model->input_cost_per_m > 0.0 ||
                                   ag->model->output_cost_per_m > 0.0 ||
                                   ag->session.total_usage.cost_usd > 0.0);
    int64_t wall_ms = (m->started_ms > 0) ? (pi_now_ms() - m->started_ms) : 0;
    if (wall_ms < 0) wall_ms = 0;

    StrBuf sb; sb_init(&sb);
    sb_printf(&sb, "{\"enabled\":%s,\"session_id\":", m->enabled ? "true" : "false");
    json_write_escaped(&sb, ag->session.session_id ? ag->session.session_id : "");
    sb_puts(&sb, ",\"workspace\":");
    json_write_escaped(&sb, (cp->active_worktree && cp->active_worktree[0]) ? cp->active_worktree : (ag->cwd ? ag->cwd : ""));
    sb_printf(&sb,
        ",\"wall_ms\":%lld,\"model_wait_ms\":%lld,\"tool_exec_ms\":%lld,\"build_test_ms\":%lld"
        ",\"turns\":%d,\"tool_calls\":%d,\"readonly_cache_hits\":%d,\"loop_interventions\":%d,\"retries\":%d"
        ",\"workers\":{\"calls\":%d,\"ok\":%d,\"partial\":%d,\"err\":%d}"
        ",\"tokens\":{\"input\":%lld,\"output\":%lld,\"cache_read\":%lld,\"cache_write\":%lld}",
        (long long)wall_ms, (long long)m->model_wait_ms, (long long)m->tool_exec_ms, (long long)m->build_test_ms,
        m->turns, m->tool_calls, m->readonly_cache_hits, m->loop_interventions, m->retries,
        m->worker_calls, m->worker_ok, m->worker_partial, m->worker_err,
        (long long)ag->session.total_usage.input_tokens,
        (long long)ag->session.total_usage.output_tokens,
        (long long)ag->session.total_usage.cache_read_tokens,
        (long long)ag->session.total_usage.cache_write_tokens);
    if (has_price) {
        sb_printf(&sb, ",\"cost_usd\":%.6f", ag->session.total_usage.cost_usd);
    } else {
        sb_puts(&sb, ",\"cost_usd\":null");
    }
    sb_puts(&sb, ",\"verification\":{\"status\":");
    json_write_escaped(&sb, cp->last_test_status ? cp->last_test_status : "unknown");
    sb_puts(&sb, ",\"scope\":");
    json_write_escaped(&sb, cp->test_scope ? cp->test_scope : "unknown");
    sb_printf(&sb, ",\"stale\":%s,\"exit_code\":%d,\"artifact_status\":",
        cp->test_stale ? "true" : "false", cp->test_exit_code);
    json_write_escaped(&sb, cp->artifact_status ? cp->artifact_status : "unknown");
    sb_puts(&sb, "}}");
    return sb_take(&sb);
}

bool pi_agent_export_metrics(const PiAgent *ag, const char *path) {
    if (!ag || !path || !path[0]) return false;
    char *json = pi_agent_metrics_json(ag);
    bool ok = pi_write_file(path, json, strlen(json));
    free(json);
    return ok;
}

static bool cap_bin_on_path(const char *bin) {
    if (!bin || !bin[0]) return false;
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "command -v %s >/dev/null 2>&1", bin);
    return system(cmd) == 0;
}

static bool cap_is_ext_loaded(const PiAgent *ag, const char *name) {
    if (!ag || !name || !name[0]) return false;
    /* Match against registered tools/commands heuristics when loaded_files > 0 */
    if (ag->js_ext.loaded_files == 0) return false;
    if (strcmp(name, "project_memory.js") == 0) return pi_js_ext_has_tool(&ag->js_ext, "memory_read");
    if (strcmp(name, "visual_check.js") == 0) return pi_js_ext_has_tool(&ag->js_ext, "visual_inspect");
    if (strcmp(name, "test_guard.js") == 0) return pi_js_ext_has_tool(&ag->js_ext, "test_guard_status");
    if (strcmp(name, "auto_verify.js") == 0) return pi_js_ext_has_tool(&ag->js_ext, "verify_project");
    if (strcmp(name, "batch_read.js") == 0) return pi_js_ext_has_tool(&ag->js_ext, "batch_read");
    if (strcmp(name, "git_review.js") == 0) return pi_js_ext_has_tool(&ag->js_ext, "git_review_diff");
    if (strcmp(name, "subagent_map.js") == 0) return pi_js_ext_has_tool(&ag->js_ext, "subagent_map");
    if (strcmp(name, "cost_guard.js") == 0) return pi_js_ext_has_rpc_command(&ag->js_ext, "cost_summary");
    return false;
}

char *pi_agent_capabilities_json(const PiAgent *ag) {
    if (!ag) return pi_strdup("{}");
    char hreason[128] = {0};
    const char *prov = (ag->model && ag->model->provider) ? ag->model->provider : "";
    const char *mid = (ag->model && ag->model->id) ? ag->model->id : "";
    const char *hst = pi_provider_health_status(prov, hreason, sizeof(hreason));
    bool prov_unavail = (strcmp(hst, "auth_failed") == 0);
    bool supports_vision = ag->model && (
        ag->model->wire == PI_WIRE_ANTHROPIC ||
        ag->model->wire == PI_WIRE_GOOGLE ||
        ag->model->wire == PI_WIRE_BEDROCK ||
        pi_icontains(mid, "gpt-4o") || pi_icontains(mid, "gpt-5") ||
        pi_icontains(mid, "claude") || pi_icontains(mid, "gemini") ||
        pi_icontains(mid, "vision")
    );

    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"model\":{\"provider\":");
    json_write_escaped(&sb, prov);
    sb_puts(&sb, ",\"id\":");
    json_write_escaped(&sb, mid);
    sb_printf(&sb, ",\"supports_vision\":%s,\"provider_status\":\"%s\",\"provider_health\":\"%s\",\"provider_reason\":",
        supports_vision ? "true" : "false",
        prov_unavail ? "unavailable" : (strcmp(hst, "ok") == 0 ? "ready" : hst),
        hst);
    json_write_escaped(&sb, hreason);
    sb_puts(&sb, "},\"extensions\":[");

    const char *ext_dirs[2];
    char *d1 = pi_path_join(ag->cwd ? ag->cwd : ".", ".pi/extensions");
    char *d2 = pi_path_join(ag->cwd ? ag->cwd : ".", "examples/extensions");
    ext_dirs[0] = d1;
    ext_dirs[1] = d2;
    size_t ext_emitted = 0;
    for (int di = 0; di < 2; di++) {
        DIR *dp = ext_dirs[di] ? opendir(ext_dirs[di]) : NULL;
        if (!dp) continue;
        struct dirent *de;
        while ((de = readdir(dp)) != NULL && ext_emitted < 32) {
            if (!pi_ends_with(de->d_name, ".js")) continue;
            bool loaded = cap_is_ext_loaded(ag, de->d_name);
            if (ext_emitted > 0) sb_putc(&sb, ',');
            sb_puts(&sb, "{\"name\":");
            json_write_escaped(&sb, de->d_name);
            sb_printf(&sb, ",\"enabled\":%s,\"status\":\"%s\"}",
                loaded ? "true" : "false",
                loaded ? "ready" : "installed");
            ext_emitted++;
        }
        closedir(dp);
    }
    free(d1);
    free(d2);
    sb_printf(&sb, "],\"js_extensions_loaded\":%zu,\"lsp\":[", ag->js_ext.loaded_files);

    static const struct { const char *lang; const char *bin; const char *hint; } kLsps[] = {
        { "c", "clangd", "install clangd" },
        { "rust", "rust-analyzer", "rustup component add rust-analyzer" },
        { "typescript", "typescript-language-server", "npm i -g typescript-language-server" },
        { "python", "pyright", "pip install pyright" },
        { "go", "gopls", "go install golang.org/x/tools/gopls@latest" },
        { NULL, NULL, NULL }
    };
    for (int i = 0; kLsps[i].lang; i++) {
        bool ok = cap_bin_on_path(kLsps[i].bin);
        if (i > 0) sb_putc(&sb, ',');
        sb_printf(&sb, "{\"lang\":\"%s\",\"server\":\"%s\",\"status\":\"%s\"",
            kLsps[i].lang, kLsps[i].bin, ok ? "ready" : "unavailable");
        if (!ok) sb_printf(&sb, ",\"recovery\":\"%s\"", kLsps[i].hint);
        sb_putc(&sb, '}');
    }

    size_t reg_tools = 0;
    PiToolDef *tdefs = pi_agent_build_tools(ag, &reg_tools);
    pi_tools_free_defs(tdefs);
    sb_printf(&sb, "],\"lean_mode\":%s,\"c_extensions\":[", pi_ext_is_lean_mode() ? "true" : "false");
    static const struct { const char *slug; bool opt_in_lean; } kCExts[] = {
        { "swarm", true },
        { "board", true },
        { "lsp", false },
        { "checkpoint", false },
        { "safety_guard", false },
        { "git_status", false },
        { "todo_tool", false },
        { "ask_tool", false },
        { "web_tools", false },
        { NULL, false }
    };
    for (int i = 0; kCExts[i].slug; i++) {
        bool en = pi_ext_should_load(kCExts[i].slug);
        if (i > 0) sb_putc(&sb, ',');
        sb_printf(&sb, "{\"name\":\"%s\",\"enabled\":%s,\"status\":\"%s\",\"opt_in_only_in_lean\":%s}",
            kCExts[i].slug, en ? "true" : "false", en ? "ready" : "disabled",
            kCExts[i].opt_in_lean ? "true" : "false");
    }
    sb_printf(&sb, "],\"tools\":{\"allowed\":%zu,\"no_tools\":%s,\"require_approve\":%s},\"workers\":{\"depth\":%d,\"max_turns\":%d}}",
        reg_tools, ag->no_tools ? "true" : "false", ag->require_approve ? "true" : "false",
        ag->depth, ag->max_turns);
    return sb_take(&sb);
}

static bool is_readonly_inspection_bash_args(const char *args_json) {
    if (!args_json || !args_json[0]) return false;
    char jerr[64];
    JsonVal *v = json_parse(args_json, jerr, sizeof(jerr));
    if (!v) return false;
    const char *cmd = json_get_str(v, "command", NULL);
    bool ok = pi_agent_is_readonly_bash(cmd);
    json_free(v);
    return ok;
}

typedef struct RoCallEntry {
    char *sig;
    char *preview;
    int hits;
} RoCallEntry;

static void ro_cache_clear(RoCallEntry *cache, size_t *count) {
    for (size_t i = 0; i < *count; i++) {
        free(cache[i].sig);
        free(cache[i].preview);
        cache[i].sig = NULL;
        cache[i].preview = NULL;
        cache[i].hits = 0;
    }
    *count = 0;
}

static void normalize_fuzzy_text(const char *in, StrBuf *out) {
    bool in_ws = false;
    bool in_digit = false;
    for (const char *p = in ? in : ""; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (isspace(c)) {
            in_digit = false;
            if (out->len > 0) in_ws = true;
            continue;
        }
        if (in_ws) {
            sb_putc(out, ' ');
            in_ws = false;
        }
        if (isdigit(c)) {
            if (!in_digit) {
                sb_putc(out, '#');
                in_digit = true;
            }
            continue;
        }
        in_digit = false;
        sb_putc(out, (char)tolower(c));
    }
}

static void strip_trailing_slice_pipes(char *cmd) {
    if (!cmd) return;
    for (;;) {
        size_t len = strlen(cmd);
        while (len > 0 && isspace((unsigned char)cmd[len - 1])) cmd[--len] = '\0';
        char *pipe = strrchr(cmd, '|');
        if (!pipe) break;
        if (pipe > cmd && pipe[-1] == '|') break;
        char *rhs = pipe + 1;
        while (*rhs && isspace((unsigned char)*rhs)) rhs++;
        if (pi_starts_with(rhs, "head ") || strcmp(rhs, "head") == 0 ||
            pi_starts_with(rhs, "tail ") || strcmp(rhs, "tail") == 0 ||
            pi_starts_with(rhs, "wc ") || strcmp(rhs, "wc") == 0) {
            *pipe = '\0';
            continue;
        }
        break;
    }
    size_t len = strlen(cmd);
    while (len > 0 && isspace((unsigned char)cmd[len - 1])) cmd[--len] = '\0';
}

static char *unwrap_shell_wrapper(const char *cmd, const char *cwd) {
    if (!cmd) return pi_strdup("");
    const char *p = cmd;
    while (*p && isspace((unsigned char)*p)) p++;

    /* Unwrap leading bash -lc "..." / bash -c '...' / sh -c "..." */
    char *inner = NULL;
    if (pi_starts_with(p, "bash -lc ") || pi_starts_with(p, "bash -c ") ||
        pi_starts_with(p, "sh -lc ") || pi_starts_with(p, "sh -c ")) {
        const char *q = strchr(p, ' ');
        if (q) {
            q++;
            while (*q && *q != ' ') q++;
            while (*q && isspace((unsigned char)*q)) q++;
            if (*q == '\'' || *q == '"') {
                char quote = *q++;
                size_t len = strlen(q);
                while (len > 0 && isspace((unsigned char)q[len - 1])) len--;
                if (len > 0 && q[len - 1] == quote) {
                    inner = pi_strndup(q, len - 1);
                }
            }
        }
    }
    char *work = inner ? inner : pi_strdup(p);

    /* Unwrap leading cd <dir> && / cd <dir>; when <dir> matches cwd */
    if (pi_starts_with(work, "cd ")) {
        const char *d = work + 3;
        while (*d && isspace((unsigned char)*d)) d++;
        char dir_buf[PATH_MAX] = {0};
        size_t di = 0;
        if (*d == '\'' || *d == '"') {
            char quote = *d++;
            while (*d && *d != quote && di + 1 < sizeof(dir_buf)) dir_buf[di++] = *d++;
            if (*d == quote) d++;
        } else {
            while (*d && !isspace((unsigned char)*d) && *d != ';' && *d != '&' && di + 1 < sizeof(dir_buf)) {
                dir_buf[di++] = *d++;
            }
        }
        while (*d && isspace((unsigned char)*d)) d++;
        const char *rest = NULL;
        if (d[0] == '&' && d[1] == '&') rest = d + 2;
        else if (d[0] == ';') rest = d + 1;
        if (rest) {
            while (*rest && isspace((unsigned char)*rest)) rest++;
            bool match_cwd = false;
            if (cwd && cwd[0] && dir_buf[0]) {
                char cr[PATH_MAX] = {0}, dr[PATH_MAX] = {0};
                const char *cp = realpath(cwd, cr) ? cr : cwd;
                const char *dp = realpath(dir_buf, dr) ? dr : dir_buf;
                if (strcmp(cp, dp) == 0) match_cwd = true;
            }
            if (match_cwd && rest[0]) {
                char *next = pi_strdup(rest);
                free(work);
                work = next;
            }
        }
    }
    return work;
}

static bool args_has_refresh(const char *args_json) {
    if (!args_json || !args_json[0]) return false;
    char jerr[64];
    JsonVal *v = json_parse(args_json, jerr, sizeof(jerr));
    bool r = v ? json_get_bool(v, "refresh", false) : false;
    json_free(v);
    return r;
}

char *pi_agent_fuzzy_tool_sig_ex(const char *cwd, const char *name, const char *args_json) {
    const char *nm = (name && name[0]) ? name : "";
    const char *aj = (args_json && args_json[0]) ? args_json : "{}";
    StrBuf sb;
    sb_init(&sb);

    if (cwd && cwd[0]) {
        char cr[PATH_MAX] = {0};
        const char *cp = realpath(cwd, cr) ? cr : cwd;
        sb_puts(&sb, "cwd:");
        sb_puts(&sb, cp);
        sb_putc(&sb, '|');
    }

    if (strcmp(nm, "read") == 0) {
        sb_puts(&sb, "read:");
        sb_puts(&sb, aj);
        return sb_take(&sb);
    }
    if (strcmp(nm, "bash") == 0) {
        char jerr[64];
        JsonVal *v = json_parse(aj, jerr, sizeof(jerr));
        const char *cmd = v ? json_get_str(v, "command", NULL) : NULL;
        sb_puts(&sb, "bash:");
        if (cmd && cmd[0]) {
            char *unwrapped = unwrap_shell_wrapper(cmd, cwd);
            strip_trailing_slice_pipes(unwrapped);
            normalize_fuzzy_text(unwrapped, &sb);
            free(unwrapped);
        } else {
            normalize_fuzzy_text(aj, &sb);
        }
        json_free(v);
        return sb_take(&sb);
    }
    if (strcmp(nm, "grep") == 0 || strcmp(nm, "find") == 0 || strcmp(nm, "ls") == 0 ||
        strcmp(nm, "read_outline") == 0 || strcmp(nm, "lsp") == 0) {
        sb_puts(&sb, nm);
        sb_putc(&sb, ':');
        normalize_fuzzy_text(aj, &sb);
        return sb_take(&sb);
    }
    sb_puts(&sb, nm);
    sb_putc(&sb, ':');
    sb_puts(&sb, aj);
    return sb_take(&sb);
}

char *pi_agent_fuzzy_tool_sig(const char *name, const char *args_json) {
    return pi_agent_fuzzy_tool_sig_ex(NULL, name, args_json);
}

static void shorten_test_cmd_label(const char *cmd, const char *cwd, char *out, size_t cap) {
    out[0] = '\0';
    if (!cmd || !cmd[0] || cap < 2) return;
    char *unw = unwrap_shell_wrapper(cmd, cwd);
    strip_trailing_slice_pipes(unw);
    snprintf(out, cap, "%.80s", unw);
    pi_trim_inplace(out);
    free(unw);
}

static bool is_test_runner_bash_cmd(const char *cmd);

static bool is_build_bash_cmd(const char *cmd) {
    if (!cmd || !cmd[0]) return false;
    if (is_test_runner_bash_cmd(cmd)) return false;
    if (pi_icontains(cmd, "make install") || pi_icontains(cmd, "brew install")) return false;
    return pi_icontains(cmd, "cargo build") || pi_icontains(cmd, "cargo check") ||
           pi_icontains(cmd, "bun run build") || pi_icontains(cmd, "vite build") ||
           pi_icontains(cmd, "npm run build") || strcmp(cmd, "make") == 0 ||
           pi_starts_with(cmd, "make ");
}

static bool is_install_bash_cmd(const char *cmd) {
    if (!cmd || !cmd[0]) return false;
    return pi_icontains(cmd, "make install") || pi_icontains(cmd, "brew install");
}

static unsigned g_test_log_seq = 0;

static bool write_test_log_file(const PiAgent *ag, const char *content, char *path_out, size_t cap) {
    path_out[0] = '\0';
    if (!content || !content[0] || cap < 32) return false;
    const char *sid = (ag && ag->session.session_id && ag->session.session_id[0]) ? ag->session.session_id : "ses";
    snprintf(path_out, cap, "/tmp/pi_log_%.12s_%u.log", sid, ++g_test_log_seq);
    FILE *fp = fopen(path_out, "wb");
    if (!fp) { path_out[0] = '\0'; return false; }
    (void)fwrite(content, 1, strlen(content), fp);
    fclose(fp);
    return true;
}

static void detect_git_branch(const char *dir, char *out, size_t cap) {
    out[0] = '\0';
    if (!dir || !dir[0] || cap < 2) return;
    StrBuf esc; sb_init(&esc);
    for (const char *s = dir; *s; s++) {
        if (*s == '\'') sb_puts(&esc, "'\\''");
        else sb_putc(&esc, *s);
    }
    StrBuf cmd; sb_init(&cmd);
    sb_printf(&cmd, "git -C '%s' symbolic-ref --short HEAD </dev/null 2>/dev/null || git -C '%s' rev-parse --short HEAD </dev/null 2>/dev/null", esc.data, esc.data);
    FILE *fp = popen(cmd.data, "r");
    sb_free(&cmd);
    sb_free(&esc);
    if (fp) {
        if (fgets(out, (int)cap, fp)) pi_trim_inplace(out);
        (void)pclose(fp);
    }
}

static void sync_bg_jobs_to_checkpoint(PiAgent *ag) {
    if (!ag) return;
    PiBgJobSnapshot snaps[16];
    size_t n = pi_bg_jobs_snapshot(snaps, 16);
    for (size_t i = 0; i < n; i++) {
        pi_session_checkpoint_upsert_job(
            &ag->session, snaps[i].id, snaps[i].pid,
            snaps[i].cwd, snaps[i].cmd, snaps[i].log_path,
            snaps[i].git_rev, snaps[i].started_ms,
            snaps[i].running, snaps[i].exit_code
        );
    }
}

static bool is_test_runner_bash_cmd(const char *cmd) {
    if (!cmd || !cmd[0]) return false;
    return pi_icontains(cmd, "cargo test") || pi_icontains(cmd, "make test") ||
           pi_icontains(cmd, "bun test") || pi_icontains(cmd, "npm test") ||
           pi_icontains(cmd, "pnpm test") || pi_icontains(cmd, "pytest") ||
           pi_icontains(cmd, "vitest") || pi_icontains(cmd, "jest") ||
           pi_icontains(cmd, "go test");
}

static void extract_test_summary_line(const char *output, bool passed, char *out, size_t cap) {
    out[0] = '\0';
    if (!output || !output[0] || cap < 2) return;
    const char *fallback = NULL;
    const char *p = output;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ')) len--;
        if (len > 0) {
            char line[256];
            size_t cl = len < sizeof(line) - 1 ? len : sizeof(line) - 1;
            memcpy(line, p, cl);
            line[cl] = '\0';
            char *t = pi_trim_inplace(line);
            if (!passed && (strstr(t, "FAILED") || strstr(t, "FAIL ") || strstr(t, "test result:") || strstr(t, "Tests:"))) {
                snprintf(out, cap, "%.140s", t);
                return;
            }
            if (passed && (strstr(t, "test result:") || strstr(t, "Tests:") || strstr(t, "passed"))) {
                snprintf(out, cap, "%.140s", t);
                return;
            }
            if (!fallback) fallback = p;
        }
        if (!nl) break;
        p = nl + 1;
    }
    if (fallback) {
        const char *nl = strchr(fallback, '\n');
        size_t len = nl ? (size_t)(nl - fallback) : strlen(fallback);
        if (len > 140) len = 140;
        if (len >= cap) len = cap - 1;
        memcpy(out, fallback, len);
        out[len] = '\0';
        pi_trim_inplace(out);
    }
}

static char *make_ro_preview(const char *res) {
    if (!res || !res[0]) return pi_strdup("(empty)");
    size_t l = strlen(res);
    size_t cap = l > 360 ? 360 : l;
    StrBuf sb; sb_init(&sb);
    sb_putn(&sb, res, cap);
    if (l > 360) sb_puts(&sb, "\n... (truncated)");
    return sb_take(&sb);
}

static int ro_cache_record(RoCallEntry *cache, size_t *count, const char *cwd, const char *name, const char *args_json, const char **preview_out) {
    if (preview_out) *preview_out = NULL;
    char *sig = pi_agent_fuzzy_tool_sig_ex(cwd, name, args_json);
    for (size_t i = 0; i < *count; i++) {
        if (cache[i].sig && strcmp(cache[i].sig, sig) == 0) {
            cache[i].hits++;
            if (preview_out) *preview_out = cache[i].preview;
            free(sig);
            return cache[i].hits;
        }
    }
    if (*count < 16) {
        cache[*count].sig = sig;
        cache[*count].preview = NULL;
        cache[*count].hits = 1;
        (*count)++;
    } else {
        free(cache[0].sig);
        free(cache[0].preview);
        for (size_t i = 0; i < 15; i++) cache[i] = cache[i + 1];
        cache[15].sig = sig;
        cache[15].preview = NULL;
        cache[15].hits = 1;
    }
    return 1;
}

static void ro_cache_set_preview(RoCallEntry *cache, size_t count, const char *cwd, const char *name, const char *args_json, const char *res) {
    char *sig = pi_agent_fuzzy_tool_sig_ex(cwd, name, args_json);
    for (size_t i = 0; i < count; i++) {
        if (cache[i].sig && strcmp(cache[i].sig, sig) == 0) {
            free(cache[i].preview);
            cache[i].preview = make_ro_preview(res);
            break;
        }
    }
    free(sig);
}

static int loop_cache_record(RoCallEntry *cache, size_t *count, const char *cwd, const char *name, const char *args_json) {
    char *sig = pi_agent_fuzzy_tool_sig_ex(cwd, name, args_json);
    for (size_t i = 0; i < *count; i++) {
        if (cache[i].sig && strcmp(cache[i].sig, sig) == 0) {
            cache[i].hits++;
            free(sig);
            return cache[i].hits;
        }
    }
    if (*count < 16) {
        cache[*count].sig = sig;
        cache[*count].preview = NULL;
        cache[*count].hits = 1;
        (*count)++;
    } else {
        free(cache[0].sig);
        free(cache[0].preview);
        for (size_t i = 0; i < 15; i++) cache[i] = cache[i + 1];
        cache[15].sig = sig;
        cache[15].preview = NULL;
        cache[15].hits = 1;
    }
    return 1;
}

/* Built-in tools that hold no shared mutable state and can therefore run
 * concurrently in a contiguous batch via pi_tool_readonly_batch(). */
static bool is_parallel_readonly_tool(const char *name) {
    if (!name) return false;
    return strcmp(name, "read") == 0 || strcmp(name, "grep") == 0 ||
           strcmp(name, "find") == 0 || strcmp(name, "ls") == 0;
}

static const char *mode_prompt_note(const char *mode_name) {
    if (!mode_name || !mode_name[0] || strcmp(mode_name, "default") == 0) return NULL;
    if (strcmp(mode_name, "plan") == 0) {
        return "You are in PLAN mode (read-only). Inspect code, analyze architecture, and produce a clear step-by-step plan. Write/edit/bash tools are disabled.";
    }
    if (strcmp(mode_name, "review") == 0) {
        return "You are in REVIEW mode (read-only). Audit code for bugs, security risks, edge cases, and regressions. Write/edit/bash tools are disabled.";
    }
    if (strcmp(mode_name, "fast") == 0) {
        return "You are in FAST mode. Give concise, direct answers and keep tool calls minimal.";
    }
    return NULL;
}

void pi_agent_add_append_prompt(PiAgent *ag, const char *text) {
    if (!ag || !text || !text[0]) return;
    push_str_arr(&ag->append_system_prompts, &ag->append_system_prompt_count, text);
}

void pi_agent_add_extra_skill(PiAgent *ag, const char *path) {
    if (!ag || !path || !path[0]) return;
    push_str_arr(&ag->extra_skills, &ag->extra_skill_count, path);
}

bool pi_agent_configure_tools(PiAgent *ag, const char *tools_spec, const char *exclude_spec, bool no_tools, bool no_builtin_tools) {
    if (!ag) return false;
    ag->no_tools = no_tools;
    ag->no_builtin_tools = no_builtin_tools;

    if (tools_spec && tools_spec[0]) {
        char *copy = pi_strdup(tools_spec);
        char *p = copy;
        while (*p) {
            char *comma = strchr(p, ',');
            if (comma) *comma = '\0';
            char *tok = pi_trim_inplace(p);
            if (tok[0] == '+') {
                const char *nm = tok + 1;
                if (nm[0]) {
                    /* Remove matching excludes and add to allowlist only if allowlist is already active */
                    for (size_t i = 0; i < ag->tool_exclude_count; ) {
                        if (strcmp(ag->tool_exclude[i], nm) == 0) {
                            free(ag->tool_exclude[i]);
                            ag->tool_exclude[i] = ag->tool_exclude[--ag->tool_exclude_count];
                        } else i++;
                    }
                    if (ag->tool_allow_count > 0) push_str_arr(&ag->tool_allow, &ag->tool_allow_count, nm);
                }
            } else if (tok[0] == '-') {
                if (tok[1]) push_str_arr(&ag->tool_exclude, &ag->tool_exclude_count, tok + 1);
            } else if (tok[0]) {
                push_str_arr(&ag->tool_allow, &ag->tool_allow_count, tok);
            }
            if (!comma) break;
            p = comma + 1;
        }
        free(copy);
    }

    if (exclude_spec && exclude_spec[0]) {
        char *copy = pi_strdup(exclude_spec);
        char *p = copy;
        while (*p) {
            char *comma = strchr(p, ',');
            if (comma) *comma = '\0';
            char *tok = pi_trim_inplace(p);
            if (tok[0]) push_str_arr(&ag->tool_exclude, &ag->tool_exclude_count, tok);
            if (!comma) break;
            p = comma + 1;
        }
        free(copy);
    }
    return true;
}

void pi_agent_set_model_cycle(PiAgent *ag, const char *patterns_csv) {
    if (!ag) return;
    free_str_arr(ag->model_cycle_patterns, ag->model_cycle_pattern_count);
    ag->model_cycle_patterns = NULL;
    ag->model_cycle_pattern_count = 0;
    if (!patterns_csv || !patterns_csv[0]) return;
    char *copy = pi_strdup(patterns_csv);
    char *p = copy;
    while (*p) {
        char *comma = strchr(p, ',');
        if (comma) *comma = '\0';
        char *tok = pi_trim_inplace(p);
        if (tok[0]) push_str_arr(&ag->model_cycle_patterns, &ag->model_cycle_pattern_count, tok);
        if (!comma) break;
        p = comma + 1;
    }
    free(copy);
}

bool pi_agent_set_mode(PiAgent *ag, const char *mode_name) {
    if (!ag || !mode_name || !mode_name[0]) return false;
    if (pi_strcasecmp(mode_name, "default") != 0 &&
        pi_strcasecmp(mode_name, "plan") != 0 &&
        pi_strcasecmp(mode_name, "review") != 0 &&
        pi_strcasecmp(mode_name, "fast") != 0) {
        return false;
    }
    snprintf(ag->mode_name, sizeof(ag->mode_name), "%s", mode_name);
    for (char *q = ag->mode_name; *q; q++) {
        if (*q >= 'A' && *q <= 'Z') *q = (char)(*q - 'A' + 'a');
    }
    if (strcmp(ag->mode_name, "fast") == 0 && ag->thinking != PI_THINK_OFF) {
        const char *prev_tl = pi_thinking_name(ag->thinking);
        ag->thinking = PI_THINK_OFF;
        pi_js_ext_fire_thinking_select(&ag->js_ext, "off", prev_tl);
    }
    pi_agent_refresh_system(ag);
    return true;
}

bool pi_agent_tool_allowed(const PiAgent *ag, const char *name) {
    if (!ag || !name || !name[0]) return false;
    if (ag->no_tools) return false;
    if (ag->no_builtin_tools && is_builtin_tool_name(name)) return false;
    if ((strcmp(ag->mode_name, "plan") == 0 || strcmp(ag->mode_name, "review") == 0) &&
        !is_readonly_tool_name(name) &&
        !pi_ext_tool_is_readonly(&ag->ext, name) &&
        !pi_js_ext_tool_is_readonly(&ag->js_ext, name)) {
        return false;
    }
    if (ag->tool_allow_count > 0) {
        bool matched = false;
        for (size_t i = 0; i < ag->tool_allow_count; i++) {
            if (strcmp(ag->tool_allow[i], name) == 0 || pi_glob_match(ag->tool_allow[i], name)) {
                matched = true;
                break;
            }
        }
        if (!matched) return false;
    }
    for (size_t i = 0; i < ag->tool_exclude_count; i++) {
        if (strcmp(ag->tool_exclude[i], name) == 0 || pi_glob_match(ag->tool_exclude[i], name)) {
            return false;
        }
    }
    return true;
}

void pi_agent_refresh_system(PiAgent *ag) {
    free(ag->system_prompt);
    PiContextOptions copts;
    memset(&copts, 0, sizeof(copts));
    copts.system_prompt_override = ag->system_prompt_override;
    copts.append_prompts = (const char *const *)ag->append_system_prompts;
    copts.append_prompt_count = ag->append_system_prompt_count;
    copts.extra_skills = (const char *const *)ag->extra_skills;
    copts.extra_skill_count = ag->extra_skill_count;
    copts.no_skills = ag->no_skills;
    copts.no_context_files = ag->no_context_files;
    copts.agent_mode_note = mode_prompt_note(ag->mode_name);
    char model_buf[320];
    model_buf[0] = '\0';
    if (ag->model && ag->model->provider && ag->model->id) {
        snprintf(model_buf, sizeof(model_buf), "%s/%s", ag->model->provider, ag->model->id);
        copts.model_label = model_buf;
    }

    char *base = pi_context_build_system_prompt_ex(pi_agent_effective_cwd(ag), &ag->ext, &copts);
    if (ag->goal.active) {
        StrBuf sb;
        sb_init(&sb);
        sb_puts(&sb, base ? base : "");
        pi_goal_format_prompt(&ag->goal, &sb);
        free(base);
        ag->system_prompt = sb_take(&sb);
    } else {
        ag->system_prompt = base;
    }
}

void pi_agent_load_mcp(PiAgent *ag, bool disabled) {
    if (!ag) return;
    ag->no_mcp = disabled;
    pi_mcp_load_and_connect(&ag->mcp, ag->cwd, disabled);
    pi_js_ext_fire_lifecycle_event(&ag->js_ext, "mcp_servers_change", disabled ? "disabled" : "loaded");
}

static const char *js_host_get_cwd(void *ud) { PiAgent *ag = (PiAgent *)ud; return ag ? ag->cwd : ""; }
static const char *js_host_get_model(void *ud) { PiAgent *ag = (PiAgent *)ud; return (ag && ag->model) ? ag->model->id : ""; }
static const char *js_host_get_provider(void *ud) { PiAgent *ag = (PiAgent *)ud; return (ag && ag->model) ? ag->model->provider : ""; }
static const char *js_host_get_session_id(void *ud) { PiAgent *ag = (PiAgent *)ud; return (ag && ag->session.session_id) ? ag->session.session_id : ""; }
static const char *js_host_get_session_name(void *ud) { PiAgent *ag = (PiAgent *)ud; return (ag && ag->session.name) ? ag->session.name : ""; }
static void js_host_set_session_name(const char *nm, void *ud) {
    PiAgent *ag = (PiAgent *)ud;
    if (ag && pi_session_set_name(&ag->session, nm)) {
        pi_js_ext_fire_session_event(&ag->js_ext, "session_info_changed", nm ? nm : "");
    }
}
static bool js_host_append_custom(const char *ctype, const char *data_json, void *ud) {
    PiAgent *ag = (PiAgent *)ud;
    if (!ag) return false;
    if (ag->session.persistent && !ag->session.path && ag->model) (void)pi_session_create(&ag->session, ag->model->id);
    return pi_session_append_custom(&ag->session, ctype, data_json);
}
static const char *js_host_get_thinking(void *ud) { PiAgent *ag = (PiAgent *)ud; return ag ? pi_thinking_name(ag->thinking) : "off"; }
static bool js_host_set_thinking(const char *lvl, void *ud) {
    PiAgent *ag = (PiAgent *)ud;
    if (!ag) return false;
    PiThinkingLevel tl = ag->thinking;
    if (!pi_parse_thinking(lvl, &tl)) return false;
    const char *prev = pi_thinking_name(ag->thinking);
    ag->thinking = tl;
    if (strcmp(prev, pi_thinking_name(tl)) != 0) {
        pi_js_ext_fire_thinking_select(&ag->js_ext, pi_thinking_name(tl), prev);
    }
    return true;
}
static void js_host_notify(const char *level, const char *msg, void *ud) {
    PiAgent *ag = (PiAgent *)ud;
    if (ag && ag->ext.ctx.notify) ag->ext.ctx.notify(level, msg, ag->ext.ctx.host_ctx);
}
static bool js_host_confirm(const char *title, const char *question, void *ud) {
    PiAgent *ag = (PiAgent *)ud;
    if (ag && ag->ext.ctx.confirm) return ag->ext.ctx.confirm(title, question, ag->ext.ctx.host_ctx);
    return false;
}
static char *js_host_ask(const char *question_json, void *ud) {
    PiAgent *ag = (PiAgent *)ud;
    if (ag && ag->ext.ctx.ask) return ag->ext.ctx.ask(question_json, ag->ext.ctx.host_ctx);
    return NULL;
}
static char *js_host_list_tools_json(void *ud) {
    PiAgent *ag = (PiAgent *)ud;
    if (!ag) return pi_strdup("[]");
    size_t n = 0;
    PiToolDef *defs = pi_agent_build_tools(ag, &n);
    StrBuf sb; sb_init(&sb);
    sb_putc(&sb, '[');
    for (size_t i = 0; i < n; i++) {
        if (i > 0) sb_putc(&sb, ',');
        sb_puts(&sb, "{\"name\":");
        json_write_escaped(&sb, defs[i].name ? defs[i].name : "");
        sb_puts(&sb, ",\"description\":");
        json_write_escaped(&sb, defs[i].description ? defs[i].description : "");
        sb_putc(&sb, '}');
    }
    sb_putc(&sb, ']');
    pi_tools_free_defs(defs);
    return sb_take(&sb);
}
static char *js_host_list_commands_json(void *ud) {
    PiAgent *ag = (PiAgent *)ud;
    if (!ag) return pi_strdup("[]");
    StrBuf sb; sb_init(&sb);
    sb_putc(&sb, '[');
    bool first = true;
    for (size_t i = 0; i < ag->ext.command_count; i++) {
        if (!first) sb_putc(&sb, ',');
        first = false;
        sb_puts(&sb, "{\"name\":");
        json_write_escaped(&sb, ag->ext.commands[i].name ? ag->ext.commands[i].name : "");
        sb_puts(&sb, ",\"description\":");
        json_write_escaped(&sb, ag->ext.commands[i].description ? ag->ext.commands[i].description : "");
        sb_puts(&sb, ",\"source\":\"extension\"}");
    }
    for (size_t i = 0; i < ag->js_ext.cmd_count; i++) {
        if (!first) sb_putc(&sb, ',');
        first = false;
        sb_puts(&sb, "{\"name\":");
        json_write_escaped(&sb, ag->js_ext.commands[i].name ? ag->js_ext.commands[i].name : "");
        sb_puts(&sb, ",\"description\":");
        json_write_escaped(&sb, ag->js_ext.commands[i].description ? ag->js_ext.commands[i].description : "");
        sb_puts(&sb, ",\"source\":\"extension\"}");
    }
    for (size_t i = 0; i < ag->templates.count; i++) {
        if (!first) sb_putc(&sb, ',');
        first = false;
        sb_puts(&sb, "{\"name\":");
        json_write_escaped(&sb, ag->templates.items[i].name ? ag->templates.items[i].name : "");
        sb_puts(&sb, ",\"description\":");
        json_write_escaped(&sb, ag->templates.items[i].description ? ag->templates.items[i].description : "");
        sb_puts(&sb, ",\"source\":\"template\"}");
    }
    sb_putc(&sb, ']');
    return sb_take(&sb);
}

static void js_host_get_usage(int64_t *in_tok, int64_t *out_tok, int64_t *cache_read, int64_t *cache_write, void *ud) {
    PiAgent *ag = (PiAgent *)ud;
    if (!ag) {
        if (in_tok) *in_tok = 0;
        if (out_tok) *out_tok = 0;
        if (cache_read) *cache_read = 0;
        if (cache_write) *cache_write = 0;
        return;
    }
    if (in_tok) *in_tok = ag->session.total_usage.input_tokens;
    if (out_tok) *out_tok = ag->session.total_usage.output_tokens;
    if (cache_read) *cache_read = ag->session.total_usage.cache_read_tokens;
    if (cache_write) *cache_write = ag->session.total_usage.cache_write_tokens;
}

static void js_host_on_ui_change(const char *kind, const char *key, const char *payload_json, void *ud) {
    PiAgent *ag = (PiAgent *)ud;
    if (ag && ag->on_ui_change) ag->on_ui_change(kind, key, payload_json, ag->ui_change_userdata);
}

static char *js_host_call_tool(const char *name, const char *args_json, bool *is_error, void *ud) {
    PiAgent *ag = (PiAgent *)ud;
    if (!ag || !name || !name[0]) {
        if (is_error) *is_error = true;
        return pi_strdup("callTool requires a tool name");
    }
    if (ag->call_tool_depth >= 8) {
        if (is_error) *is_error = true;
        return pi_strdup("pi.callTool recursion depth limit exceeded");
    }
    ag->call_tool_depth++;
    char *res = pi_agent_exec_tool(ag, name, (args_json && args_json[0]) ? args_json : "{}", is_error);
    ag->call_tool_depth--;
    return res;
}

void pi_agent_load_js_ext(PiAgent *ag, const char *const *extra_files, size_t extra_count) {
    if (!ag) return;
    PiJsExtHost host = {
        .userdata = ag,
        .get_cwd = js_host_get_cwd,
        .get_model = js_host_get_model,
        .get_provider = js_host_get_provider,
        .get_session_id = js_host_get_session_id,
        .get_session_name = js_host_get_session_name,
        .set_session_name = js_host_set_session_name,
        .append_custom_entry = js_host_append_custom,
        .get_thinking = js_host_get_thinking,
        .set_thinking = js_host_set_thinking,
        .notify = js_host_notify,
        .confirm = js_host_confirm,
        .ask = js_host_ask,
        .list_tools_json = js_host_list_tools_json,
        .list_commands_json = js_host_list_commands_json,
        .get_usage = js_host_get_usage,
        .on_ui_change = js_host_on_ui_change,
        .call_tool = js_host_call_tool
    };
    pi_js_ext_set_host(&ag->js_ext, &host);
    pi_js_ext_load_dirs_ex(&ag->js_ext, ag->cwd, extra_files, extra_count, ag->no_extensions);
    pi_js_ext_fire_session_start(&ag->js_ext);
}

void pi_agent_load_templates(PiAgent *ag, const char *const *extra_paths, size_t extra_count, bool disabled) {
    if (!ag) return;
    pi_templates_free(&ag->templates);
    pi_templates_init(&ag->templates);
    if (disabled) return;
    size_t pn = 0;
    char **pdirs = pi_packages_dirs(ag->cwd, &pn);
    pi_templates_load(&ag->templates, ag->cwd, extra_paths, extra_count, (const char *const *)pdirs, pn, false);
    pi_packages_free_dirs(pdirs, pn);
    pi_js_ext_fire_lifecycle_event(&ag->js_ext, "resources_discover", ag->cwd ? ag->cwd : "");
}

static const PiToolDef kGoalTools[] = {
    {
        "goal_update",
        "Update the active goal checklist or notes (add, done, undone, note, status).",
        "{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\",\"enum\":[\"add\",\"done\",\"undone\",\"note\",\"status\"]},\"text\":{\"type\":\"string\"},\"id\":{\"type\":\"integer\"}},\"required\":[\"action\"]}"
    },
    {
        "goal_complete",
        "Mark the active goal as completed with a short verification summary.",
        "{\"type\":\"object\",\"properties\":{\"summary\":{\"type\":\"string\"}}}"
    }
};

static const PiToolDef kMcpResourceTools[] = {
    {
        "mcp_list_resources",
        "List available MCP resources exposed by connected MCP servers.",
        "{\"type\":\"object\",\"properties\":{}}"
    },
    {
        "mcp_read_resource",
        "Read an MCP resource by URI from a connected MCP server.",
        "{\"type\":\"object\",\"properties\":{\"uri\":{\"type\":\"string\"}},\"required\":[\"uri\"]}"
    }
};

PiToolDef *pi_agent_build_tools(const PiAgent *ag, size_t *out_count) {
    if (ag && ag->no_tools) {
        if (out_count) *out_count = 0;
        return NULL;
    }
    size_t base_n = 0;
    PiToolDef *base = pi_tools_build_defs(ag ? &ag->ext : NULL, &base_n);
    size_t js_n = ag ? ag->js_ext.tool_count : 0;
    size_t mcp_n = ag ? ag->mcp.tool_count : 0;
    size_t mcp_res_n = (ag && ag->mcp.resource_count > 0) ? 2 : 0;
    size_t goal_n = (ag && ag->goal.active) ? 2 : 0;
    size_t total = base_n + js_n + mcp_n + mcp_res_n + goal_n;

    PiToolDef *defs = (PiToolDef *)calloc(total ? total : 1, sizeof(PiToolDef));
    if (!defs) {
        pi_tools_free_defs(base);
        if (out_count) *out_count = 0;
        return NULL;
    }
    size_t idx = 0;
    for (size_t i = 0; i < base_n; i++) {
        if (!ag || pi_agent_tool_allowed(ag, base[i].name)) defs[idx++] = base[i];
    }
    pi_tools_free_defs(base);
    if (ag) {
        for (size_t i = 0; i < js_n; i++) {
            if (!pi_agent_tool_allowed(ag, ag->js_ext.tools[i].name)) continue;
            defs[idx].name = ag->js_ext.tools[i].name;
            defs[idx].description = ag->js_ext.tools[i].description;
            defs[idx].parameters_json_schema = ag->js_ext.tools[i].params_schema;
            idx++;
        }
        for (size_t i = 0; i < mcp_n; i++) {
            if (!pi_agent_tool_allowed(ag, ag->mcp.tools[i].full_name)) continue;
            defs[idx].name = ag->mcp.tools[i].full_name;
            defs[idx].description = ag->mcp.tools[i].description;
            defs[idx].parameters_json_schema = ag->mcp.tools[i].input_schema;
            idx++;
        }
        if (mcp_res_n > 0) {
            if (pi_agent_tool_allowed(ag, kMcpResourceTools[0].name)) defs[idx++] = kMcpResourceTools[0];
            if (pi_agent_tool_allowed(ag, kMcpResourceTools[1].name)) defs[idx++] = kMcpResourceTools[1];
        }
        if (goal_n > 0) {
            if (pi_agent_tool_allowed(ag, kGoalTools[0].name)) defs[idx++] = kGoalTools[0];
            if (pi_agent_tool_allowed(ag, kGoalTools[1].name)) defs[idx++] = kGoalTools[1];
        }
    }
    if (out_count) *out_count = idx;
    return defs;
}

typedef struct CmBridgeCtx {
    PiAgent *ag;
} CmBridgeCtx;

static char *cm_tool_bridge(const char *tool_name, const char *args_json, void *userdata, bool *is_error) {
    CmBridgeCtx *bc = (CmBridgeCtx *)userdata;
    if (!bc || !bc->ag || !tool_name) {
        if (is_error) *is_error = true;
        return pi_strdup("agent unavailable");
    }
    char *t_block = NULL;
    StrBuf t_inj;
    sb_init(&t_inj);
    if (!pi_ext_fire_tool_call(&bc->ag->ext, tool_name, args_json, &t_block, &t_inj) ||
        !pi_js_ext_fire_tool_call(&bc->ag->js_ext, tool_name, args_json, &t_block, &t_inj)) {
        sb_free(&t_inj);
        if (is_error) *is_error = true;
        return t_block ? t_block : pi_strdup("blocked by extension");
    }
    free(t_block);
    pi_js_ext_fire_tool_exec_event(&bc->ag->js_ext, "tool_execution_start", tool_name, args_json, false);
    char *res = pi_agent_exec_tool(bc->ag, tool_name, args_json, is_error);
    pi_js_ext_fire_tool_exec_event(&bc->ag->js_ext, "tool_execution_end", tool_name, res, is_error ? *is_error : false);
    if (t_inj.len > 0) {
        StrBuf merged;
        sb_init(&merged);
        sb_puts(&merged, res ? res : "");
        sb_putc(&merged, '\n');
        sb_puts(&merged, t_inj.data);
        free(res);
        res = sb_take(&merged);
    }
    sb_free(&t_inj);
    pi_ext_fire_tool_result(&bc->ag->ext, tool_name, res, is_error ? *is_error : false);
    bool cm_err = is_error ? *is_error : false;
    pi_js_ext_fire_tool_result(&bc->ag->js_ext, tool_name, &res, &cm_err);
    if (is_error) *is_error = cm_err;
    return res;
}

void pi_agent_reset_tool_filters(PiAgent *ag) {
    if (!ag) return;
    free_str_arr(ag->tool_allow, ag->tool_allow_count);
    ag->tool_allow = NULL;
    ag->tool_allow_count = 0;
    free_str_arr(ag->tool_exclude, ag->tool_exclude_count);
    ag->tool_exclude = NULL;
    ag->tool_exclude_count = 0;
    ag->no_tools = false;
    ag->no_builtin_tools = false;
}

void pi_agent_set_system_prompt(PiAgent *ag, const char *override_prompt, const char *append_prompt) {
    if (!ag) return;
    if (override_prompt) {
        free(ag->system_prompt_override);
        ag->system_prompt_override = override_prompt[0] ? pi_strdup(override_prompt) : NULL;
    }
    if (append_prompt) {
        free_str_arr(ag->append_system_prompts, ag->append_system_prompt_count);
        ag->append_system_prompts = NULL;
        ag->append_system_prompt_count = 0;
        if (append_prompt[0]) push_str_arr(&ag->append_system_prompts, &ag->append_system_prompt_count, append_prompt);
    }
    pi_agent_refresh_system(ag);
}

static void emit_state_event(const PiAgent *ag, const char *kind, const char *payload_json) {
    if (!ag || !kind || !ag->active_events || !ag->active_events->on_state_event) return;
    ag->active_events->on_state_event(kind, payload_json ? payload_json : "{}", ag->active_events->userdata);
}

char *pi_agent_workspace_json(const PiAgent *ag) {
    if (!ag) return pi_strdup("{}");
    const PiTaskCheckpoint *cp = &ag->session.checkpoint;
    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"cwd\":");
    json_write_escaped(&sb, ag->cwd ? ag->cwd : "");
    sb_puts(&sb, ",\"launch_cwd\":");
    json_write_escaped(&sb, (cp->launch_cwd && cp->launch_cwd[0]) ? cp->launch_cwd : (ag->cwd ? ag->cwd : ""));
    sb_puts(&sb, ",\"active_worktree\":");
    json_write_escaped(&sb, (cp->active_worktree && cp->active_worktree[0]) ? cp->active_worktree : (ag->cwd ? ag->cwd : ""));
    sb_puts(&sb, ",\"branch\":");
    json_write_escaped(&sb, cp->active_branch ? cp->active_branch : "");
    sb_printf(&sb, ",\"workspace_missing\":%s}", ag->workspace_missing ? "true" : "false");
    return sb_take(&sb);
}

char *pi_agent_steps_json(const PiAgent *ag) {
    if (!ag) return pi_strdup("{\"source\":\"goal\",\"active\":false,\"done\":0,\"total\":0,\"steps\":[]}");
    const PiGoalState *g = &ag->goal;
    int done_cnt = 0;
    int first_undone = -1;
    for (int i = 0; i < g->item_count; i++) {
        if (g->items[i].done) done_cnt++;
        else if (first_undone < 0) first_undone = i;
    }
    StrBuf sb; sb_init(&sb);
    sb_printf(&sb, "{\"source\":\"goal\",\"active\":%s,\"objective\":", g->active ? "true" : "false");
    json_write_escaped(&sb, g->objective ? g->objective : "");
    sb_printf(&sb, ",\"done\":%d,\"total\":%d,\"steps\":[", done_cnt, g->item_count);
    for (int i = 0; i < g->item_count; i++) {
        if (i > 0) sb_putc(&sb, ',');
        const char *st = g->items[i].done ? "done" : (i == first_undone ? "in_progress" : "pending");
        sb_printf(&sb, "{\"id\":%d,\"text\":", g->items[i].id);
        json_write_escaped(&sb, g->items[i].text ? g->items[i].text : "");
        sb_printf(&sb, ",\"status\":\"%s\"}", st);
    }
    sb_puts(&sb, "]}");
    return sb_take(&sb);
}

char *pi_agent_bg_jobs_json(void) {
    PiBgJobSnapshot snaps[16];
    size_t n = pi_bg_jobs_snapshot(snaps, 16);
    size_t running = 0;
    for (size_t i = 0; i < n; i++) if (snaps[i].running) running++;
    StrBuf sb; sb_init(&sb);
    sb_printf(&sb, "{\"count\":%zu,\"running\":%zu,\"jobs\":[", n, running);
    for (size_t i = 0; i < n; i++) {
        const PiBgJobSnapshot *jb = &snaps[i];
        if (i > 0) sb_putc(&sb, ',');
        sb_puts(&sb, "{\"id\":");
        json_write_escaped(&sb, jb->id);
        sb_printf(&sb, ",\"pid\":%ld,\"started_ms\":%lld,\"running\":%s,\"exit_code\":%d,\"cwd\":",
            jb->pid, (long long)jb->started_ms, jb->running ? "true" : "false", jb->exit_code);
        json_write_escaped(&sb, jb->cwd);
        sb_puts(&sb, ",\"cmd\":");
        json_write_escaped(&sb, jb->cmd);
        sb_puts(&sb, ",\"log_path\":");
        json_write_escaped(&sb, jb->log_path);
        sb_puts(&sb, ",\"git_rev\":");
        json_write_escaped(&sb, jb->git_rev);
        sb_putc(&sb, '}');
    }
    sb_puts(&sb, "]}");
    return sb_take(&sb);
}

bool pi_agent_set_cwd(PiAgent *ag, const char *new_cwd, char *err_buf, size_t err_cap) {
    if (!ag || !new_cwd || !new_cwd[0]) {
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "missing cwd path");
        return false;
    }
    if (!pi_is_dir(new_cwd)) {
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "directory does not exist: %s", new_cwd);
        return false;
    }
    char resolved_cwd[PATH_MAX] = {0};
    (void)pi_context_canonical_path(new_cwd, resolved_cwd, sizeof(resolved_cwd));
    const char *use_cwd = resolved_cwd[0] ? resolved_cwd : new_cwd;
    free(ag->cwd);
    ag->cwd = pi_strdup(use_cwd);
    free(ag->session.cwd);
    ag->session.cwd = pi_strdup(use_cwd);
    ag->ext.ctx.cwd = ag->cwd;
    ag->workspace_missing = false;
    free(ag->missing_worktree_path);
    ag->missing_worktree_path = NULL;
    char branch[128] = {0};
    char head[32] = {0};
    detect_git_branch(use_cwd, branch, sizeof(branch));
    detect_git_head_short(use_cwd, head, sizeof(head));
    pi_session_checkpoint_set_workspace(&ag->session, use_cwd, branch);
    pi_session_checkpoint_set_head(&ag->session, head);
    pi_session_checkpoint_mark_test_stale(&ag->session);
    (void)pi_session_checkpoint_save(&ag->session);
    pi_acp_close(&ag->acp);
    pi_agent_refresh_system(ag);
    {
        char *cj = pi_agent_capabilities_json(ag);
        emit_state_event(ag, "capabilities_changed", cj);
        free(cj);
        char *wj = pi_agent_workspace_json(ag);
        emit_state_event(ag, "workspace_changed", wj);
        free(wj);
    }
    return true;
}

bool pi_agent_apply_session_workspace(PiAgent *ag, StrBuf *warn_out) {
    if (!ag) return false;
    const PiTaskCheckpoint *cp = &ag->session.checkpoint;
    for (size_t i = 0; i < cp->bg_job_count; i++) {
        const PiSessionBgJob *jb = &cp->bg_jobs[i];
        pi_bg_jobs_restore_one(jb->id, jb->pid, jb->cwd, jb->cmd, jb->log_path,
            jb->git_rev, jb->started_ms, jb->running, jb->exit_code);
    }
    if (!cp->active_worktree || !cp->active_worktree[0]) {
        return true;
    }
    if (pi_is_dir(cp->active_worktree)) {
        char *target = pi_strdup(cp->active_worktree);
        bool ok = pi_agent_set_cwd(ag, target, NULL, 0);
        free(target);
        return ok;
    }
    ag->workspace_missing = true;
    free(ag->missing_worktree_path);
    ag->missing_worktree_path = pi_strdup(cp->active_worktree);
    if (warn_out) {
        sb_printf(warn_out,
            "warning: saved active_worktree '%s' no longer exists. Refusing to silently switch writes to '%s'. Ask the user or run /cwd <dir>.",
            cp->active_worktree, ag->cwd ? ag->cwd : ".");
    }
    pi_agent_refresh_system(ag);
    {
        char *wj = pi_agent_workspace_json(ag);
        emit_state_event(ag, "workspace_changed", wj);
        free(wj);
    }
    return false;
}

static bool agent_confirm_tool(PiAgent *ag, const char *name, const char *args_json) {
    if (!ag || !ag->require_approve || !ag->ext.ctx.confirm) {
        return true;
    }
    if (is_readonly_tool_name(name) ||
        pi_ext_tool_is_readonly(&ag->ext, name) ||
        pi_js_ext_tool_is_readonly(&ag->js_ext, name)) {
        return true;
    }
    StrBuf q; sb_init(&q);
    sb_printf(&q, "Allow %s with %s?", name, args_json ? args_json : "{}");
    if (q.len > 400) {
        size_t cut = 400;
        while (cut > 0 && ((unsigned char)q.data[cut] & 0xC0) == 0x80) cut--;
        q.data[cut] = '\0';
        q.len = cut;
        sb_puts(&q, "...");
    }
    PiAgent *target = ag->root_ag ? ag->root_ag : ag;
    target->pending_approval_tool = name;
    target->pending_approval_args = args_json;
    bool ok = ag->ext.ctx.confirm("Tool Approval", q.data, ag->ext.ctx.host_ctx);
    target->pending_approval_tool = NULL;
    target->pending_approval_args = NULL;
    sb_free(&q);
    return ok;
}

char *pi_agent_exec_tool(PiAgent *ag, const char *name, const char *args_json, bool *is_error) {
    if (!ag || !name) {
        if (is_error) *is_error = true;
        return pi_strdup("missing tool name");
    }
    if (!pi_agent_tool_allowed(ag, name)) {
        if (is_error) *is_error = true;
        StrBuf msg; sb_init(&msg);
        sb_printf(&msg, "tool '%s' is disabled by current mode (%s) or tool filter", name, ag->mode_name[0] ? ag->mode_name : "default");
        return sb_take(&msg);
    }
    if (!agent_confirm_tool(ag, name, args_json)) {
        if (is_error) *is_error = true;
        return pi_strdup("tool call denied by user");
    }
    if (ag->workspace_missing && (strcmp(name, "write") == 0 || strcmp(name, "edit") == 0)) {
        if (is_error) *is_error = true;
        StrBuf em; sb_init(&em);
        sb_printf(&em,
            "error: saved active_worktree '%s' is missing. Ask the user for confirmation or switch workspace via /cwd <dir> before writing files.",
            ag->missing_worktree_path ? ag->missing_worktree_path : "(unknown)");
        return sb_take(&em);
    }
    if (strcmp(name, "codemode") == 0) {
        size_t tcount = 0;
        PiToolDef *tdefs = pi_agent_build_tools(ag, &tcount);
        CmBridgeCtx bc = { .ag = ag };
        PiCodeModeHost host = {
            .call_tool = cm_tool_bridge,
            .tool_userdata = &bc,
            .tools = tdefs,
            .tool_count = tcount,
            .store = &ag->cm_store,
            .abort_flag = agent_abort_ptr(ag)
        };
        char *res = pi_codemode_exec(args_json, &host, is_error);
        pi_tools_free_defs(tdefs);
        return res;
    }
    if (strcmp(name, "subagent") == 0) {
        return pi_subagent_exec(ag, args_json, is_error);
    }
    if (strcmp(name, "bash") == 0) {
        return pi_tool_bash_ex(ag->cwd, args_json, ag->offload_mode[0] ? ag->offload_mode : NULL, agent_abort_ptr(ag), is_error);
    }
    if (pi_goal_is_tool(&ag->goal, name)) {
        char *res = pi_goal_exec_tool(&ag->goal, name, args_json, is_error);
        pi_agent_refresh_system(ag);
        return res;
    }
    if (strcmp(name, "mcp_list_resources") == 0) {
        return pi_mcp_list_resources_text(&ag->mcp);
    }
    if (strcmp(name, "mcp_read_resource") == 0) {
        char jerr[128];
        JsonVal *v = json_parse(args_json ? args_json : "{}", jerr, sizeof(jerr));
        const char *uri = json_get_str(v, "uri", NULL);
        char *res = pi_mcp_read_resource(&ag->mcp, uri, is_error);
        json_free(v);
        return res;
    }
    if (pi_mcp_has_tool(&ag->mcp, name)) {
        return pi_mcp_call_tool(&ag->mcp, name, args_json, is_error);
    }
    if (pi_js_ext_has_tool(&ag->js_ext, name)) {
        return pi_js_ext_exec_tool(&ag->js_ext, name, args_json, is_error);
    }
    {
        char *res = pi_tools_execute(ag->cwd, &ag->ext, name, args_json, agent_abort_ptr(ag), is_error);
        if ((!is_error || !*is_error) &&
            (strcmp(name, "write") == 0 || strcmp(name, "edit") == 0) &&
            ag->session.checkpoint.active_worktree && ag->session.checkpoint.active_worktree[0]) {
            char jerr[64];
            JsonVal *pv = json_parse(args_json ? args_json : "{}", jerr, sizeof(jerr));
            const char *tpath = pv ? json_get_str(pv, "path", NULL) : NULL;
            if (tpath && tpath[0]) {
                char *full = pi_path_resolve(ag->cwd, tpath);
                char wtr[PATH_MAX] = {0};
                char fpr[PATH_MAX] = {0};
                const char *wt_c = realpath(ag->session.checkpoint.active_worktree, wtr) ? wtr : ag->session.checkpoint.active_worktree;
                char *fp_c = NULL;
                if (full && realpath(full, fpr)) {
                    fp_c = pi_strdup(fpr);
                } else if (full) {
                    char *sl = strrchr(full, '/');
                    if (sl && sl > full) {
                        *sl = '\0';
                        if (realpath(full, fpr)) fp_c = pi_path_join(fpr, sl + 1);
                        *sl = '/';
                    }
                    if (!fp_c) fp_c = pi_strdup(full);
                }
                size_t wl = strlen(wt_c);
                bool inside = fp_c && pi_starts_with(fp_c, wt_c) && (fp_c[wl] == '\0' || fp_c[wl] == '/');
                if (!inside && res) {
                    StrBuf wb; sb_init(&wb);
                    sb_puts(&wb, res);
                    sb_printf(&wb, "\n[pi-c workspace warning] Edited path is outside active_worktree '%s'. Confirm checkout target.",
                        ag->session.checkpoint.active_worktree);
                    free(res);
                    res = sb_take(&wb);
                }
                free(fp_c);
                free(full);
            }
            json_free(pv);
        }
        return res;
    }
}

void pi_agent_init(
    PiAgent *ag,
    const char *cwd,
    const PiModelInfo *model,
    const char *api_key_override,
    PiThinkingLevel thinking,
    bool persistent,
    bool interactive
) {
    memset(ag, 0, sizeof(*ag));
    ag->abort_ptr = &ag->abort_flag;
    ag->cwd = pi_strdup(cwd ? cwd : ".");
    ag->model = model;
    ag->thinking = thinking;
    ag->max_turns = interactive ? 0 : 64;
    {
        const char *mcost = getenv("PI_MAX_COST");
        if (mcost && mcost[0]) {
            double v = atof(mcost);
            if (v > 0.0) ag->max_cost_usd = v;
        }
        const char *off = getenv("PI_OFFLOAD");
        if (off && off[0]) {
            snprintf(ag->offload_mode, sizeof(ag->offload_mode), "%s", off);
        }
    }
    {
        char *aff = pi_rand_id();
        if (aff) {
            snprintf(ag->session_affinity, sizeof(ag->session_affinity), "%s", aff);
            free(aff);
        } else {
            ag->session_affinity[0] = '\0';
        }
    }
    snprintf(ag->mode_name, sizeof(ag->mode_name), "default");
    {
        const char *wp = getenv("PI_WORKTREE_POLICY");
        if (wp && wp[0] && pi_agent_set_worktree_policy(ag, wp)) {
            /* policy applied from env */
        } else {
            snprintf(ag->worktree_policy, sizeof(ag->worktree_policy), "ask");
        }
    }
    if (pi_ext_is_lean_mode()) {
        ag->offload_mode[0] = '\0';
    }
    ag->bg_event_cursor = pi_bg_jobs_latest_seq();
    {
        const char *tel = getenv("PI_TELEMETRY");
        const char *notel = getenv("PI_NO_TELEMETRY");
        bool off = (tel && (strcmp(tel, "0") == 0 || strcmp(tel, "false") == 0 || strcmp(tel, "off") == 0)) ||
                   (notel && (strcmp(notel, "1") == 0 || strcmp(notel, "true") == 0));
        ag->metrics.enabled = !off;
        if (ag->metrics.enabled) ag->metrics.started_ms = pi_now_ms();
    }
    pi_templates_init(&ag->templates);
    ag->api_key_override = (api_key_override && api_key_override[0]) ? pi_strdup(api_key_override) : NULL;
    if (model) {
        ag->api_key = pi_get_api_key(model->provider, ag->api_key_override);
        ag->base_url = pi_get_base_url(model);
        ag->ext.ctx.model = model->id;
        ag->ext.ctx.provider = model->provider;
    }
    pi_session_init(&ag->session, ag->cwd, persistent);
    pi_session_checkpoint_set_launch_cwd(&ag->session, ag->cwd);
    {
        char init_wt[PATH_MAX] = {0}, init_br[128] = {0}, init_hd[32] = {0};
        if (detect_git_toplevel(ag->cwd, init_wt, sizeof(init_wt))) {
            detect_git_branch(init_wt, init_br, sizeof(init_br));
            detect_git_head_short(init_wt, init_hd, sizeof(init_hd));
            pi_session_checkpoint_set_workspace(&ag->session, init_wt, init_br);
            pi_session_checkpoint_set_head(&ag->session, init_hd);
        } else {
            pi_session_checkpoint_set_cwd(&ag->session, ag->cwd);
        }
    }
    pi_cm_store_init(&ag->cm_store);
    pi_js_ext_init(&ag->js_ext);
    pi_mcp_init(&ag->mcp);
    pi_goal_init(&ag->goal, ag->cwd);
    pi_goal_load(&ag->goal);
    pi_subagent_log_init(&ag->subagent_log);
    pi_acp_init(&ag->acp);
    pi_ext_runtime_init(&ag->ext, ag->cwd, interactive);
    ag->ext.ctx.abort_flag = agent_abort_ptr(ag);
    if (model) {
        ag->ext.ctx.model = model->id;
        ag->ext.ctx.provider = model->provider;
    }
    pi_ext_load_all(&ag->ext);
    pi_ext_fire_session_start(&ag->ext);
    pi_agent_refresh_system(ag);
}

void pi_agent_free(PiAgent *ag) {
    if (!ag) return;
    if (ag->depth == 0) pi_bg_jobs_cleanup();
    pi_ext_fire_session_shutdown(&ag->ext);
    pi_js_ext_fire_session_shutdown(&ag->js_ext);
    free(ag->cwd);
    free(ag->missing_worktree_path);
    free(ag->drift_target_wt);
    free(ag->drift_decided_wt);
    free(ag->api_key);
    free(ag->api_key_override);
    free(ag->base_url);
    free(ag->system_prompt);
    free(ag->system_prompt_override);
    free_str_arr(ag->append_system_prompts, ag->append_system_prompt_count);
    free_str_arr(ag->extra_skills, ag->extra_skill_count);
    free_str_arr(ag->tool_allow, ag->tool_allow_count);
    free_str_arr(ag->tool_exclude, ag->tool_exclude_count);
    free_str_arr(ag->model_cycle_patterns, ag->model_cycle_pattern_count);
    pi_templates_free(&ag->templates);
    pi_session_free(&ag->session);
    pi_cm_store_free(&ag->cm_store);
    pi_js_ext_free(&ag->js_ext);
    pi_mcp_free(&ag->mcp);
    pi_goal_free(&ag->goal);
    pi_subagent_log_free(&ag->subagent_log);
    pi_acp_close(&ag->acp);
    pi_ext_runtime_free(&ag->ext);
    memset(ag, 0, sizeof(*ag));
}

bool pi_agent_set_model(PiAgent *ag, const char *provider_opt, const char *model_opt, const char *api_key_override, char *err_buf, size_t err_cap) {
    const char *prev_prov = ag->model ? ag->model->provider : "";
    const char *prev_model = ag->model ? ag->model->id : "";
    PiModelInfo custom;
    PiThinkingLevel tl = ag->thinking;
    const PiModelInfo *m = pi_resolve_model(provider_opt, model_opt, api_key_override, &tl, &custom, err_buf, err_cap);
    if (!m) return false;
    if (ag->acp.connected && (m->wire != PI_WIRE_ACP || !ag->acp.provider || strcmp(ag->acp.provider, m->provider) != 0)) {
        pi_acp_close(&ag->acp);
    }
    if (m == &custom) {
        ag->custom_model = custom;
        ag->model = &ag->custom_model;
    } else {
        ag->model = m;
    }
    ag->thinking = tl;
    if (api_key_override && api_key_override[0]) {
        free(ag->api_key_override);
        ag->api_key_override = pi_strdup(api_key_override);
    }
    free(ag->api_key);
    ag->api_key = pi_get_api_key(ag->model->provider, ag->api_key_override);
    free(ag->base_url);
    ag->base_url = pi_get_base_url(ag->model);
    ag->ext.ctx.model = ag->model->id;
    ag->ext.ctx.provider = ag->model->provider;
    pi_agent_refresh_system(ag);
    pi_js_ext_fire_model_select(&ag->js_ext, ag->model->provider, ag->model->id, prev_prov, prev_model);
    {
        char *cj = pi_agent_capabilities_json(ag);
        emit_state_event(ag, "capabilities_changed", cj);
        free(cj);
    }
    return true;
}

typedef struct StreamBridgeCtx {
    PiAgent *ag;
    const PiAgentEvents *ev;
    StrBuf *last_text;
    int64_t turn_start_ms;
    int64_t first_tok_ms;
    int64_t last_tok_ms;
    size_t think_chars;
} StreamBridgeCtx;

static void bridge_raw_event(const char *event, const char *data, void *ud) {
    StreamBridgeCtx *b = (StreamBridgeCtx *)ud;
    if (b && b->ag && b->ag->model) {
        pi_js_ext_fire_provider_stream_event(&b->ag->js_ext, b->ag->model->provider, b->ag->model->id, event, data);
    }
}

static void bridge_text(const char *delta, void *ud) {
    StreamBridgeCtx *b = (StreamBridgeCtx *)ud;
    if (b->first_tok_ms == 0) b->first_tok_ms = pi_now_ms();
    b->last_tok_ms = pi_now_ms();
    if (b->last_text) sb_puts(b->last_text, delta);
    if (b->ev && b->ev->on_text_delta) b->ev->on_text_delta(delta, b->ev->userdata);
}

static void bridge_think(const char *delta, void *ud) {
    StreamBridgeCtx *b = (StreamBridgeCtx *)ud;
    if (b->first_tok_ms == 0) b->first_tok_ms = pi_now_ms();
    b->last_tok_ms = pi_now_ms();
    if (delta) b->think_chars += strlen(delta);
    if (b->ev && b->ev->on_thinking_delta) b->ev->on_thinking_delta(delta, b->ev->userdata);
}

static void bridge_tool_delta(int idx, const char *id, const char *name, const char *args_delta, void *ud) {
    StreamBridgeCtx *b = (StreamBridgeCtx *)ud;
    (void)idx;
    (void)id;
    (void)name;
    (void)args_delta;
    if (!b) return;
    if (b->first_tok_ms == 0) b->first_tok_ms = pi_now_ms();
    b->last_tok_ms = pi_now_ms();
}

static void bridge_done(const PiUsage *usage, const char *stop_reason, void *ud) {
    StreamBridgeCtx *b = (StreamBridgeCtx *)ud;
    if (b->ag) {
        int64_t now = pi_now_ms();
        int64_t elapsed = (b->turn_start_ms > 0 && now >= b->turn_start_ms) ? (now - b->turn_start_ms) : 0;
        int64_t ttft = (b->first_tok_ms > 0 && b->first_tok_ms >= b->turn_start_ms) ? (b->first_tok_ms - b->turn_start_ms) : elapsed;
        int64_t decode_ms = (b->last_tok_ms > b->first_tok_ms)
            ? (b->last_tok_ms - b->first_tok_ms)
            : ((elapsed > ttft) ? (elapsed - ttft) : 0);
        b->ag->last_turn_elapsed_ms = elapsed;
        b->ag->last_turn_ttft_ms = ttft;
        b->ag->last_turn_think_chars = b->think_chars;
        if (usage) {
            if (b->ag->model && b->ag->model->wire == PI_WIRE_ANTHROPIC) {
                b->ag->last_turn_ctx_tokens = usage->input_tokens + usage->cache_read_tokens +
                                              usage->cache_write_tokens + usage->output_tokens;
            } else {
                b->ag->last_turn_ctx_tokens = usage->input_tokens + usage->output_tokens;
            }
        }
        if (usage && usage->output_tokens >= 16 && decode_ms >= 15) {
            b->ag->last_turn_decode_burst = false;
            b->ag->last_turn_tok_per_sec = (double)usage->output_tokens * 1000.0 / (double)decode_ms;
        } else {
            b->ag->last_turn_decode_burst = true;
            b->ag->last_turn_tok_per_sec = (usage && usage->output_tokens > 0 && elapsed > 0)
                ? ((double)usage->output_tokens * 1000.0 / (double)elapsed)
                : 0.0;
        }
    }
    if (b->ev && b->ev->on_turn_end) b->ev->on_turn_end(usage, stop_reason, b->ev->userdata);
}

typedef struct AcpEventBridgeCtx {
    PiAgent *ag;
    const PiAgentEvents *ev;
} AcpEventBridgeCtx;

static void acp_ev_text(const char *d, void *ud) {
    AcpEventBridgeCtx *b = (AcpEventBridgeCtx *)ud;
    if (b->ev && b->ev->on_text_delta) b->ev->on_text_delta(d, b->ev->userdata);
}
static void acp_ev_think(const char *d, void *ud) {
    AcpEventBridgeCtx *b = (AcpEventBridgeCtx *)ud;
    if (b->ev && b->ev->on_thinking_delta) b->ev->on_thinking_delta(d, b->ev->userdata);
}
static void acp_ev_tstart(const char *id, const char *name, const char *args, void *ud) {
    AcpEventBridgeCtx *b = (AcpEventBridgeCtx *)ud;
    if (b->ev && b->ev->on_tool_start) b->ev->on_tool_start(id, name, args, b->ev->userdata);
}
static void acp_ev_tend(const char *id, const char *name, const char *res, bool err, int64_t ms, void *ud) {
    AcpEventBridgeCtx *b = (AcpEventBridgeCtx *)ud;
    if (b->ev && b->ev->on_tool_end) b->ev->on_tool_end(id, name, res, err, ms, b->ev->userdata);
}
static void acp_ev_turn_end(const PiUsage *u, const char *stop, void *ud) {
    AcpEventBridgeCtx *b = (AcpEventBridgeCtx *)ud;
    if (b->ev && b->ev->on_turn_end) b->ev->on_turn_end(u, stop, b->ev->userdata);
}
static void acp_ev_error(const char *m, void *ud) {
    AcpEventBridgeCtx *b = (AcpEventBridgeCtx *)ud;
    if (b->ev && b->ev->on_error) b->ev->on_error(m, b->ev->userdata);
}
static bool acp_confirm_bridge(const char *title, const char *question, void *ud) {
    AcpEventBridgeCtx *b = (AcpEventBridgeCtx *)ud;
    if (!b || !b->ag || !b->ag->ext.ctx.confirm) return false;
    return b->ag->ext.ctx.confirm(title, question, b->ag->ext.ctx.host_ctx);
}

size_t pi_agent_estimate_tokens(const PiAgent *ag) {
    if (!ag) return 0;
    size_t chars = 0;
    size_t imgs = 0;
    for (size_t i = 0; i < ag->session.msg_count; i++) {
        const PiMessage *m = &ag->session.messages[i];
        for (size_t j = 0; j < m->block_count; j++) {
            const PiContentBlock *b = &m->blocks[j];
            if (b->type == PI_BLOCK_IMAGE) {
                imgs++;
            } else {
                if (b->text) chars += strlen(b->text);
                if (b->args_json) chars += strlen(b->args_json);
            }
        }
    }
    return (chars / 4) + (imgs * 1000);
}

bool pi_agent_prompt(PiAgent *ag, const char *user_prompt, const PiAgentEvents *events, StrBuf *final_text_out, StrBuf *err_buf) {
    if (!ag || !ag->model) {
        if (err_buf) sb_puts(err_buf, "no model configured");
        return false;
    }
    if (ag->depth == 0) {
        *agent_abort_ptr(ag) = 0;
    }
    const PiAgentEvents *prev_events = ag->active_events;
    ag->active_events = events;

    if (ag->session.persistent && !ag->session.path) {
        pi_session_create(&ag->session, ag->model->id);
    }

    /* Auto-compact & tool pruning now run at the top of every turn in the main loop. */

    char *input_transformed = NULL;
    bool input_handled = false;
    pi_js_ext_fire_input(&ag->js_ext, user_prompt, &input_transformed, &input_handled);
    if (input_handled) {
        free(input_transformed);
        ag->active_events = prev_events;
        return true;
    }
    const char *eff_prompt = input_transformed ? input_transformed : user_prompt;

    char *block_reason = NULL;
    char *sys_override = NULL;
    StrBuf injected;
    sb_init(&injected);
    if (!pi_ext_fire_before_turn(&ag->ext, eff_prompt, &block_reason, &injected) ||
        !pi_js_ext_fire_before_turn(&ag->js_ext, eff_prompt, &block_reason, &injected, &sys_override)) {
        if (err_buf) sb_puts(err_buf, block_reason ? block_reason : "blocked by extension");
        if (events && events->on_error) events->on_error(block_reason ? block_reason : "blocked by extension", events->userdata);
        free(block_reason);
        free(sys_override);
        free(input_transformed);
        sb_free(&injected);
        ag->active_events = prev_events;
        return false;
    }
    if (sys_override && sys_override[0]) {
        free(ag->system_prompt);
        ag->system_prompt = sys_override;
        sys_override = NULL;
    }
    free(sys_override);
    pi_ext_fire_agent_start(&ag->ext, eff_prompt);
    pi_js_ext_fire_agent_start(&ag->js_ext, eff_prompt);

    StrBuf full_prompt;
    sb_init(&full_prompt);
    sb_puts(&full_prompt, eff_prompt ? eff_prompt : "");
    free(input_transformed);
    if (injected.len > 0) {
        sb_puts(&full_prompt, "\n\n");
        sb_puts(&full_prompt, injected.data);
    }
    sb_free(&injected);

    size_t msg_count_before = ag->session.msg_count;
    pi_js_ext_fire_message_event(&ag->js_ext, "message_start", "user", full_prompt.data);
    PiMessage umsg;
    pi_msg_init(&umsg, PI_ROLE_USER);
    pi_msg_add_text(&umsg, full_prompt.data);
    pi_context_attach_images(ag->cwd, full_prompt.data, NULL, 0, &umsg);
    pi_session_append_msg(&ag->session, &umsg, NULL);
    pi_msg_free(&umsg);
    if (ag->depth == 0 && !ag->session.name_is_manual &&
        (!ag->session.name || !ag->session.name[0] || pi_session_is_trivial_prompt(ag->session.name))) {
        char *auto_title = pi_session_make_title(eff_prompt);
        if (auto_title && auto_title[0] &&
            (!ag->session.name || !ag->session.name[0] || !pi_session_is_trivial_prompt(auto_title))) {
            (void)pi_session_set_auto_name(&ag->session, auto_title);
        }
        free(auto_title);
    }
    pi_js_ext_fire_message_event(&ag->js_ext, "message_end", "user", full_prompt.data);

    if (ag->model->wire == PI_WIRE_ACP) {
        StrBuf call_err;
        sb_init(&call_err);
        if (!pi_acp_connect(&ag->acp, ag->model->provider, ag->cwd, ag->mode_name, !ag->require_approve, &call_err)) {
            if (ag->session.msg_count > msg_count_before) {
                pi_session_rewind(&ag->session, msg_count_before);
            }
            if (err_buf) sb_puts(err_buf, call_err.data);
            if (events && events->on_error) events->on_error(call_err.data, events->userdata);
            sb_free(&call_err);
            sb_free(&full_prompt);
            ag->active_events = prev_events;
            return false;
        }
        (void)pi_acp_set_model(&ag->acp, ag->model->id, NULL);
        if (events && events->on_turn_start) events->on_turn_start(1, events->userdata);

        StrBuf turn_text;
        sb_init(&turn_text);
        PiUsage usage = {0};
        char *stop_reason = NULL;
        AcpEventBridgeCtx abctx = { .ag = ag, .ev = events };
        PiAcpCallbacks acbs = {
            .on_text_delta = acp_ev_text,
            .on_thinking_delta = acp_ev_think,
            .on_tool_start = acp_ev_tstart,
            .on_tool_end = acp_ev_tend,
            .on_turn_end = acp_ev_turn_end,
            .on_error = acp_ev_error,
            .on_confirm = ag->require_approve ? acp_confirm_bridge : NULL,
            .userdata = &abctx
        };
        bool aok = pi_acp_prompt(
            &ag->acp,
            full_prompt.data ? full_prompt.data : "",
            ag->mode_name,
            ag->require_approve,
            &acbs,
            agent_abort_ptr(ag),
            &turn_text,
            &usage,
            &stop_reason,
            &call_err
        );
        sb_free(&full_prompt);
        if (!aok) {
            if (turn_text.len == 0 && ag->session.msg_count > msg_count_before) {
                pi_session_rewind(&ag->session, msg_count_before);
            }
            if (err_buf) sb_puts(err_buf, call_err.data);
            sb_free(&call_err);
            sb_free(&turn_text);
            free(stop_reason);
            ag->active_events = prev_events;
            return false;
        }
        sb_free(&call_err);

        PiMessage amsg;
        pi_msg_init(&amsg, PI_ROLE_ASSISTANT);
        if (turn_text.len > 0) pi_msg_add_text(&amsg, turn_text.data);
        pi_session_append_msg(&ag->session, &amsg, &usage);
        pi_ext_fire_turn_end(&ag->ext, 1, stop_reason ? stop_reason : "stop");
        pi_js_ext_fire_turn_end(&ag->js_ext, 1, stop_reason ? stop_reason : "stop");
        free(stop_reason);
        pi_msg_free(&amsg);

        if (final_text_out) sb_puts(final_text_out, turn_text.data ? turn_text.data : "");
        pi_ext_fire_assistant_done(&ag->ext, turn_text.data ? turn_text.data : "");
        pi_js_ext_fire_assistant_done(&ag->js_ext, turn_text.data ? turn_text.data : "");
        sb_free(&turn_text);
        ag->active_events = prev_events;
        return true;
    }

    sb_free(&full_prompt);
    bool ok = true;
    int goal_nudges = 0;
    int ext_settle_nudges = 0;
    bool settled = false;
    bool budget_warned = false;
    bool time_warned = false;
    int64_t prompt_t0_ms = pi_now_ms();
    ag->hit_timeout = false;
    char *baseline_tree = NULL;
    if (ag->depth == 0 && ag->rollback_on_incomplete) {
        char tbuf[64] = {0};
        if (pi_git_snapshot_tree(ag->cwd, tbuf, sizeof(tbuf))) {
            baseline_tree = pi_strdup(tbuf);
        }
    }
    int auto_compacts = 0;
    int overflow_retries = 0;
    RoCallEntry ro_cache[16];
    size_t ro_cache_count = 0;
    memset(ro_cache, 0, sizeof(ro_cache));
    RoCallEntry loop_cache[16];
    size_t loop_cache_count = 0;
    memset(loop_cache, 0, sizeof(loop_cache));
    LoopHistBuf loop_hist;
    memset(&loop_hist, 0, sizeof(loop_hist));
    const char *loop_mode = getenv("PI_LOOP_DETECTOR");
    bool loop_observe_only = (loop_mode && strcmp(loop_mode, "observe") == 0);
    ag->hit_max_turns = false;
    ag->hit_max_cost = false;
    for (int turn = 1; ag->max_turns <= 0 || turn <= ag->max_turns; turn++) {
        {
            bool job_term = false;
            (void)agent_drain_bg_job_events(ag, true, &job_term);
            if (job_term) loop_hist_clear(&loop_hist);
        }
        if (ag->metrics.enabled) ag->metrics.turns++;
        if (ag->deadline_ms > 0 && pi_now_ms() >= ag->deadline_ms) {
            ag->hit_timeout = true;
            ok = false;
            agent_persist_salvage(ag, prompt_t0_ms);
            break;
        }
        /* Hard cost brake check before issuing another LLM request. */
        if (ag->max_cost_usd > 0.0 && ag->session.total_usage.cost_usd >= ag->max_cost_usd) {
            ag->hit_max_cost = true;
            ok = false;
            char cmsg[160];
            snprintf(cmsg, sizeof(cmsg), "max_cost ($%.4f) reached (spent $%.4f)",
                ag->max_cost_usd, ag->session.total_usage.cost_usd);
            fprintf(stderr, "warning: %s\n", cmsg);
            if (err_buf) {
                if (err_buf->len > 0) sb_putc(err_buf, '\n');
                sb_puts(err_buf, cmsg);
            }
            if (events && events->on_error) events->on_error(cmsg, events->userdata);
            break;
        }
        /* Per-turn context pre-flight: prune old tool outputs at 70%, compact at 85%. */
        if (ag->depth == 0 && ag->model->context_window > 0 && ag->session.msg_count > 6) {
            size_t est = pi_agent_estimate_tokens(ag);
            size_t ctx_toks = (ag->last_turn_ctx_tokens > 0 && (size_t)ag->last_turn_ctx_tokens > est)
                ? (size_t)ag->last_turn_ctx_tokens
                : est;
            size_t prune_lim = (size_t)((int64_t)ag->model->context_window * 70 / 100);
            size_t compact_lim = (size_t)((int64_t)ag->model->context_window * 85 / 100);
            if (ctx_toks > prune_lim) {
                if (pi_agent_prune_tool_outputs(ag, 6, 1500) > 0) {
                    ag->last_turn_ctx_tokens = (int64_t)pi_agent_estimate_tokens(ag);
                    ctx_toks = (size_t)ag->last_turn_ctx_tokens;
                }
            }
            if (ctx_toks > compact_lim && auto_compacts < 3) {
                auto_compacts++;
                size_t before_cnt = ag->session.msg_count;
                StrBuf csum;
                sb_init(&csum);
                if (pi_agent_compact_ex(ag, NULL, &csum)) {
                    size_t kept_approx = ag->session.msg_count > 1 ? ag->session.msg_count - 1 : 0;
                    size_t dropped_approx = before_cnt > kept_approx ? before_cnt - kept_approx : before_cnt;
                    if (events && events->on_compact) {
                        events->on_compact(csum.data ? csum.data : "", dropped_approx, kept_approx, true, events->userdata);
                    }
                }
                sb_free(&csum);
            }
        }

        size_t tool_count = 0;
        PiToolDef *tool_defs = pi_agent_build_tools(ag, &tool_count);
        if (agent_is_aborted(ag)) {
            if (err_buf) sb_puts(err_buf, "aborted");
            ok = false;
            pi_tools_free_defs(tool_defs);
            break;
        }
        if (events && events->on_turn_start) events->on_turn_start(turn, events->userdata);
        pi_ext_fire_turn_start(&ag->ext, turn);
        pi_js_ext_fire_turn_start(&ag->js_ext, turn);

        StrBuf turn_text;
        sb_init(&turn_text);
        char **extra_hdrs = NULL;
        size_t extra_hdr_n = 0;
        (void)pi_js_ext_fire_cache_warming_decision(&ag->js_ext, ag->model->provider, ag->model->id, ag->session.msg_count, true);
        pi_js_ext_fire_before_provider_headers(&ag->js_ext, ag->model->provider, ag->model->id, &extra_hdrs, &extra_hdr_n);
        if (ag->model && strcmp(ag->model->provider, "fireworks-ai") == 0) {
            const char *aff = (ag->session.session_id && ag->session.session_id[0])
                ? ag->session.session_id
                : ag->session_affinity;
            if (aff && aff[0]) {
                char **nh = (char **)realloc(extra_hdrs, (extra_hdr_n + 1) * sizeof(char *));
                if (nh) {
                    extra_hdrs = nh;
                    StrBuf hline;
                    sb_init(&hline);
                    sb_printf(&hline, "x-session-affinity: %s", aff);
                    extra_hdrs[extra_hdr_n++] = sb_take(&hline);
                }
            }
        }
        bool want_raw_sse = pi_js_ext_has_listener(&ag->js_ext, "provider_stream_event");

        StreamBridgeCtx sbc = {
            .ag = ag,
            .ev = events,
            .last_text = &turn_text,
            .turn_start_ms = pi_now_ms(),
            .first_tok_ms = 0,
            .last_tok_ms = 0,
            .think_chars = 0
        };
        PiStreamCallbacks cbs = {
            .on_text_delta = bridge_text,
            .on_thinking_delta = bridge_think,
            .on_tool_call_delta = bridge_tool_delta,
            .on_done = bridge_done,
            .on_raw_event = want_raw_sse ? bridge_raw_event : NULL,
            .extra_headers = (const char *const *)extra_hdrs,
            .extra_header_count = extra_hdr_n,
            .userdata = &sbc
        };

        PiMessage amsg;
        memset(&amsg, 0, sizeof(amsg));
        PiUsage usage = {0};
        char *stop_reason = NULL;
        StrBuf call_err;
        sb_init(&call_err);

        StrBuf ctx_inj;
        sb_init(&ctx_inj);
        pi_js_ext_fire_context(&ag->js_ext, ag->session.msg_count, &ctx_inj);
        StrBuf ckpt_sb;
        sb_init(&ckpt_sb);
        bool has_ckpt = pi_session_checkpoint_format(&ag->session, &ckpt_sb);
        char *turn_sys = NULL;
        const char *use_sys = ag->system_prompt;
        if (ctx_inj.len > 0 || ag->session.pin_count > 0 || has_ckpt || ag->workspace_missing) {
            StrBuf tsys; sb_init(&tsys);
            if (ag->system_prompt && ag->system_prompt[0]) {
                sb_puts(&tsys, ag->system_prompt);
                sb_puts(&tsys, "\n\n");
            }
            if (ag->workspace_missing) {
                sb_printf(&tsys,
                    "# Workspace Warning\n- Saved active_worktree '%s' is MISSING. Do NOT write or edit files in '%s'. Ask the user how to proceed or switch via /cwd <dir>.\n\n",
                    ag->missing_worktree_path ? ag->missing_worktree_path : "(unknown)",
                    ag->cwd ? ag->cwd : ".");
            }
            if (has_ckpt) {
                sb_puts(&tsys, ckpt_sb.data);
                sb_putc(&tsys, '\n');
            }
            if (ag->session.pin_count > 0) {
                sb_puts(&tsys, "# Pinned Context (Persists Across Compaction)\n");
                for (size_t pi = 0; pi < ag->session.pin_count; pi++) {
                    sb_printf(&tsys, "- %s\n", ag->session.pins[pi]);
                }
                sb_putc(&tsys, '\n');
            }
            if (ctx_inj.len > 0) sb_puts(&tsys, ctx_inj.data);
            turn_sys = sb_take(&tsys);
            use_sys = turn_sys;
        }
        sb_free(&ckpt_sb);
        sb_free(&ctx_inj);

        char *cws_override = NULL;
        pi_js_ext_fire_context_with_system(&ag->js_ext, ag->session.msg_count, use_sys, &cws_override);
        if (cws_override && cws_override[0]) {
            free(turn_sys);
            turn_sys = cws_override;
            use_sys = turn_sys;
        } else {
            free(cws_override);
        }

        pi_js_ext_fire_message_event(&ag->js_ext, "message_start", "assistant", "");
        pi_js_ext_fire_provider_event(&ag->js_ext, "before_provider_request", ag->model->provider, ag->model->id, true);
        int64_t mwait_t0 = pi_now_ms();
        ok = pi_provider_stream(
            ag->model,
            ag->api_key_override,
            ag->base_url,
            use_sys,
            ag->session.messages,
            ag->session.msg_count,
            tool_defs,
            tool_count,
            ag->thinking,
            &cbs,
            &amsg,
            &usage,
            &stop_reason,
            agent_abort_ptr(ag),
            &call_err
        );
        if (ag->metrics.enabled) {
            int64_t mdt = pi_now_ms() - mwait_t0;
            if (mdt > 0) ag->metrics.model_wait_ms += mdt;
        }
        pi_js_ext_fire_provider_event(&ag->js_ext, "after_provider_response", ag->model->provider, ag->model->id, ok);
        for (size_t eh = 0; eh < extra_hdr_n; eh++) free(extra_hdrs[eh]);
        free(extra_hdrs);
        free(turn_sys);
        pi_tools_free_defs(tool_defs);

        if (!ok) {
            if (!agent_is_aborted(ag) && ag->depth == 0 && overflow_retries < 2 &&
                ag->session.msg_count > 3 && pi_agent_is_context_overflow_error(call_err.data)) {
                overflow_retries++;
                sb_free(&call_err);
                sb_free(&turn_text);
                free(stop_reason);
                pi_msg_free(&amsg);
                size_t before_cnt = ag->session.msg_count;
                (void)pi_agent_prune_tool_outputs(ag, 2, 800);
                StrBuf csum;
                sb_init(&csum);
                bool cok = pi_agent_compact_ex(
                    ag,
                    "Context window limit exceeded; keep active task, edited files, and immediate next step.",
                    &csum
                );
                if (cok) {
                    size_t kept_approx = ag->session.msg_count > 1 ? ag->session.msg_count - 1 : 0;
                    size_t dropped_approx = before_cnt > kept_approx ? before_cnt - kept_approx : before_cnt;
                    if (events && events->on_compact) {
                        events->on_compact(csum.data ? csum.data : "", dropped_approx, kept_approx, true, events->userdata);
                    }
                    sb_free(&csum);
                    ok = true;
                    continue;
                }
                sb_free(&csum);
                break;
            }
            if (turn == 1 && ag->session.msg_count > msg_count_before) {
                pi_session_rewind(&ag->session, msg_count_before);
            }
            if (err_buf) sb_puts(err_buf, call_err.data);
            if (events && events->on_error) events->on_error(call_err.data, events->userdata);
            sb_free(&call_err);
            sb_free(&turn_text);
            free(stop_reason);
            pi_msg_free(&amsg);
            break;
        }
        if (ag->verbose) {
            char decode_buf[64];
            if (ag->last_turn_decode_burst) {
                snprintf(decode_buf, sizeof(decode_buf), "burst(eff=%.0f tok/s)", ag->last_turn_tok_per_sec);
            } else {
                snprintf(decode_buf, sizeof(decode_buf), "%.0f tok/s", ag->last_turn_tok_per_sec);
            }
            fprintf(stderr, "[pi-c] turn=%d ttft=%lldms total=%lldms in=%lld out=%lld cache_r=%lld decode=%s think=%zuch\n",
                turn,
                (long long)ag->last_turn_ttft_ms,
                (long long)ag->last_turn_elapsed_ms,
                (long long)usage.input_tokens,
                (long long)usage.output_tokens,
                (long long)usage.cache_read_tokens,
                decode_buf,
                ag->last_turn_think_chars);
        }
        sb_free(&call_err);

        pi_session_append_msg(&ag->session, &amsg, &usage);
        pi_js_ext_fire_message_event(&ag->js_ext, "message_end", "assistant", turn_text.data ? turn_text.data : "");
        pi_ext_fire_turn_end(&ag->ext, turn, stop_reason ? stop_reason : "stop");
        pi_js_ext_fire_turn_end(&ag->js_ext, turn, stop_reason ? stop_reason : "stop");

        /* Collect tool calls from assistant message */
        size_t n_calls = 0;
        for (size_t i = 0; i < amsg.block_count; i++) {
            if (amsg.blocks[i].type == PI_BLOCK_TOOL_CALL) n_calls++;
        }

        if (n_calls == 0) {
            /* Drain any steer message queued during the final streaming turn before exiting. */
            if (!agent_is_aborted(ag) && ag->drain_steer) {
                char *steer_msg = ag->drain_steer(ag->steer_userdata);
                if (steer_msg && steer_msg[0]) {
                    PiMessage sm;
                    pi_msg_init(&sm, PI_ROLE_USER);
                    pi_msg_add_text(&sm, steer_msg);
                    pi_session_append_msg(&ag->session, &sm, NULL);
                    pi_msg_free(&sm);
                    free(steer_msg);
                    sb_free(&turn_text);
                    free(stop_reason);
                    pi_msg_free(&amsg);
                    continue;
                }
                free(steer_msg);
            }
            /* Keep working if an explicit --goal is still active and goal_complete wasn't called yet. */
            if (!agent_is_aborted(ag) && ag->depth == 0 && ag->goal.active &&
                goal_nudges < 3 && (ag->max_turns <= 0 || turn < ag->max_turns)) {
                goal_nudges++;
                PiMessage gm;
                pi_msg_init(&gm, PI_ROLE_USER);
                pi_msg_add_text(&gm, "Goal is still active (goal_complete has not been called yet). Continue completing all remaining work for the goal, then call goal_complete when verified.");
                pi_session_append_msg(&ag->session, &gm, NULL);
                pi_msg_free(&gm);
                sb_free(&turn_text);
                free(stop_reason);
                pi_msg_free(&amsg);
                continue;
            }
            if (final_text_out) sb_puts(final_text_out, turn_text.data ? turn_text.data : "");
            char *settle_nudge = NULL;
            bool allow_settle = pi_js_ext_fire_before_settle(
                &ag->js_ext,
                stop_reason ? stop_reason : "stop",
                turn_text.data ? turn_text.data : "",
                &settle_nudge
            );
            if (!allow_settle && !agent_is_aborted(ag) && ag->depth == 0 &&
                ext_settle_nudges < 3 && (ag->max_turns <= 0 || turn < ag->max_turns) &&
                settle_nudge && settle_nudge[0]) {
                ext_settle_nudges++;
                PiMessage em;
                pi_msg_init(&em, PI_ROLE_USER);
                pi_msg_add_text(&em, settle_nudge);
                pi_session_append_msg(&ag->session, &em, NULL);
                pi_msg_free(&em);
                free(settle_nudge);
                sb_free(&turn_text);
                free(stop_reason);
                pi_msg_free(&amsg);
                continue;
            }
            free(settle_nudge);
            pi_ext_fire_assistant_done(&ag->ext, turn_text.data ? turn_text.data : "");
            pi_js_ext_fire_assistant_done(&ag->js_ext, turn_text.data ? turn_text.data : "");
            pi_js_ext_fire_lifecycle_event(&ag->js_ext, "agent_settled", stop_reason ? stop_reason : "stop");
            settled = true;
            sb_free(&turn_text);
            free(stop_reason);
            pi_msg_free(&amsg);
            break;
        }

        sb_free(&turn_text);
        free(stop_reason);

        /* Execute each requested tool call (batching contiguous bash runs concurrently) */
        PiMessage tmsg;
        pi_msg_init(&tmsg, PI_ROLE_TOOL);
        bool turn_had_edit = false;
        bool checkpoint_dirty = false;
        int loop_nudge_hits = 0;
        char cycle_reason[160] = {0};
        int64_t batch_t0 = pi_now_ms();
        for (size_t i = 0; i < amsg.block_count; ) {
            const PiContentBlock *b = &amsg.blocks[i];
            if (b->type != PI_BLOCK_TOOL_CALL) { i++; continue; }

            /* Check for a contiguous run of >= 2 bash tool calls */
            if (b->name && strcmp(b->name, "bash") == 0) {
                size_t run_end = i + 1;
                while (run_end < amsg.block_count &&
                       amsg.blocks[run_end].type == PI_BLOCK_TOOL_CALL &&
                       amsg.blocks[run_end].name &&
                       strcmp(amsg.blocks[run_end].name, "bash") == 0) {
                    run_end++;
                }
                size_t run_len = run_end - i;
                if (run_len >= 2) {
                    char **blocked_res = (char **)calloc(run_len, sizeof(char *));
                    StrBuf *inj = (StrBuf *)calloc(run_len, sizeof(StrBuf));
                    int *job_map = (int *)calloc(run_len, sizeof(int));
                    PiBashJob *jobs = (PiBashJob *)calloc(run_len, sizeof(PiBashJob));
                    size_t runnable = 0;

                    for (size_t k = 0; k < run_len; k++) {
                        const PiContentBlock *bk = &amsg.blocks[i + k];
                        sb_init(&inj[k]);
                        job_map[k] = -1;
                        if (events && events->on_tool_start) {
                            events->on_tool_start(bk->id, bk->name, bk->args_json, events->userdata);
                        }
                        char *t_block = NULL;
                        if (agent_is_aborted(ag)) {
                            blocked_res[k] = pi_strdup("[aborted]");
                        } else if (!pi_ext_fire_tool_call(&ag->ext, bk->name, bk->args_json, &t_block, &inj[k]) ||
                            !pi_js_ext_fire_tool_call(&ag->js_ext, bk->name, bk->args_json, &t_block, &inj[k])) {
                            blocked_res[k] = t_block ? t_block : pi_strdup("blocked by extension");
                        } else if (!pi_agent_tool_allowed(ag, bk->name)) {
                            free(t_block);
                            blocked_res[k] = pi_strdup("tool disabled by current mode or tool filter");
                        } else if (!agent_confirm_tool(ag, bk->name, bk->args_json)) {
                            free(t_block);
                            blocked_res[k] = pi_strdup("tool call denied by user");
                        } else {
                            free(t_block);
                            pi_js_ext_fire_tool_exec_event(&ag->js_ext, "tool_execution_start", bk->name, bk->args_json, false);
                            job_map[k] = (int)runnable;
                            jobs[runnable].args_json = bk->args_json;
                            runnable++;
                        }
                    }

                    if (runnable > 0) {
                        if (ag->offload_mode[0] && strcmp(ag->offload_mode, "noosfera") == 0) {
                            for (size_t rj = 0; rj < runnable; rj++) {
                                int64_t bt0 = pi_now_ms();
                                bool berr = false;
                                jobs[rj].result = pi_tool_bash_ex(ag->cwd, jobs[rj].args_json, ag->offload_mode, agent_abort_ptr(ag), &berr);
                                jobs[rj].is_error = berr;
                                jobs[rj].elapsed_ms = pi_now_ms() - bt0;
                            }
                        } else {
                            pi_tool_bash_batch(ag->cwd, jobs, runnable, agent_abort_ptr(ag));
                        }
                    }

                    for (size_t k = 0; k < run_len; k++) {
                        const PiContentBlock *bk = &amsg.blocks[i + k];
                        bool is_err = false;
                        char *res = NULL;
                        int64_t elapsed = 0;
                        if (job_map[k] < 0) {
                            is_err = true;
                            res = blocked_res[k];
                        } else {
                            PiBashJob *jb = &jobs[job_map[k]];
                            is_err = jb->is_error;
                            elapsed = jb->elapsed_ms;
                            res = jb->result ? jb->result : pi_strdup("(no output)");
                            if (pi_js_ext_has_listener(&ag->js_ext, "tool_execution_update")) {
                                pi_js_ext_fire_tool_execution_update(&ag->js_ext, bk->id, bk->name, res);
                            }
                            pi_js_ext_fire_tool_exec_event(&ag->js_ext, "tool_execution_end", bk->name, res, is_err);
                            if (inj[k].len > 0) {
                                StrBuf merged;
                                sb_init(&merged);
                                sb_puts(&merged, res);
                                sb_putc(&merged, '\n');
                                sb_puts(&merged, inj[k].data);
                                free(res);
                                res = sb_take(&merged);
                            }
                        }
                        sb_free(&inj[k]);
                        pi_ext_fire_tool_result(&ag->ext, bk->name, res, is_err);
                        pi_js_ext_fire_tool_result(&ag->js_ext, bk->name, &res, &is_err);
                        if (events && events->on_tool_end) {
                            events->on_tool_end(bk->id, bk->name, res, is_err, elapsed, events->userdata);
                        }
                        pi_msg_add_tool_result(&tmsg, bk->id, bk->name, res, is_err);
                        free(res);
                    }

                    free(blocked_res);
                    free(inj);
                    free(job_map);
                    free(jobs);
                    i = run_end;
                    continue;
                }
            }

            /* Check for a contiguous run of >= 2 read-only (read/grep/find/ls) tool calls */
            if (is_parallel_readonly_tool(b->name)) {
                size_t run_end = i + 1;
                while (run_end < amsg.block_count &&
                       amsg.blocks[run_end].type == PI_BLOCK_TOOL_CALL &&
                       is_parallel_readonly_tool(amsg.blocks[run_end].name)) {
                    run_end++;
                }
                size_t run_len = run_end - i;
                if (run_len >= 2) {
                    char **blocked_res = (char **)calloc(run_len, sizeof(char *));
                    StrBuf *inj = (StrBuf *)calloc(run_len, sizeof(StrBuf));
                    int *job_map = (int *)calloc(run_len, sizeof(int));
                    PiReadonlyJob *jobs = (PiReadonlyJob *)calloc(run_len, sizeof(PiReadonlyJob));
                    size_t runnable = 0;

                    for (size_t k = 0; k < run_len; k++) {
                        const PiContentBlock *bk = &amsg.blocks[i + k];
                        sb_init(&inj[k]);
                        job_map[k] = -1;
                        if (events && events->on_tool_start) {
                            events->on_tool_start(bk->id, bk->name, bk->args_json, events->userdata);
                        }
                        char *t_block = NULL;
                        if (agent_is_aborted(ag)) {
                            blocked_res[k] = pi_strdup("[aborted]");
                        } else if (!pi_ext_fire_tool_call(&ag->ext, bk->name, bk->args_json, &t_block, &inj[k]) ||
                            !pi_js_ext_fire_tool_call(&ag->js_ext, bk->name, bk->args_json, &t_block, &inj[k])) {
                            blocked_res[k] = t_block ? t_block : pi_strdup("blocked by extension");
                        } else if (!pi_agent_tool_allowed(ag, bk->name)) {
                            free(t_block);
                            blocked_res[k] = pi_strdup("tool disabled by current mode or tool filter");
                        } else if (!agent_confirm_tool(ag, bk->name, bk->args_json)) {
                            free(t_block);
                            blocked_res[k] = pi_strdup("tool call denied by user");
                        } else {
                            free(t_block);
                            const char *prev = NULL;
                            bool wants_refresh = args_has_refresh(bk->args_json);
                            int rhits = wants_refresh ? 1 : ro_cache_record(ro_cache, &ro_cache_count, ag->cwd, bk->name, bk->args_json, &prev);
                            int lhits = loop_cache_record(loop_cache, &loop_cache_count, ag->cwd, bk->name, bk->args_json);
                            if (lhits >= 3 && (lhits % 3) == 0 && lhits > loop_nudge_hits) loop_nudge_hits = lhits;
                            if (rhits >= 3) {
                                StrBuf cm; sb_init(&cm);
                                sb_printf(&cm, "[pi-c cache: repeated equivalent read-only call (#%d) in %s with no edits since. Pass refresh:true to re-read.]",
                                    rhits, ag->cwd ? ag->cwd : ".");
                                if (prev && prev[0]) sb_printf(&cm, "\nPrevious result preview:\n%s", prev);
                                sb_puts(&cm, "\nNext action: reuse the cached result above and proceed to a targeted edit or verification step.");
                                blocked_res[k] = sb_take(&cm);
                            } else {
                                pi_js_ext_fire_tool_exec_event(&ag->js_ext, "tool_execution_start", bk->name, bk->args_json, false);
                                job_map[k] = (int)runnable;
                                jobs[runnable].tool_name = bk->name;
                                jobs[runnable].args_json = bk->args_json;
                                runnable++;
                            }
                        }
                    }

                    if (runnable > 0) {
                        pi_tool_readonly_batch(ag->cwd, jobs, runnable);
                    }

                    for (size_t k = 0; k < run_len; k++) {
                        const PiContentBlock *bk = &amsg.blocks[i + k];
                        bool is_err = false;
                        char *res = NULL;
                        int64_t elapsed = 0;
                        if (job_map[k] < 0) {
                            is_err = true;
                            res = blocked_res[k];
                        } else {
                            PiReadonlyJob *jb = &jobs[job_map[k]];
                            is_err = jb->is_error;
                            elapsed = jb->elapsed_ms;
                            res = jb->result ? jb->result : pi_strdup("(no output)");
                            if (pi_js_ext_has_listener(&ag->js_ext, "tool_execution_update")) {
                                pi_js_ext_fire_tool_execution_update(&ag->js_ext, bk->id, bk->name, res);
                            }
                            pi_js_ext_fire_tool_exec_event(&ag->js_ext, "tool_execution_end", bk->name, res, is_err);
                            if (inj[k].len > 0) {
                                StrBuf merged;
                                sb_init(&merged);
                                sb_puts(&merged, res);
                                sb_putc(&merged, '\n');
                                sb_puts(&merged, inj[k].data);
                                free(res);
                                res = sb_take(&merged);
                            }
                        }
                        sb_free(&inj[k]);
                        pi_ext_fire_tool_result(&ag->ext, bk->name, res, is_err);
                        pi_js_ext_fire_tool_result(&ag->js_ext, bk->name, &res, &is_err);
                        if (events && events->on_tool_end) {
                            events->on_tool_end(bk->id, bk->name, res, is_err, elapsed, events->userdata);
                        }
                        pi_msg_add_tool_result(&tmsg, bk->id, bk->name, res, is_err);
                        free(res);
                    }

                    free(blocked_res);
                    free(inj);
                    free(job_map);
                    free(jobs);
                    i = run_end;
                    continue;
                }
            }

            if (events && events->on_tool_start) {
                events->on_tool_start(b->id, b->name, b->args_json, events->userdata);
            }

            int64_t t0 = pi_now_ms();
            char *t_block = NULL;
            StrBuf t_inj;
            sb_init(&t_inj);
            bool is_err = false;
            char *res = NULL;

            if (agent_is_aborted(ag)) {
                is_err = true;
                res = pi_strdup("[aborted]");
                ok = false;
            } else if (!pi_ext_fire_tool_call(&ag->ext, b->name, b->args_json, &t_block, &t_inj) ||
                !pi_js_ext_fire_tool_call(&ag->js_ext, b->name, b->args_json, &t_block, &t_inj)) {
                is_err = true;
                res = t_block ? t_block : pi_strdup("blocked by extension");
                t_block = NULL;
            } else {
                int rhits = 1;
                const char *prev = NULL;
                bool is_ro_call = is_tracked_readonly_tool(b->name) ||
                    (strcmp(b->name, "bash") == 0 && is_readonly_inspection_bash_args(b->args_json));
                bool wants_refresh = args_has_refresh(b->args_json);
                if (is_ro_call) {
                    if (!wants_refresh) {
                        rhits = ro_cache_record(ro_cache, &ro_cache_count, ag->cwd, b->name, b->args_json, &prev);
                    }
                } else {
                    ro_cache_clear(ro_cache, &ro_cache_count);
                }
                if (rhits >= 3 && !wants_refresh) {
                    if (ag->metrics.enabled) ag->metrics.readonly_cache_hits++;
                    StrBuf cm; sb_init(&cm);
                    sb_printf(&cm, "[pi-c cache: repeated equivalent read-only call (#%d) in %s with no edits since. Pass refresh:true to re-read.]",
                        rhits, ag->cwd ? ag->cwd : ".");
                    if (prev && prev[0]) sb_printf(&cm, "\nPrevious result preview:\n%s", prev);
                    sb_puts(&cm, "\nNext action: reuse the cached result above and proceed to a targeted edit or verification step.");
                    res = sb_take(&cm);
                } else {
                    pi_js_ext_fire_tool_exec_event(&ag->js_ext, "tool_execution_start", b->name, b->args_json, false);
                    res = pi_agent_exec_tool(ag, b->name, b->args_json, &is_err);
                    if (is_ro_call && !is_err && res) {
                        ro_cache_set_preview(ro_cache, ro_cache_count, ag->cwd, b->name, b->args_json, res);
                    }
                    if (rhits == 2 && !is_err && res) {
                        StrBuf hm; sb_init(&hm);
                        sb_puts(&hm, res);
                        sb_puts(&hm, "\n[pi-c hint: this equivalent read-only call already ran earlier with no file edits since; reuse prior results instead of repeating calls.]");
                        free(res);
                        res = sb_take(&hm);
                    }
                    if (pi_js_ext_has_listener(&ag->js_ext, "tool_execution_update")) {
                        pi_js_ext_fire_tool_execution_update(&ag->js_ext, b->id, b->name, res);
                    }
                    pi_js_ext_fire_tool_exec_event(&ag->js_ext, "tool_execution_end", b->name, res, is_err);
                    if (t_inj.len > 0) {
                        StrBuf merged;
                        sb_init(&merged);
                        sb_puts(&merged, res);
                        sb_putc(&merged, '\n');
                        sb_puts(&merged, t_inj.data);
                        free(res);
                        res = sb_take(&merged);
                    }
                }
            }
            free(t_block);
            sb_free(&t_inj);

            int64_t elapsed = pi_now_ms() - t0;
            if (ag->metrics.enabled) ag->metrics.tool_calls++;
            pi_ext_fire_tool_result(&ag->ext, b->name, res, is_err);
            pi_js_ext_fire_tool_result(&ag->js_ext, b->name, &res, &is_err);
            if (!is_err && (strcmp(b->name, "write") == 0 || strcmp(b->name, "edit") == 0)) {
                turn_had_edit = true;
                ro_cache_clear(loop_cache, &loop_cache_count);
                loop_hist_clear(&loop_hist);
                pi_session_checkpoint_mark_test_stale(&ag->session);
                char pjerr[64];
                JsonVal *pv = json_parse(b->args_json ? b->args_json : "{}", pjerr, sizeof(pjerr));
                const char *fpath = pv ? json_get_str(pv, "path", NULL) : NULL;
                if (fpath && fpath[0]) {
                    pi_session_checkpoint_record_file(&ag->session, fpath);
                    StrBuf wnote; sb_init(&wnote);
                    if (pi_agent_reconcile_edit_worktree(ag, fpath, &wnote) || wnote.len > 0) {
                        if (wnote.len > 0 && res) {
                            StrBuf merged; sb_init(&merged);
                            sb_puts(&merged, res);
                            sb_putc(&merged, '\n');
                            sb_puts(&merged, wnote.data);
                            free(res);
                            res = sb_take(&merged);
                        }
                    }
                    sb_free(&wnote);
                    if (strcmp(b->name, "edit") == 0) {
                        const char *ed_env = getenv("PI_EDIT_AUTO_DIAGNOSTICS");
                        bool wants_diag = (pv && (json_get_bool(pv, "auto_diagnostics", false) ||
                                                  json_get_bool(pv, "check", false))) ||
                                          (ed_env && (strcmp(ed_env, "1") == 0 || strcmp(ed_env, "true") == 0));
                        if (wants_diag) {
                            StrBuf da; sb_init(&da);
                            sb_puts(&da, "{\"path\":");
                            json_write_escaped(&da, fpath);
                            sb_putc(&da, '}');
                            bool derr = false;
                            char *dout = pi_agent_exec_tool(ag, "lsp_diagnostics", da.data, &derr);
                            sb_free(&da);
                            if (dout && dout[0]) {
                                StrBuf dm; sb_init(&dm);
                                sb_puts(&dm, res ? res : "");
                                sb_puts(&dm, "\n[auto_diagnostics]\n");
                                sb_puts(&dm, dout);
                                free(res);
                                res = sb_take(&dm);
                            }
                            free(dout);
                        }
                    }
                    checkpoint_dirty = true;
                }
                json_free(pv);
            } else if (strcmp(b->name, "bash") == 0) {
                char pjerr[64];
                JsonVal *pv = json_parse(b->args_json ? b->args_json : "{}", pjerr, sizeof(pjerr));
                const char *bcmd = pv ? json_get_str(pv, "command", NULL) : NULL;
                if (bcmd && is_test_runner_bash_cmd(bcmd)) {
                    if (ag->metrics.enabled && elapsed > 0) ag->metrics.build_test_ms += elapsed;
                    char tsum[160] = {0};
                    char short_cmd[96] = {0};
                    char lpath[160] = {0};
                    char hrev[32] = {0};
                    shorten_test_cmd_label(bcmd, ag->cwd, short_cmd, sizeof(short_cmd));
                    extract_test_summary_line(res, !is_err, tsum, sizeof(tsum));
                    (void)write_test_log_file(ag, res, lpath, sizeof(lpath));
                    detect_git_head_short(ag->cwd, hrev, sizeof(hrev));
                    const char *scope = cmd_is_focused_test(bcmd, res) ? "focused" : "full";
                    pi_session_checkpoint_set_test_ex(&ag->session, ag->cwd, short_cmd, !is_err, tsum, lpath, is_err ? tsum : NULL);
                    pi_session_checkpoint_set_test_meta(&ag->session, scope, hrev, is_err ? 1 : 0, false);
                    checkpoint_dirty = true;
                } else if (bcmd && !is_err && is_install_bash_cmd(bcmd)) {
                    if (ag->metrics.enabled && elapsed > 0) ag->metrics.build_test_ms += elapsed;
                    pi_session_checkpoint_set_build_cwd(&ag->session, ag->cwd, "installed");
                    checkpoint_dirty = true;
                } else if (bcmd && !is_err && is_build_bash_cmd(bcmd)) {
                    if (ag->metrics.enabled && elapsed > 0) ag->metrics.build_test_ms += elapsed;
                    pi_session_checkpoint_set_build_cwd(&ag->session, ag->cwd, "built");
                    checkpoint_dirty = true;
                }
                if (res && (strstr(res, "job_id=") != NULL || strstr(res, "\"job_id\":") != NULL || strstr(res, "still running") != NULL)) {
                    sync_bg_jobs_to_checkpoint(ag);
                    checkpoint_dirty = true;
                    char *bj = pi_agent_bg_jobs_json();
                    emit_state_event(ag, "bg_job_updated", bj);
                    free(bj);
                }
                bool is_ro_b = bcmd && pi_agent_is_readonly_bash(bcmd);
                json_free(pv);
                if (is_ro_b || is_err) {
                    int lhits = loop_cache_record(loop_cache, &loop_cache_count, ag->cwd, b->name, b->args_json);
                    if (lhits >= 3 && (lhits % 3) == 0 && lhits > loop_nudge_hits) loop_nudge_hits = lhits;
                    if (!args_has_refresh(b->args_json)) {
                        (void)loop_hist_record(&loop_hist, ag->cwd, b->name, b->args_json, res, cycle_reason, sizeof(cycle_reason));
                    }
                }
            } else if (strcmp(b->name, "bash_status") == 0 || strcmp(b->name, "bash_kill") == 0) {
                sync_bg_jobs_to_checkpoint(ag);
                checkpoint_dirty = true;
                char *bj = pi_agent_bg_jobs_json();
                emit_state_event(ag, "bg_job_updated", bj);
                free(bj);
            } else if (strcmp(b->name, "goal_update") == 0 || strcmp(b->name, "goal_complete") == 0 ||
                       strcmp(b->name, "todo") == 0) {
                char *sj = pi_agent_steps_json(ag);
                emit_state_event(ag, "steps_updated", sj);
                free(sj);
            } else if (is_tracked_readonly_tool(b->name)) {
                int lhits = loop_cache_record(loop_cache, &loop_cache_count, ag->cwd, b->name, b->args_json);
                if (lhits >= 3 && (lhits % 3) == 0 && lhits > loop_nudge_hits) loop_nudge_hits = lhits;
                if (!args_has_refresh(b->args_json)) {
                    (void)loop_hist_record(&loop_hist, ag->cwd, b->name, b->args_json, res, cycle_reason, sizeof(cycle_reason));
                }
            }
            if (events && events->on_tool_end) {
                events->on_tool_end(b->id, b->name, res, is_err, elapsed, events->userdata);
            }
            pi_msg_add_tool_result(&tmsg, b->id, b->name, res, is_err);
            free(res);
            i++;
        }
        {
            size_t orig_blocks = tmsg.block_count;
            size_t attached_imgs = 0;
            for (size_t k = 0; k < orig_blocks && attached_imgs < 4; k++) {
                if (tmsg.blocks[k].type == PI_BLOCK_TOOL_RESULT && tmsg.blocks[k].text) {
                    attached_imgs += pi_tool_attach_result_images(ag->cwd, tmsg.blocks[k].text, &tmsg, 4 - attached_imgs);
                }
            }
        }
        pi_session_append_msg(&ag->session, &tmsg, NULL);
        pi_msg_free(&tmsg);
        pi_msg_free(&amsg);
        agent_persist_salvage(ag, prompt_t0_ms);
        if (ag->metrics.enabled) {
            int64_t bdt = pi_now_ms() - batch_t0;
            if (bdt > 0) ag->metrics.tool_exec_ms += bdt;
        }
        {
            bool job_term = false;
            (void)agent_drain_bg_job_events(ag, true, &job_term);
            if (job_term) loop_hist_clear(&loop_hist);
        }

        if (checkpoint_dirty && ag->depth == 0) {
            if (!ag->session.checkpoint.active_worktree || !ag->session.checkpoint.active_worktree[0]) {
                pi_session_checkpoint_set_cwd(&ag->session, ag->cwd);
            }
            (void)pi_session_checkpoint_save(&ag->session);
            char *cj = pi_session_checkpoint_to_json(&ag->session);
            emit_state_event(ag, "checkpoint_updated", cj);
            free(cj);
        }

        if (!turn_had_edit && (loop_nudge_hits >= 3 || cycle_reason[0]) && !agent_is_aborted(ag) && ag->depth == 0) {
            if (ag->metrics.enabled) ag->metrics.loop_interventions++;
            if (!loop_observe_only) {
                PiMessage lm;
                pi_msg_init(&lm, PI_ROLE_USER);
                StrBuf lbuf; sb_init(&lbuf);
                if (cycle_reason[0]) {
                    sb_printf(&lbuf,
                        "[pi-c loop detector] Detected %s without editing files. "
                        "Stop repeating workspace or equivalent read-only checks and change approach: apply a targeted edit, run a focused test, or explain the blocker.",
                        cycle_reason);
                } else {
                    sb_printf(&lbuf,
                        "[pi-c loop detector] You have repeated nearly the same command/check %d times without editing any files. "
                        "Stop repeating workspace or full-suite checks and change approach: isolate a single failing test/file, apply a targeted edit, or explain the blocker to the user.",
                        loop_nudge_hits);
                }
                pi_msg_add_text(&lm, lbuf.data);
                sb_free(&lbuf);
                pi_session_append_msg(&ag->session, &lm, NULL);
                pi_msg_free(&lm);
            }
        }

        /* Drain any mid-turn steer message queued via RPC */
        if (ag->drain_steer) {
            char *steer_msg = ag->drain_steer(ag->steer_userdata);
            if (steer_msg && steer_msg[0]) {
                PiMessage sm;
                pi_msg_init(&sm, PI_ROLE_USER);
                pi_msg_add_text(&sm, steer_msg);
                pi_session_append_msg(&ag->session, &sm, NULL);
                pi_msg_free(&sm);
            }
            free(steer_msg);
        }

        /* Warn once when the turn budget is nearly exhausted (coordinator and subagent). */
        if (ag->depth == 0 && ag->max_turns >= 10 && !budget_warned &&
            turn >= (ag->max_turns * 4) / 5 && turn < ag->max_turns) {
            budget_warned = true;
            PiMessage bm;
            pi_msg_init(&bm, PI_ROLE_USER);
            char *btext = NULL;
            {
                StrBuf bs;
                sb_init(&bs);
                sb_printf(&bs, "Turn budget notice: %d turns remaining out of %d. Stop reading extra files, finish applying remaining edits, and verify now.",
                    ag->max_turns - turn, ag->max_turns);
                btext = sb_take(&bs);
            }
            if (btext) {
                pi_msg_add_text(&bm, btext);
                pi_session_append_msg(&ag->session, &bm, NULL);
                free(btext);
            }
            pi_msg_free(&bm);
        } else if (ag->depth > 0 && ag->max_turns >= 3 && !budget_warned) {
            int warn_turn = (ag->max_turns <= 5) ? (ag->max_turns - 1) : ((ag->max_turns * 3) / 4);
            if (turn >= warn_turn && turn < ag->max_turns) {
                budget_warned = true;
                PiMessage bm;
                pi_msg_init(&bm, PI_ROLE_USER);
                char btext[200];
                snprintf(btext, sizeof(btext),
                    "Turn budget notice: %d turn(s) remaining out of %d. Stop calling tools now and output your concise final findings/report.",
                    ag->max_turns - turn, ag->max_turns);
                pi_msg_add_text(&bm, btext);
                pi_session_append_msg(&ag->session, &bm, NULL);
                pi_msg_free(&bm);
            }
        }
        if (ag->deadline_ms > 0 && !time_warned) {
            int64_t rem = ag->deadline_ms - pi_now_ms();
            int64_t warn_thresh = ag->deadline_budget_ms > 0 ? (ag->deadline_budget_ms / 5) : 12000;
            if (warn_thresh < 5000) warn_thresh = 5000;
            if (warn_thresh > 15000) warn_thresh = 15000;
            if (rem > 0 && rem <= warn_thresh) {
                time_warned = true;
                PiMessage tm;
                pi_msg_init(&tm, PI_ROLE_USER);
                char tbuf[200];
                snprintf(tbuf, sizeof(tbuf),
                    "Time budget notice: %.1fs remaining. Stop calling tools now and output your concise final findings/report.",
                    (double)rem / 1000.0);
                pi_msg_add_text(&tm, tbuf);
                pi_session_append_msg(&ag->session, &tm, NULL);
                pi_msg_free(&tm);
            }
        }
    }

    if (ok && !settled && !agent_is_aborted(ag) && ag->max_turns > 0) {
        ag->hit_max_turns = true;
        ok = false;
        fprintf(stderr, "warning: max_turns (%d) reached before task finished\n", ag->max_turns);
        if (err_buf) {
            if (err_buf->len > 0) sb_putc(err_buf, '\n');
            sb_printf(err_buf, "max_turns (%d) reached before task finished", ag->max_turns);
        }
        if (events && events->on_error) {
            char emsg[128];
            snprintf(emsg, sizeof(emsg), "max_turns (%d) reached before task finished", ag->max_turns);
            events->on_error(emsg, events->userdata);
        }
    }

    if (baseline_tree && (ag->hit_max_turns || ag->hit_max_cost)) {
        char patch_path[128] = {0};
        if (pi_git_rollback_tree(ag->cwd, baseline_tree, patch_path, sizeof(patch_path))) {
            char rmsg[256];
            snprintf(rmsg, sizeof(rmsg), "rolled back incomplete edits (partial patch saved to %s)", patch_path);
            fprintf(stderr, "warning: %s\n", rmsg);
            if (err_buf) {
                if (err_buf->len > 0) sb_putc(err_buf, '\n');
                sb_puts(err_buf, rmsg);
            }
            if (events && events->on_error) events->on_error(rmsg, events->userdata);
        }
    }
    free(baseline_tree);

    ro_cache_clear(ro_cache, &ro_cache_count);
    ro_cache_clear(loop_cache, &loop_cache_count);
    loop_hist_clear(&loop_hist);
    ag->active_events = prev_events;
    return ok;
}

static void shell_escape_single(const char *s, StrBuf *out) {
    for (; s && *s; s++) {
        if (*s == '\'') sb_puts(out, "'\\''");
        else sb_putc(out, *s);
    }
}

bool pi_git_snapshot_tree(const char *cwd, char *tree_out, size_t cap) {
    if (!cwd || !cwd[0] || !tree_out || cap < 16) return false;
    tree_out[0] = '\0';
    StrBuf esc; sb_init(&esc);
    shell_escape_single(cwd, &esc);

    StrBuf cmd; sb_init(&cmd);
    sb_printf(&cmd, "git -C '%s' rev-parse --git-path index </dev/null 2>/dev/null", esc.data);
    FILE *fp = popen(cmd.data, "r");
    sb_free(&cmd);
    if (!fp) { sb_free(&esc); return false; }
    char idx_rel[512] = {0};
    bool ok = (fgets(idx_rel, sizeof(idx_rel), fp) != NULL);
    int rc = pclose(fp);
    if (!ok || rc != 0) { sb_free(&esc); return false; }
    pi_trim_inplace(idx_rel);
    char *idx_abs = pi_path_resolve(cwd, idx_rel);

    char tmp_idx[128];
    snprintf(tmp_idx, sizeof(tmp_idx), "/tmp/pi_rbi_%ld_%lld", (long)getpid(), (long long)pi_now_ms());
    if (pi_file_exists(idx_abs)) {
        size_t sz = 0;
        char *raw = pi_read_file(idx_abs, &sz);
        if (raw) {
            FILE *tf = fopen(tmp_idx, "wb");
            if (tf) { (void)fwrite(raw, 1, sz, tf); fclose(tf); }
            free(raw);
        }
    }
    free(idx_abs);

    sb_init(&cmd);
    sb_printf(&cmd, "GIT_INDEX_FILE='%s' git -C '%s' add -u </dev/null 2>/dev/null && GIT_INDEX_FILE='%s' git -C '%s' write-tree </dev/null 2>/dev/null",
        tmp_idx, esc.data, tmp_idx, esc.data);
    FILE *wp = popen(cmd.data, "r");
    sb_free(&cmd);
    sb_free(&esc);
    bool got = false;
    if (wp) {
        char hash[64] = {0};
        if (fgets(hash, sizeof(hash), wp)) {
            pi_trim_inplace(hash);
            if (strlen(hash) >= 7) {
                snprintf(tree_out, cap, "%s", hash);
                got = true;
            }
        }
        if (pclose(wp) != 0) got = false;
    }
    unlink(tmp_idx);
    return got;
}

bool pi_git_rollback_tree(const char *cwd, const char *tree_hash, char *patch_out, size_t patch_cap) {
    if (!cwd || !cwd[0] || !tree_hash || !tree_hash[0]) return false;
    if (patch_out && patch_cap > 0) patch_out[0] = '\0';
    StrBuf esc; sb_init(&esc);
    shell_escape_single(cwd, &esc);

    StrBuf cmd; sb_init(&cmd);
    sb_printf(&cmd, "git -C '%s' diff '%s' </dev/null 2>/dev/null", esc.data, tree_hash);
    FILE *dp = popen(cmd.data, "r");
    sb_free(&cmd);
    if (!dp) { sb_free(&esc); return false; }

    StrBuf diff; sb_init(&diff);
    char buf[2048];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), dp)) > 0) sb_putn(&diff, buf, n);
    (void)pclose(dp);
    if (diff.len == 0) {
        sb_free(&diff);
        sb_free(&esc);
        return false;
    }

    if (patch_out && patch_cap > 0) {
        snprintf(patch_out, patch_cap, "/tmp/pi_partial_%ld_%lld.patch", (long)getpid(), (long long)pi_now_ms());
        FILE *pf = fopen(patch_out, "wb");
        if (pf) { (void)fwrite(diff.data, 1, diff.len, pf); fclose(pf); }
    }
    sb_free(&diff);

    sb_init(&cmd);
    sb_printf(&cmd, "git -C '%s' checkout '%s' -- . </dev/null >/dev/null 2>&1", esc.data, tree_hash);
    int rc = system(cmd.data);
    sb_free(&cmd);
    sb_free(&esc);
    return rc == 0;
}

char *pi_agent_digest_session_title(PiAgent *ag) {
    if (!ag) return NULL;
    StrBuf digest_in;
    sb_init(&digest_in);
    int user_taken = 0;
    const char *last_asst = NULL;
    for (size_t i = 0; i < ag->session.msg_count; i++) {
        const PiMessage *m = &ag->session.messages[i];
        for (size_t j = 0; j < m->block_count; j++) {
            const PiContentBlock *b = &m->blocks[j];
            if (m->role == PI_ROLE_USER && b->type == PI_BLOCK_TEXT && b->text && user_taken < 4) {
                char *t = pi_session_make_title(b->text);
                if (t && !pi_session_is_trivial_prompt(t)) {
                    sb_printf(&digest_in, "User: %s\n", t);
                    user_taken++;
                }
                free(t);
            } else if (m->role == PI_ROLE_ASSISTANT && b->type == PI_BLOCK_TEXT && b->text && b->text[0]) {
                last_asst = b->text;
            }
        }
    }
    if (last_asst && digest_in.len < 1600) {
        size_t l = strlen(last_asst);
        if (l > 300) l = 300;
        sb_puts(&digest_in, "Assistant: ");
        sb_putn(&digest_in, last_asst, l);
        sb_putc(&digest_in, '\n');
    }

    if (digest_in.len > 0 && ag->model && ag->model->wire != PI_WIRE_ACP &&
        ((ag->api_key && ag->api_key[0]) || ag->model->wire == PI_WIRE_OPENAI)) {
        PiMessage req;
        pi_msg_init(&req, PI_ROLE_USER);
        pi_msg_add_text(&req, digest_in.data);
        PiMessage resp;
        memset(&resp, 0, sizeof(resp));
        PiUsage u = {0};
        char *sr = NULL;
        StrBuf cerr; sb_init(&cerr);
        const char *sys =
            "Summarize this coding session's main topic in ONE short plain-text sentence "
            "(max 65 chars, same language as the user, no quotes, no markdown, no bullet points).";
        bool ok = pi_provider_stream(
            ag->model, ag->api_key_override, ag->base_url,
            sys, &req, 1, NULL, 0, PI_THINK_OFF, NULL,
            &resp, &u, &sr, NULL, &cerr);
        pi_msg_free(&req);
        free(sr);
        sb_free(&cerr);
        if (ok) {
            StrBuf raw; sb_init(&raw);
            for (size_t j = 0; j < resp.block_count; j++) {
                if (resp.blocks[j].type == PI_BLOCK_TEXT && resp.blocks[j].text) {
                    sb_puts(&raw, resp.blocks[j].text);
                }
            }
            pi_msg_free(&resp);
            if (raw.len > 0) {
                char *clean = pi_session_make_title(raw.data);
                sb_free(&raw);
                if (clean && clean[0]) {
                    char *t = pi_trim_inplace(clean);
                    size_t tl = strlen(t);
                    while (tl > 0 && (t[tl - 1] == '"' || t[tl - 1] == '\'' || t[tl - 1] == '.')) t[--tl] = '\0';
                    if (*t == '"' || *t == '\'') {
                        char *unq = pi_strdup(t + 1);
                        free(clean);
                        clean = unq;
                    }
                    sb_free(&digest_in);
                    if (clean && clean[0] && !pi_session_is_trivial_prompt(clean)) return clean;
                }
                free(clean);
            }
        } else {
            pi_msg_free(&resp);
        }
    }
    sb_free(&digest_in);

    /* Fallback to smart local digest from session metadata */
    if (ag->session.path && pi_file_exists(ag->session.path)) {
        PiSessionMeta meta;
        if (pi_session_read_meta(ag->session.path, &meta)) {
            char *res = (meta.name && meta.name[0]) ? pi_strdup(meta.name) : NULL;
            pi_session_free_meta(&meta);
            if (res) return res;
        }
        pi_session_free_meta(&meta);
    }
    return NULL;
}

static size_t estimate_msg_tokens(const PiMessage *m) {
    if (!m) return 0;
    size_t chars = 0, imgs = 0;
    for (size_t j = 0; j < m->block_count; j++) {
        const PiContentBlock *b = &m->blocks[j];
        if (b->type == PI_BLOCK_IMAGE) imgs++;
        else {
            if (b->text) chars += strlen(b->text);
            if (b->args_json) chars += strlen(b->args_json);
        }
    }
    return (chars / 4) + (imgs * 1000);
}

static size_t agent_current_ctx_tokens(const PiAgent *ag) {
    size_t est = pi_agent_estimate_tokens(ag);
    if (ag && ag->last_turn_ctx_tokens > 0 && (size_t)ag->last_turn_ctx_tokens > est) {
        return (size_t)ag->last_turn_ctx_tokens;
    }
    return est;
}

bool pi_agent_is_context_overflow_error(const char *err_msg) {
    if (!err_msg || !err_msg[0]) return false;
    static const char *const kPatterns[] = {
        "context_length_exceeded",
        "context_window_exceeded",
        "maximum context length",
        "prompt is too long",
        "too many tokens",
        "context window",
        "exceeds the model",
        "token limit",
        "request too large",
        "input is too long",
        NULL
    };
    for (int i = 0; kPatterns[i]; i++) {
        if (pi_icontains(err_msg, kPatterns[i])) return true;
    }
    return false;
}

size_t pi_agent_prune_tool_outputs(PiAgent *ag, size_t keep_recent_msgs, size_t max_chars) {
    if (!ag || ag->session.msg_count <= keep_recent_msgs || max_chars < 256) return 0;
    size_t limit = ag->session.msg_count - keep_recent_msgs;
    size_t head = (max_chars * 6) / 10;
    size_t tail = (max_chars * 3) / 10;
    size_t saved = 0;

    for (size_t i = 0; i < limit; i++) {
        PiMessage *m = &ag->session.messages[i];
        for (size_t j = 0; j < m->block_count; j++) {
            PiContentBlock *b = &m->blocks[j];
            if (b->type != PI_BLOCK_TOOL_RESULT || !b->text) continue;
            size_t len = strlen(b->text);
            if (len <= max_chars || len <= head + tail + 64) continue;
            size_t h = head;
            while (h > 0 && ((unsigned char)b->text[h] & 0xC0) == 0x80) h--;
            size_t tstart = len - tail;
            while (tstart < len && ((unsigned char)b->text[tstart] & 0xC0) == 0x80) tstart++;
            size_t dropped_ch = (tstart > h) ? (tstart - h) : 0;
            StrBuf nb;
            sb_init(&nb);
            sb_putn(&nb, b->text, h);
            sb_printf(&nb, "\n...[pruned %zu chars of older tool output]...\n", dropped_ch);
            sb_putn(&nb, b->text + tstart, len - tstart);
            if (nb.len < len) {
                saved += (len - nb.len);
                free(b->text);
                b->text = sb_take(&nb);
            } else {
                sb_free(&nb);
            }
        }
    }
    return saved;
}

bool pi_agent_compact_ex(PiAgent *ag, const char *focus, StrBuf *summary_out) {
    if (!ag || ag->session.msg_count <= 2) {
        if (summary_out) sb_puts(summary_out, "Nothing to compact (conversation is short).");
        return true;
    }
    const char *before_detail = (focus && focus[0]) ? focus : "compact";
    if (!pi_js_ext_fire_session_before(&ag->js_ext, "session_before_compact", before_detail)) {
        pi_js_ext_fire_session_event(&ag->js_ext, "session_compact_failed", "cancelled by extension");
        if (summary_out) sb_puts(summary_out, "Compaction cancelled by extension.");
        return false;
    }

    size_t n = ag->session.msg_count;
    size_t tokens_before = agent_current_ctx_tokens(ag);

    /* Keep a safe recent tail without orphaning PI_ROLE_TOOL messages. */
    size_t keep_from = (n > 6) ? (n - 4) : ((n > 4) ? (n - 2) : n);
    while (keep_from < n && ag->session.messages[keep_from].role == PI_ROLE_TOOL) {
        keep_from++;
    }
    if (ag->model && ag->model->context_window > 0 && keep_from < n) {
        size_t tail_cap = (size_t)(ag->model->context_window / 4);
        while (keep_from < n) {
            size_t tail_toks = 0;
            for (size_t i = keep_from; i < n; i++) {
                tail_toks += estimate_msg_tokens(&ag->session.messages[i]);
            }
            if (tail_toks <= tail_cap) break;
            keep_from++;
            while (keep_from < n && ag->session.messages[keep_from].role == PI_ROLE_TOOL) {
                keep_from++;
            }
        }
    }
    if (keep_from == 0) keep_from = n;
    size_t dropped = keep_from;
    size_t kept_count = n - keep_from;

    StrBuf sum;
    sb_init(&sum);

    /* Attempt AI-powered compaction first when credentials are available. */
    bool used_ai = false;
    if (ag->model && ag->model->wire != PI_WIRE_ACP &&
        ((ag->api_key && ag->api_key[0]) || ag->model->wire == PI_WIRE_OPENAI)) {
        StrBuf full_tr;
        sb_init(&full_tr);
        for (size_t i = 0; i < keep_from; i++) {
            const PiMessage *m = &ag->session.messages[i];
            sb_printf(&full_tr, "\n[%s]\n", pi_role_name(m->role));
            for (size_t j = 0; j < m->block_count; j++) {
                const PiContentBlock *b = &m->blocks[j];
                if (b->type == PI_BLOCK_TEXT && b->text) {
                    size_t l = strlen(b->text);
                    if (l > 1600) l = 1600;
                    sb_putn(&full_tr, b->text, l);
                    sb_putc(&full_tr, '\n');
                } else if (b->type == PI_BLOCK_TOOL_CALL) {
                    const char *aj = b->args_json ? b->args_json : "{}";
                    size_t l = strlen(aj);
                    if (l > 400) l = 400;
                    sb_printf(&full_tr, "[tool_call %s] ", b->name ? b->name : "");
                    sb_putn(&full_tr, aj, l);
                    sb_putc(&full_tr, '\n');
                } else if (b->type == PI_BLOCK_TOOL_RESULT && b->text) {
                    size_t l = strlen(b->text);
                    if (l > 500) l = 500;
                    sb_printf(&full_tr, "[tool_result %s%s] ", b->name ? b->name : "", b->is_error ? " ERR" : "");
                    sb_putn(&full_tr, b->text, l);
                    sb_putc(&full_tr, '\n');
                } else if (b->type == PI_BLOCK_IMAGE) {
                    sb_printf(&full_tr, "[image %s]\n", b->name ? b->name : "");
                }
            }
        }

        const size_t kMaxTr = 65536;
        const size_t kHeadTr = 16384;
        const size_t kTailTr = 49152;
        StrBuf transcript;
        sb_init(&transcript);
        if (full_tr.len <= kMaxTr) {
            sb_putn(&transcript, full_tr.data ? full_tr.data : "", full_tr.len);
        } else {
            size_t h = kHeadTr;
            while (h > 0 && ((unsigned char)full_tr.data[h] & 0xC0) == 0x80) h--;
            size_t ts = full_tr.len - kTailTr;
            while (ts < full_tr.len && ((unsigned char)full_tr.data[ts] & 0xC0) == 0x80) ts++;
            sb_putn(&transcript, full_tr.data, h);
            sb_puts(&transcript, "\n\n...[middle history omitted for brevity]...\n\n");
            sb_putn(&transcript, full_tr.data + ts, full_tr.len - ts);
        }
        sb_free(&full_tr);

        PiMessage req_msg;
        pi_msg_init(&req_msg, PI_ROLE_USER);
        pi_msg_add_text(&req_msg, transcript.data ? transcript.data : "");
        sb_free(&transcript);

        PiMessage resp_msg;
        memset(&resp_msg, 0, sizeof(resp_msg));
        PiUsage usage = {0};
        char *stop_reason = NULL;
        StrBuf cerr;
        sb_init(&cerr);
        StrBuf sys_sb;
        sb_init(&sys_sb);
        sb_puts(&sys_sb,
            "Summarize this coding session so work can continue seamlessly. Include: "
            "1) Goal, 2) Files modified & key decisions, 3) Errors resolved & current status, 4) Exact next steps. "
            "Use concise markdown bullets under 350 words.");
        if (focus && focus[0]) {
            sb_printf(&sys_sb,
                "\nUser focus instruction: %s\nPrioritize preserving details related to this focus.",
                focus);
        }
        bool ok = pi_provider_stream(
            ag->model,
            ag->api_key_override,
            ag->base_url,
            sys_sb.data,
            &req_msg,
            1,
            NULL,
            0,
            PI_THINK_OFF,
            NULL,
            &resp_msg,
            &usage,
            &stop_reason,
            agent_abort_ptr(ag),
            &cerr
        );
        sb_free(&sys_sb);
        pi_msg_free(&req_msg);
        free(stop_reason);
        sb_free(&cerr);

        if (ok) {
            StrBuf ai_text;
            sb_init(&ai_text);
            for (size_t j = 0; j < resp_msg.block_count; j++) {
                if (resp_msg.blocks[j].type == PI_BLOCK_TEXT && resp_msg.blocks[j].text) {
                    sb_puts(&ai_text, resp_msg.blocks[j].text);
                }
            }
            if (ai_text.len > 0) {
                if (kept_count > 0) {
                    sb_printf(&sum, "Compacted %zu messages, kept %zu recent (AI summary):\n\n%s", dropped, kept_count, ai_text.data);
                } else {
                    sb_printf(&sum, "Compacted %zu messages (AI summary):\n\n%s", dropped, ai_text.data);
                }
                used_ai = true;
            }
            sb_free(&ai_text);
        }
        pi_msg_free(&resp_msg);
    }

    if (!used_ai) {
        if (kept_count > 0) {
            sb_printf(&sum, "Compacted %zu messages, kept %zu recent:\n", dropped, kept_count);
        } else {
            sb_printf(&sum, "Compacted %zu messages:\n", dropped);
        }
        if (focus && focus[0]) {
            sb_printf(&sum, "Focus: %s\n", focus);
        }
        for (size_t i = 0; i < keep_from; i++) {
            const PiMessage *m = &ag->session.messages[i];
            sb_printf(&sum, "- %s: ", pi_role_name(m->role));
            for (size_t j = 0; j < m->block_count; j++) {
                const PiContentBlock *b = &m->blocks[j];
                if (b->type == PI_BLOCK_TEXT && b->text) {
                    size_t l = strlen(b->text);
                    if (l > 120) l = 120;
                    for (size_t k = 0; k < l; k++) sb_putc(&sum, b->text[k] == '\n' ? ' ' : b->text[k]);
                    if (strlen(b->text) > 120) sb_puts(&sum, "...");
                    break;
                } else if (b->type == PI_BLOCK_TOOL_CALL) {
                    sb_printf(&sum, "[call %s] ", b->name);
                } else if (b->type == PI_BLOCK_TOOL_RESULT) {
                    sb_printf(&sum, "[result %s] ", b->name);
                }
            }
            sb_putc(&sum, '\n');
        }
    }

    /* Move kept tail out before clearing the session array. */
    PiMessage *kept = NULL;
    if (kept_count > 0) {
        kept = (PiMessage *)calloc(kept_count, sizeof(PiMessage));
        if (kept) {
            for (size_t k = 0; k < kept_count; k++) {
                kept[k] = ag->session.messages[keep_from + k];
                memset(&ag->session.messages[keep_from + k], 0, sizeof(PiMessage));
            }
        } else {
            kept_count = 0;
        }
    }

    pi_session_append_compaction_ex(&ag->session, sum.data, dropped, tokens_before);
    pi_session_clear_messages(&ag->session);

    /* Push summary in memory only so JSONL reload matches without duplicating summary. */
    PiMessage cm;
    pi_msg_init(&cm, PI_ROLE_USER);
    StrBuf cm_text;
    sb_init(&cm_text);
    sb_printf(&cm_text, "[Previous conversation summary]\n%s", sum.data ? sum.data : "");
    pi_msg_add_text(&cm, cm_text.data);
    sb_free(&cm_text);
    pi_session_push_mem_msg(&ag->session, &cm);
    pi_msg_free(&cm);

    if (kept && kept_count > 0) {
        if (kept[0].role == PI_ROLE_USER) {
            PiMessage ack;
            pi_msg_init(&ack, PI_ROLE_ASSISTANT);
            pi_msg_add_text(&ack, "Understood. Continuing from the compacted conversation summary.");
            pi_session_append_msg(&ag->session, &ack, NULL);
            pi_msg_free(&ack);
        }
        for (size_t k = 0; k < kept_count; k++) {
            pi_session_append_msg(&ag->session, &kept[k], NULL);
            pi_msg_free(&kept[k]);
        }
    }
    free(kept);

    ag->last_turn_ctx_tokens = (int64_t)pi_agent_estimate_tokens(ag);

    if (summary_out) sb_puts(summary_out, sum.data);
    pi_js_ext_fire_session_event(&ag->js_ext, "session_compact", sum.data);
    sb_free(&sum);
    return true;
}

bool pi_agent_compact(PiAgent *ag, StrBuf *summary_out) {
    return pi_agent_compact_ex(ag, NULL, summary_out);
}
