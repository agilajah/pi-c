#include "modes.h"
#include "acp.h"
#include "context.h"
#include "json.h"
#include "oauth.h"
#include "provider.h"
#include "session.h"
#include "settings.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define RPC_MAX_LINE_BYTES (16 * 1024 * 1024)
#define RPC_MAX_QUEUE_LEN 2048
#define RPC_WRITE_TIMEOUT_MS 5000

/* ---------- Print mode ---------- */
static void print_text_delta(const char *delta, void *ud) {
    (void)ud;
    fputs(delta, stdout);
    fflush(stdout);
}

static void print_error(const char *msg, void *ud) {
    (void)ud;
    fprintf(stderr, "error: %s\n", msg ? msg : "unknown error");
}

int pi_run_print(PiAgent *ag, const char *prompt) {
    PiAgentEvents ev = {
        .on_text_delta = print_text_delta,
        .on_error = print_error
    };
    StrBuf err;
    sb_init(&err);
    bool ok = pi_agent_prompt(ag, prompt, &ev, NULL, &err);
    putchar('\n');
    fflush(stdout);
    sb_free(&err);
    return ag->hit_max_cost ? 3 : (ag->hit_max_turns ? 2 : (ok ? 0 : 1));
}

/* ---------- Summary-only / JSON-summary mode ---------- */
typedef struct SummaryRunCtx {
    FILE *log_fp;
    int turns;
    int tool_calls;
    int tool_errors;
    char *files_changed[32];
    size_t files_changed_count;
    StrBuf last_error;
} SummaryRunCtx;

static void sum_record_file(SummaryRunCtx *sc, const char *name, const char *args_json) {
    if (!sc || !name || !args_json) return;
    if (strcmp(name, "write") != 0 && strcmp(name, "edit") != 0) return;
    char jerr[64];
    JsonVal *v = json_parse(args_json, jerr, sizeof(jerr));
    if (!v) return;
    const char *path = json_get_str(v, "path", NULL);
    if (path && path[0] && sc->files_changed_count < 32) {
        bool dup = false;
        for (size_t i = 0; i < sc->files_changed_count; i++) {
            if (strcmp(sc->files_changed[i], path) == 0) { dup = true; break; }
        }
        if (!dup) sc->files_changed[sc->files_changed_count++] = pi_strdup(path);
    }
    json_free(v);
}

static void sum_turn_start(int turn, void *ud) {
    SummaryRunCtx *sc = (SummaryRunCtx *)ud;
    sc->turns = turn;
    if (sc->log_fp) { fprintf(sc->log_fp, "\n--- turn %d ---\n", turn); fflush(sc->log_fp); }
}

static void sum_text_delta(const char *delta, void *ud) {
    SummaryRunCtx *sc = (SummaryRunCtx *)ud;
    if (sc->log_fp && delta) fputs(delta, sc->log_fp);
}

static void sum_tool_start(const char *id, const char *name, const char *args_json, void *ud) {
    (void)id;
    SummaryRunCtx *sc = (SummaryRunCtx *)ud;
    sc->tool_calls++;
    sum_record_file(sc, name, args_json);
    if (sc->log_fp) {
        fprintf(sc->log_fp, "\n[tool_start %s] %s\n", name ? name : "tool", args_json ? args_json : "{}");
        fflush(sc->log_fp);
    }
}

static void sum_tool_end(const char *id, const char *name, const char *result, bool is_error, int64_t elapsed_ms, void *ud) {
    (void)id;
    SummaryRunCtx *sc = (SummaryRunCtx *)ud;
    if (is_error) sc->tool_errors++;
    if (sc->log_fp) {
        fprintf(sc->log_fp, "[tool_end %s %s %lldms]\n%s\n",
            name ? name : "tool", is_error ? "ERR" : "OK", (long long)elapsed_ms, result ? result : "");
        fflush(sc->log_fp);
    }
}

static void sum_error(const char *msg, void *ud) {
    SummaryRunCtx *sc = (SummaryRunCtx *)ud;
    if (msg && msg[0]) {
        sb_reset(&sc->last_error);
        sb_puts(&sc->last_error, msg);
    }
    if (sc->log_fp) { fprintf(sc->log_fp, "\n[error] %s\n", msg ? msg : "unknown"); fflush(sc->log_fp); }
}

int pi_run_summary(PiAgent *ag, const char *prompt, bool as_json) {
    int64_t t0 = pi_now_ms();
    char log_path[128];
    snprintf(log_path, sizeof(log_path), "/tmp/pi_run_%ld_%lld.log", (long)getpid(), (long long)t0);
    SummaryRunCtx sc;
    memset(&sc, 0, sizeof(sc));
    sb_init(&sc.last_error);
    sc.log_fp = fopen(log_path, "w");

    PiAgentEvents ev = {
        .on_turn_start = sum_turn_start,
        .on_text_delta = sum_text_delta,
        .on_tool_start = sum_tool_start,
        .on_tool_end = sum_tool_end,
        .on_error = sum_error,
        .userdata = &sc
    };
    StrBuf final_text;
    sb_init(&final_text);
    StrBuf err;
    sb_init(&err);
    bool ok = pi_agent_prompt(ag, prompt, &ev, &final_text, &err);
    int64_t elapsed_ms = pi_now_ms() - t0;
    if (sc.log_fp) { fputc('\n', sc.log_fp); fclose(sc.log_fp); sc.log_fp = NULL; }

    int exit_code = ag->hit_max_cost ? 3 : (ag->hit_max_turns ? 2 : (ok ? 0 : 1));
    const char *status = ag->hit_max_cost ? "max_cost"
                       : (ag->hit_max_turns ? "max_turns" : (ok ? "ok" : "error"));
    const char *err_str = sc.last_error.len > 0 ? sc.last_error.data : (err.len > 0 ? err.data : "");

    StrBuf brief;
    sb_init(&brief);
    const char *ft = final_text.data ? final_text.data : "";
    while (*ft == ' ' || *ft == '\n' || *ft == '\r' || *ft == '\t') ft++;
    for (size_t i = 0; ft[i] && brief.len < 400; i++) {
        char c = (ft[i] == '\n' || ft[i] == '\r') ? ' ' : ft[i];
        if (c == ' ' && brief.len > 0 && brief.data[brief.len - 1] == ' ') continue;
        sb_putc(&brief, c);
    }
    if (strlen(ft) > 400) sb_puts(&brief, "...");

    const PiUsage *u = &ag->session.total_usage;
    if (as_json) {
        StrBuf jb;
        sb_init(&jb);
        sb_printf(&jb, "{\"ok\":%s,\"status\":\"%s\",\"exit_code\":%d,\"provider\":",
            ok ? "true" : "false", status, exit_code);
        json_write_escaped(&jb, ag->model ? ag->model->provider : "");
        sb_puts(&jb, ",\"model\":");
        json_write_escaped(&jb, ag->model ? ag->model->id : "");
        sb_printf(&jb, ",\"turns\":%d,\"tool_calls\":%d,\"tool_errors\":%d,\"elapsed_ms\":%lld",
            sc.turns, sc.tool_calls, sc.tool_errors, (long long)elapsed_ms);
        sb_printf(&jb, ",\"usage\":{\"input\":%lld,\"output\":%lld,\"cache_read\":%lld,\"cost\":%.6f}",
            (long long)u->input_tokens, (long long)u->output_tokens,
            (long long)u->cache_read_tokens, u->cost_usd);
        sb_puts(&jb, ",\"files_changed\":[");
        for (size_t i = 0; i < sc.files_changed_count; i++) {
            if (i > 0) sb_putc(&jb, ',');
            json_write_escaped(&jb, sc.files_changed[i]);
        }
        sb_puts(&jb, "],\"log_path\":");
        json_write_escaped(&jb, log_path);
        sb_puts(&jb, ",\"summary\":");
        json_write_escaped(&jb, brief.data ? brief.data : "");
        sb_puts(&jb, ",\"error\":");
        json_write_escaped(&jb, err_str);
        sb_putc(&jb, '}');
        puts(jb.data);
        sb_free(&jb);
    } else {
        printf("status: %s\n", status);
        printf("model: %s/%s\n",
            ag->model ? ag->model->provider : "-",
            ag->model ? ag->model->id : "-");
        printf("turns: %d | tools: %d (%d err) | elapsed: %.1fs\n",
            sc.turns, sc.tool_calls, sc.tool_errors, (double)elapsed_ms / 1000.0);
        printf("usage: in=%lld out=%lld cache_r=%lld cost=$%.4f\n",
            (long long)u->input_tokens, (long long)u->output_tokens,
            (long long)u->cache_read_tokens, u->cost_usd);
        printf("files_changed: ");
        if (sc.files_changed_count == 0) {
            puts("none");
        } else {
            for (size_t i = 0; i < sc.files_changed_count; i++) {
                if (i > 0) fputs(", ", stdout);
                fputs(sc.files_changed[i], stdout);
            }
            putchar('\n');
        }
        printf("log: %s\n", log_path);
        if (err_str[0]) printf("error: %s\n", err_str);
        if (brief.len > 0) printf("summary: %s\n", brief.data);
    }
    fflush(stdout);

    for (size_t i = 0; i < sc.files_changed_count; i++) free(sc.files_changed[i]);
    sb_free(&sc.last_error);
    sb_free(&brief);
    sb_free(&final_text);
    sb_free(&err);
    return exit_code;
}

/* ---------- JSONL Event helpers (shared by --mode json & --mode rpc) ---------- */
static void json_emit_line(const char *line) {
    fputs(line, stdout);
    fputc('\n', stdout);
    fflush(stdout);
}

typedef struct RpcQueueNode {
    char *req_id;
    char *text;
    struct RpcQueueNode *next;
} RpcQueueNode;

typedef struct RpcQueue {
    RpcQueueNode *head;
    RpcQueueNode *tail;
    size_t len;
} RpcQueue;

static bool rpc_q_push_req(RpcQueue *q, const char *req_id, const char *text) {
    if (!q || !text) return false;
    if (q->len >= RPC_MAX_QUEUE_LEN) return false;
    RpcQueueNode *n = (RpcQueueNode *)calloc(1, sizeof(RpcQueueNode));
    if (!n) return false;
    n->req_id = (req_id && req_id[0]) ? pi_strdup(req_id) : NULL;
    n->text = pi_strdup(text);
    if (!q->tail) {
        q->head = q->tail = n;
    } else {
        q->tail->next = n;
        q->tail = n;
    }
    q->len++;
    return true;
}

static bool rpc_q_push(RpcQueue *q, const char *text) {
    return rpc_q_push_req(q, NULL, text);
}

static char *rpc_q_pop_req(RpcQueue *q, char **req_id_out) {
    if (req_id_out) *req_id_out = NULL;
    if (!q || !q->head) return NULL;
    RpcQueueNode *n = q->head;
    q->head = n->next;
    if (!q->head) q->tail = NULL;
    if (q->len > 0) q->len--;
    char *t = n->text;
    if (req_id_out) *req_id_out = n->req_id;
    else free(n->req_id);
    free(n);
    return t;
}

static char *rpc_q_pop(RpcQueue *q) {
    return rpc_q_pop_req(q, NULL);
}

static void rpc_q_free(RpcQueue *q) {
    char *t;
    while ((t = rpc_q_pop(q)) != NULL) free(t);
}

typedef struct RpcState {
    PiAgent *ag;
    StrBuf rx_buf;
    bool stdin_eof;
    bool stdout_broken;
    int stdout_orig_flags;
    bool stdout_flags_saved;
    bool running;
    bool quit;
    bool error_emitted;
    char current_req_id[128];
    int approval_seq;
    bool waiting_approval;
    char waiting_approval_id[64];
    bool approval_resolved;
    bool approval_allow;
    int ask_seq;
    bool waiting_ask;
    char waiting_ask_id[64];
    bool ask_resolved;
    char *ask_result_json;
    RpcQueue pending_cmds;
    RpcQueue steer_queue;
    RpcQueue follow_up_queue;
} RpcState;

static void rpc_mark_stdout_broken(RpcState *rpc) {
    if (!rpc) return;
    rpc->stdout_broken = true;
    rpc->quit = true;
    if (rpc->ag) rpc->ag->abort_flag = 1;
}

static bool rpc_write_all_nonblock(RpcState *rpc, const char *data, size_t len) {
    size_t off = 0;
    int64_t last_progress = pi_now_ms();
    while (off < len) {
        ssize_t n = write(STDOUT_FILENO, data + off, len - off);
        if (n > 0) {
            off += (size_t)n;
            last_progress = pi_now_ms();
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            int64_t elapsed = pi_now_ms() - last_progress;
            if (elapsed >= RPC_WRITE_TIMEOUT_MS) {
                rpc_mark_stdout_broken(rpc);
                return false;
            }
            int wait_ms = (int)(RPC_WRITE_TIMEOUT_MS - elapsed);
            if (wait_ms > 50) wait_ms = 50;
            struct pollfd pfd = { .fd = STDOUT_FILENO, .events = POLLOUT, .revents = 0 };
            int pr = poll(&pfd, 1, wait_ms);
            if (pr < 0 && errno != EINTR) {
                rpc_mark_stdout_broken(rpc);
                return false;
            }
            if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                rpc_mark_stdout_broken(rpc);
                return false;
            }
            continue;
        }
        rpc_mark_stdout_broken(rpc);
        return false;
    }
    return true;
}

static void rpc_emit_line(RpcState *rpc, const char *line) {
    if (!rpc) {
        json_emit_line(line);
        return;
    }
    if (rpc->stdout_broken) return;
    size_t len = line ? strlen(line) : 0;
    if (len > 0 && !rpc_write_all_nonblock(rpc, line, len)) return;
    (void)rpc_write_all_nonblock(rpc, "\n", 1);
}

static void append_req_id(StrBuf *sb, const RpcState *rpc) {
    if (rpc && rpc->current_req_id[0]) {
        sb_puts(sb, ",\"request_id\":");
        json_write_escaped(sb, rpc->current_req_id);
    }
}

static void write_json_args_obj(StrBuf *sb, const char *args_json) {
    if (args_json && args_json[0]) {
        char jerr[128];
        JsonVal *v = json_parse(args_json, jerr, sizeof(jerr));
        if (v && (v->type == JSON_OBJ || v->type == JSON_ARR)) {
            sb_puts(sb, args_json);
            json_free(v);
            return;
        }
        json_free(v);
    }
    sb_puts(sb, "{}");
}

static void j_turn_start(int turn, void *ud) {
    RpcState *rpc = (RpcState *)ud;
    StrBuf sb; sb_init(&sb);
    sb_printf(&sb, "{\"type\":\"turn_start\",\"turn\":%d", turn);
    append_req_id(&sb, rpc);
    sb_putc(&sb, '}');
    rpc_emit_line(rpc, sb.data);
    sb_free(&sb);
}

static void j_text_delta(const char *delta, void *ud) {
    RpcState *rpc = (RpcState *)ud;
    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"type\":\"text_delta\",\"delta\":");
    json_write_escaped(&sb, delta);
    append_req_id(&sb, rpc);
    sb_putc(&sb, '}');
    rpc_emit_line(rpc, sb.data);
    sb_free(&sb);
}

static void j_think_delta(const char *delta, void *ud) {
    RpcState *rpc = (RpcState *)ud;
    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"type\":\"thinking_delta\",\"delta\":");
    json_write_escaped(&sb, delta);
    append_req_id(&sb, rpc);
    sb_putc(&sb, '}');
    rpc_emit_line(rpc, sb.data);
    sb_free(&sb);
}

static void j_tool_start(const char *id, const char *name, const char *args_json, void *ud) {
    RpcState *rpc = (RpcState *)ud;
    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"type\":\"tool_call_start\",\"id\":");
    json_write_escaped(&sb, id);
    sb_puts(&sb, ",\"name\":");
    json_write_escaped(&sb, name);
    sb_puts(&sb, ",\"args\":");
    write_json_args_obj(&sb, args_json);
    append_req_id(&sb, rpc);
    sb_putc(&sb, '}');
    rpc_emit_line(rpc, sb.data);
    sb_free(&sb);
}

static void j_tool_end(const char *id, const char *name, const char *result, bool is_error, int64_t elapsed_ms, void *ud) {
    RpcState *rpc = (RpcState *)ud;
    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"type\":\"tool_call_end\",\"id\":");
    json_write_escaped(&sb, id);
    sb_puts(&sb, ",\"name\":");
    json_write_escaped(&sb, name);
    sb_printf(&sb, ",\"is_error\":%s,\"elapsed_ms\":%lld,\"result\":",
        is_error ? "true" : "false", (long long)elapsed_ms);
    json_write_escaped(&sb, result ? result : "");
    append_req_id(&sb, rpc);
    sb_putc(&sb, '}');
    rpc_emit_line(rpc, sb.data);
    sb_free(&sb);
}

static const PiAgent *g_json_agent = NULL;

static void j_turn_end(const PiUsage *usage, const char *stop_reason, void *ud) {
    RpcState *rpc = (RpcState *)ud;
    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"type\":\"turn_end\",\"stop_reason\":");
    json_write_escaped(&sb, stop_reason ? stop_reason : "stop");
    if (usage) {
        sb_printf(&sb, ",\"usage\":{\"input\":%lld,\"output\":%lld,\"cache_read\":%lld,\"cache_write\":%lld,\"cost\":%.6f}",
            (long long)usage->input_tokens, (long long)usage->output_tokens,
            (long long)usage->cache_read_tokens, (long long)usage->cache_write_tokens,
            usage->cost_usd);
    }
    const PiAgent *mag = (rpc && rpc->ag) ? rpc->ag : g_json_agent;
    if (mag && mag->last_turn_elapsed_ms > 0) {
        sb_printf(&sb, ",\"metrics\":{\"ttft_ms\":%lld,\"elapsed_ms\":%lld,\"tok_per_sec\":%.1f,\"think_chars\":%zu}",
            (long long)mag->last_turn_ttft_ms, (long long)mag->last_turn_elapsed_ms,
            mag->last_turn_tok_per_sec, mag->last_turn_think_chars);
    }
    append_req_id(&sb, rpc);
    sb_putc(&sb, '}');
    rpc_emit_line(rpc, sb.data);
    sb_free(&sb);
}

static void j_error(const char *msg, void *ud) {
    RpcState *rpc = (RpcState *)ud;
    if (rpc) rpc->error_emitted = true;
    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"type\":\"error\",\"message\":");
    json_write_escaped(&sb, msg ? msg : "unknown error");
    append_req_id(&sb, rpc);
    sb_putc(&sb, '}');
    rpc_emit_line(rpc, sb.data);
    sb_free(&sb);
}

static void j_subagent_progress(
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
    RpcState *rpc = (RpcState *)ud;
    StrBuf sb; sb_init(&sb);
    sb_printf(&sb, "{\"type\":\"subagent_progress\",\"done\":%zu,\"total\":%zu,\"active\":%zu,\"ok\":%zu,\"err\":%zu,\"role\":",
        done, total, active, ok_count, err_count);
    json_write_escaped(&sb, role ? role : "worker");
    sb_printf(&sb, ",\"last_ok\":%s,\"elapsed_ms\":%lld",
        last_ok ? "true" : "false", (long long)elapsed_ms);
    if (stats) {
        sb_printf(&sb, ",\"ttft_ms\":%lld,\"tok_per_sec\":%.1f,\"input_tokens\":%lld,\"output_tokens\":%lld,\"cache_read_tokens\":%lld,\"cost_usd\":%.6f",
            (long long)stats->ttft_ms, stats->tok_per_sec,
            (long long)stats->input_tokens, (long long)stats->output_tokens,
            (long long)stats->cache_read_tokens, stats->cost_usd);
    }
    append_req_id(&sb, rpc);
    sb_putc(&sb, '}');
    rpc_emit_line(rpc, sb.data);
    sb_free(&sb);
}

static void j_compact(const char *summary, size_t dropped, size_t kept, bool is_auto, void *ud) {
    RpcState *rpc = (RpcState *)ud;
    StrBuf sb; sb_init(&sb);
    sb_printf(&sb, "{\"type\":\"compaction\",\"auto\":%s,\"dropped\":%zu,\"kept\":%zu,\"summary\":",
        is_auto ? "true" : "false", dropped, kept);
    json_write_escaped(&sb, summary ? summary : "");
    append_req_id(&sb, rpc);
    sb_putc(&sb, '}');
    rpc_emit_line(rpc, sb.data);
    sb_free(&sb);
}

static void emit_session_event(RpcState *rpc, const PiAgent *ag) {
    StrBuf hdr; sb_init(&hdr);
    sb_puts(&hdr, "{\"type\":\"session\",\"id\":");
    json_write_escaped(&hdr, ag->session.session_id ? ag->session.session_id : "");
    sb_puts(&hdr, ",\"path\":");
    json_write_escaped(&hdr, ag->session.path ? ag->session.path : "");
    sb_puts(&hdr, ",\"provider\":");
    json_write_escaped(&hdr, ag->model ? ag->model->provider : "");
    sb_puts(&hdr, ",\"model\":");
    json_write_escaped(&hdr, ag->model ? ag->model->id : "");
    sb_putc(&hdr, '}');
    rpc_emit_line(rpc, hdr.data);
    sb_free(&hdr);
}

int pi_run_json(PiAgent *ag, const char *prompt) {
    emit_session_event(NULL, ag);
    json_emit_line("{\"type\":\"agent_start\"}");

    PiAgentEvents ev = {
        .on_turn_start = j_turn_start,
        .on_text_delta = j_text_delta,
        .on_thinking_delta = j_think_delta,
        .on_tool_start = j_tool_start,
        .on_tool_end = j_tool_end,
        .on_turn_end = j_turn_end,
        .on_error = j_error,
        .on_subagent_progress = j_subagent_progress,
        .on_compact = j_compact,
        .userdata = NULL
    };
    StrBuf err; sb_init(&err);
    g_json_agent = ag;
    bool ok = pi_agent_prompt(ag, prompt, &ev, NULL, &err);
    g_json_agent = NULL;
    sb_free(&err);

    StrBuf end; sb_init(&end);
    sb_printf(&end, "{\"type\":\"agent_end\",\"ok\":%s,\"aborted\":%s,\"hit_max_turns\":%s,\"hit_max_cost\":%s}",
        ok ? "true" : "false", ag->abort_flag ? "true" : "false",
        ag->hit_max_turns ? "true" : "false", ag->hit_max_cost ? "true" : "false");
    json_emit_line(end.data);
    sb_free(&end);
    return ag->hit_max_cost ? 3 : (ag->hit_max_turns ? 2 : (ok ? 0 : 1));
}

/* ---------- Standardized AG-UI / Nala live event stream ---------- */
typedef struct AgUiCtx {
    PiAgent *ag;
    char pending_edit_path[512];
    char pending_edit_id[64];
} AgUiCtx;

static void agui_turn_start(int turn, void *ud) {
    (void)ud;
    StrBuf sb; sb_init(&sb);
    sb_printf(&sb, "{\"event\":\"turn_started\",\"ts_ms\":%lld,\"turn\":%d}", (long long)pi_now_ms(), turn);
    json_emit_line(sb.data);
    sb_free(&sb);
}

static void agui_text_delta(const char *delta, void *ud) {
    (void)ud;
    StrBuf sb; sb_init(&sb);
    sb_printf(&sb, "{\"event\":\"text_delta\",\"ts_ms\":%lld,\"delta\":", (long long)pi_now_ms());
    json_write_escaped(&sb, delta ? delta : "");
    sb_putc(&sb, '}');
    json_emit_line(sb.data);
    sb_free(&sb);
}

static void agui_think_delta(const char *delta, void *ud) {
    (void)ud;
    StrBuf sb; sb_init(&sb);
    sb_printf(&sb, "{\"event\":\"thinking_delta\",\"ts_ms\":%lld,\"delta\":", (long long)pi_now_ms());
    json_write_escaped(&sb, delta ? delta : "");
    sb_putc(&sb, '}');
    json_emit_line(sb.data);
    sb_free(&sb);
}

static void agui_tool_start(const char *id, const char *name, const char *args_json, void *ud) {
    AgUiCtx *ctx = (AgUiCtx *)ud;
    if (ctx && name && (strcmp(name, "write") == 0 || strcmp(name, "edit") == 0)) {
        char jerr[64];
        JsonVal *v = json_parse(args_json ? args_json : "{}", jerr, sizeof(jerr));
        const char *p = v ? json_get_str(v, "path", NULL) : NULL;
        if (p && p[0]) {
            snprintf(ctx->pending_edit_id, sizeof(ctx->pending_edit_id), "%s", id ? id : "");
            snprintf(ctx->pending_edit_path, sizeof(ctx->pending_edit_path), "%s", p);
        }
        json_free(v);
    }
    StrBuf sb; sb_init(&sb);
    sb_printf(&sb, "{\"event\":\"tool_running\",\"ts_ms\":%lld,\"id\":", (long long)pi_now_ms());
    json_write_escaped(&sb, id ? id : "");
    sb_puts(&sb, ",\"name\":");
    json_write_escaped(&sb, name ? name : "");
    sb_puts(&sb, ",\"args\":");
    write_json_args_obj(&sb, args_json);
    sb_putc(&sb, '}');
    json_emit_line(sb.data);
    sb_free(&sb);
}

static void agui_tool_end(const char *id, const char *name, const char *result, bool is_error, int64_t elapsed_ms, void *ud) {
    AgUiCtx *ctx = (AgUiCtx *)ud;
    if (!is_error && ctx && name && (strcmp(name, "write") == 0 || strcmp(name, "edit") == 0)) {
        if (ctx->pending_edit_path[0] && (!id || strcmp(ctx->pending_edit_id, id) == 0)) {
            StrBuf fe; sb_init(&fe);
            sb_printf(&fe, "{\"event\":\"file_edited\",\"ts_ms\":%lld,\"path\":", (long long)pi_now_ms());
            json_write_escaped(&fe, ctx->pending_edit_path);
            sb_puts(&fe, ",\"tool\":");
            json_write_escaped(&fe, name);
            sb_putc(&fe, '}');
            json_emit_line(fe.data);
            sb_free(&fe);
            ctx->pending_edit_path[0] = '\0';
        }
    }
    StrBuf sb; sb_init(&sb);
    sb_printf(&sb, "{\"event\":\"tool_done\",\"ts_ms\":%lld,\"id\":", (long long)pi_now_ms());
    json_write_escaped(&sb, id ? id : "");
    sb_puts(&sb, ",\"name\":");
    json_write_escaped(&sb, name ? name : "");
    sb_printf(&sb, ",\"is_error\":%s,\"elapsed_ms\":%lld,\"result\":",
        is_error ? "true" : "false", (long long)elapsed_ms);
    json_write_escaped(&sb, result ? result : "");
    sb_putc(&sb, '}');
    json_emit_line(sb.data);
    sb_free(&sb);
}

static void agui_turn_end(const PiUsage *usage, const char *stop_reason, void *ud) {
    AgUiCtx *ctx = (AgUiCtx *)ud;
    double total_cost = (ctx && ctx->ag) ? ctx->ag->session.total_usage.cost_usd : 0.0;
    StrBuf sb; sb_init(&sb);
    sb_printf(&sb, "{\"event\":\"cost_tick\",\"ts_ms\":%lld,\"stop_reason\":", (long long)pi_now_ms());
    json_write_escaped(&sb, stop_reason ? stop_reason : "stop");
    sb_printf(&sb, ",\"turn_cost\":%.6f,\"total_cost\":%.6f,\"input\":%lld,\"output\":%lld,\"cache_read\":%lld}",
        usage ? usage->cost_usd : 0.0, total_cost,
        usage ? (long long)usage->input_tokens : 0LL,
        usage ? (long long)usage->output_tokens : 0LL,
        usage ? (long long)usage->cache_read_tokens : 0LL);
    json_emit_line(sb.data);
    sb_free(&sb);
}

static void agui_error(const char *msg, void *ud) {
    (void)ud;
    StrBuf sb; sb_init(&sb);
    sb_printf(&sb, "{\"event\":\"error\",\"ts_ms\":%lld,\"message\":", (long long)pi_now_ms());
    json_write_escaped(&sb, msg ? msg : "unknown error");
    sb_putc(&sb, '}');
    json_emit_line(sb.data);
    sb_free(&sb);
}

static void agui_worker_progress(
    size_t done, size_t total, size_t active, size_t ok_count, size_t err_count,
    const char *role, bool last_ok, int64_t elapsed_ms, const PiSubagentStats *stats, void *ud
) {
    (void)ud;
    StrBuf sb; sb_init(&sb);
    sb_printf(&sb, "{\"event\":\"worker_progress\",\"ts_ms\":%lld,\"done\":%zu,\"total\":%zu,\"active\":%zu,\"ok\":%zu,\"err\":%zu,\"role\":",
        (long long)pi_now_ms(), done, total, active, ok_count, err_count);
    json_write_escaped(&sb, role ? role : "worker");
    sb_printf(&sb, ",\"last_ok\":%s,\"elapsed_ms\":%lld,\"cost_usd\":%.6f}",
        last_ok ? "true" : "false", (long long)elapsed_ms, stats ? stats->cost_usd : 0.0);
    json_emit_line(sb.data);
    sb_free(&sb);
}

static void agui_compact(const char *summary, size_t dropped, size_t kept, bool is_auto, void *ud) {
    (void)ud;
    StrBuf sb; sb_init(&sb);
    sb_printf(&sb, "{\"event\":\"compaction\",\"ts_ms\":%lld,\"auto\":%s,\"dropped\":%zu,\"kept\":%zu,\"summary\":",
        (long long)pi_now_ms(), is_auto ? "true" : "false", dropped, kept);
    json_write_escaped(&sb, summary ? summary : "");
    sb_putc(&sb, '}');
    json_emit_line(sb.data);
    sb_free(&sb);
}

static void agui_state_event(const char *kind, const char *payload_json, void *ud) {
    (void)ud;
    StrBuf sb; sb_init(&sb);
    sb_printf(&sb, "{\"event\":");
    json_write_escaped(&sb, kind ? kind : "state");
    sb_printf(&sb, ",\"ts_ms\":%lld,\"data\":%s}",
        (long long)pi_now_ms(), (payload_json && payload_json[0]) ? payload_json : "{}");
    json_emit_line(sb.data);
    sb_free(&sb);
}

int pi_run_ag_ui(PiAgent *ag, const char *prompt) {
    StrBuf start; sb_init(&start);
    sb_printf(&start, "{\"event\":\"run_started\",\"ts_ms\":%lld,\"session_id\":", (long long)pi_now_ms());
    json_write_escaped(&start, ag->session.session_id ? ag->session.session_id : "");
    sb_puts(&start, ",\"provider\":");
    json_write_escaped(&start, ag->model ? ag->model->provider : "");
    sb_puts(&start, ",\"model\":");
    json_write_escaped(&start, ag->model ? ag->model->id : "");
    sb_putc(&start, '}');
    json_emit_line(start.data);
    sb_free(&start);

    {
        char *wj = pi_agent_workspace_json(ag);
        agui_state_event("workspace_changed", wj, NULL);
        free(wj);
    }
    if (ag->goal.active) {
        char *sj = pi_agent_steps_json(ag);
        agui_state_event("steps_updated", sj, NULL);
        free(sj);
    }

    AgUiCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.ag = ag;
    PiAgentEvents ev = {
        .on_turn_start = agui_turn_start,
        .on_text_delta = agui_text_delta,
        .on_thinking_delta = agui_think_delta,
        .on_tool_start = agui_tool_start,
        .on_tool_end = agui_tool_end,
        .on_turn_end = agui_turn_end,
        .on_error = agui_error,
        .on_subagent_progress = agui_worker_progress,
        .on_compact = agui_compact,
        .on_state_event = agui_state_event,
        .userdata = &ctx
    };
    StrBuf err; sb_init(&err);
    bool ok = pi_agent_prompt(ag, prompt, &ev, NULL, &err);
    sb_free(&err);

    int exit_code = ag->hit_max_cost ? 3 : (ag->hit_max_turns ? 2 : (ok ? 0 : 1));
    const char *status = ag->hit_max_cost ? "max_cost"
                       : (ag->hit_max_turns ? "max_turns" : (ok ? "ok" : "error"));
    StrBuf done; sb_init(&done);
    sb_printf(&done, "{\"event\":\"done\",\"ts_ms\":%lld,\"ok\":%s,\"status\":\"%s\",\"exit_code\":%d,\"total_cost\":%.6f}",
        (long long)pi_now_ms(), ok ? "true" : "false", status, exit_code, ag->session.total_usage.cost_usd);
    json_emit_line(done.data);
    sb_free(&done);
    return exit_code;
}

/* ---------- RPC State & Serialization ---------- */
static void emit_get_state_response(RpcState *rpc, const char *id) {
    PiAgent *ag = rpc->ag;
    const PiUsage *tu = &ag->session.total_usage;
    int ctx_win = ag->model ? ag->model->context_window : 0;
    size_t est_tok = pi_agent_estimate_tokens(ag);
    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"type\":\"response\",\"command\":\"get_state\",\"id\":");
    json_write_escaped(&sb, id);
    sb_puts(&sb, ",\"success\":true,\"data\":{\"provider\":");
    json_write_escaped(&sb, ag->model ? ag->model->provider : "");
    sb_puts(&sb, ",\"model\":");
    json_write_escaped(&sb, ag->model ? ag->model->id : "");
    sb_puts(&sb, ",\"thinking\":");
    json_write_escaped(&sb, pi_thinking_name(ag->thinking));
    sb_puts(&sb, ",\"mode\":");
    json_write_escaped(&sb, ag->mode_name[0] ? ag->mode_name : "default");
    sb_puts(&sb, ",\"cwd\":");
    json_write_escaped(&sb, ag->cwd ? ag->cwd : "");
    sb_puts(&sb, ",\"active_worktree\":");
    json_write_escaped(&sb, (ag->session.checkpoint.active_worktree && ag->session.checkpoint.active_worktree[0])
        ? ag->session.checkpoint.active_worktree : (ag->cwd ? ag->cwd : ""));
    sb_puts(&sb, ",\"active_branch\":");
    json_write_escaped(&sb, ag->session.checkpoint.active_branch ? ag->session.checkpoint.active_branch : "");
    sb_printf(&sb, ",\"workspace_missing\":%s", ag->workspace_missing ? "true" : "false");
    sb_puts(&sb, ",\"session_id\":");
    json_write_escaped(&sb, ag->session.session_id ? ag->session.session_id : "");
    sb_puts(&sb, ",\"session_path\":");
    json_write_escaped(&sb, ag->session.path ? ag->session.path : "");
    sb_puts(&sb, ",\"session_name\":");
    json_write_escaped(&sb, ag->session.name ? ag->session.name : "");
    {
        char *cj = pi_session_checkpoint_to_json(&ag->session);
        sb_printf(&sb,
            ",\"messages\":%zu,\"extensions\":%zu,\"running\":%s,\"tools_enabled\":%s,\"require_approve\":%s"
            ",\"context_window\":%d,\"estimated_tokens\":%zu"
            ",\"total_usage\":{\"input\":%lld,\"output\":%lld,\"cache_read\":%lld,\"cache_write\":%lld,\"cost\":%.6f}"
            ",\"checkpoint\":%s}}",
            ag->session.msg_count,
            ag->ext.ext_count,
            rpc->running ? "true" : "false",
            ag->no_tools ? "false" : "true",
            ag->require_approve ? "true" : "false",
            ctx_win, est_tok,
            (long long)tu->input_tokens, (long long)tu->output_tokens,
            (long long)tu->cache_read_tokens, (long long)tu->cache_write_tokens,
            tu->cost_usd, cj ? cj : "{}");
        free(cj);
    }
    rpc_emit_line(rpc, sb.data);
    sb_free(&sb);
}

static void emit_get_messages_response(RpcState *rpc, const char *id) {
    PiAgent *ag = rpc->ag;
    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"type\":\"response\",\"command\":\"get_messages\",\"id\":");
    json_write_escaped(&sb, id);
    sb_printf(&sb, ",\"success\":true,\"count\":%zu,\"messages\":[", ag->session.msg_count);
    for (size_t i = 0; i < ag->session.msg_count; i++) {
        if (i > 0) sb_putc(&sb, ',');
        const PiMessage *m = &ag->session.messages[i];
        sb_puts(&sb, "{\"role\":");
        json_write_escaped(&sb, pi_role_name(m->role));
        sb_printf(&sb, ",\"timestamp_ms\":%lld,\"blocks\":[", (long long)m->timestamp_ms);
        for (size_t j = 0; j < m->block_count; j++) {
            if (j > 0) sb_putc(&sb, ',');
            const PiContentBlock *b = &m->blocks[j];
            if (b->type == PI_BLOCK_TEXT) {
                sb_puts(&sb, "{\"type\":\"text\",\"text\":");
                json_write_escaped(&sb, b->text ? b->text : "");
                sb_putc(&sb, '}');
            } else if (b->type == PI_BLOCK_THINKING) {
                sb_puts(&sb, "{\"type\":\"thinking\",\"text\":");
                json_write_escaped(&sb, b->text ? b->text : "");
                sb_putc(&sb, '}');
            } else if (b->type == PI_BLOCK_TOOL_CALL) {
                sb_puts(&sb, "{\"type\":\"tool_call\",\"id\":");
                json_write_escaped(&sb, b->id ? b->id : "");
                sb_puts(&sb, ",\"name\":");
                json_write_escaped(&sb, b->name ? b->name : "");
                sb_puts(&sb, ",\"args\":");
                write_json_args_obj(&sb, b->args_json);
                sb_putc(&sb, '}');
            } else if (b->type == PI_BLOCK_TOOL_RESULT) {
                sb_puts(&sb, "{\"type\":\"tool_result\",\"id\":");
                json_write_escaped(&sb, b->id ? b->id : "");
                sb_puts(&sb, ",\"name\":");
                json_write_escaped(&sb, b->name ? b->name : "");
                sb_printf(&sb, ",\"is_error\":%s,\"text\":", b->is_error ? "true" : "false");
                json_write_escaped(&sb, b->text ? b->text : "");
                sb_putc(&sb, '}');
            } else {
                sb_puts(&sb, "{\"type\":\"image\",\"mime_type\":");
                json_write_escaped(&sb, b->mime_type ? b->mime_type : "image/png");
                sb_putc(&sb, '}');
            }
        }
        sb_puts(&sb, "]}");
    }
    sb_puts(&sb, "]}");
    rpc_emit_line(rpc, sb.data);
    sb_free(&sb);
}

static void emit_simple_ack(RpcState *rpc, const char *cmd, const char *id, bool ok, const char *err_msg) {
    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"type\":\"response\",\"command\":");
    json_write_escaped(&sb, cmd);
    sb_puts(&sb, ",\"id\":");
    json_write_escaped(&sb, id);
    sb_printf(&sb, ",\"success\":%s", ok ? "true" : "false");
    if (!ok && err_msg && err_msg[0]) {
        sb_puts(&sb, ",\"error\":");
        json_write_escaped(&sb, err_msg);
    }
    sb_putc(&sb, '}');
    rpc_emit_line(rpc, sb.data);
    sb_free(&sb);
}

static void emit_list_models_response(RpcState *rpc, const char *id, const JsonVal *cmd) {
    const char *prov_f = json_get_str(cmd, "provider", NULL);
    const char *q_f = json_get_str(cmd, "query", NULL);
    bool only_authed = json_get_bool(cmd, "only_authed", false);

    size_t total = 0;
    const PiModelInfo *all = pi_provider_list_all(&total);
    StrBuf items; sb_init(&items);
    size_t matched = 0;
    for (size_t i = 0; i < total; i++) {
        if (prov_f && prov_f[0] && strcmp(all[i].provider, prov_f) != 0) continue;
        if (q_f && q_f[0] && !pi_icontains(all[i].id, q_f) &&
            !(all[i].alias && pi_icontains(all[i].alias, q_f)) &&
            !pi_icontains(all[i].provider, q_f)) continue;
        bool has_auth = pi_model_has_auth(&all[i], NULL);
        if (only_authed && !has_auth) continue;
        if (matched > 0) sb_putc(&items, ',');
        sb_puts(&items, "{\"provider\":");
        json_write_escaped(&items, all[i].provider);
        sb_puts(&items, ",\"id\":");
        json_write_escaped(&items, all[i].id);
        sb_puts(&items, ",\"alias\":");
        if (all[i].alias) json_write_escaped(&items, all[i].alias);
        else sb_puts(&items, "null");
        sb_printf(&items, ",\"context_window\":%d,\"max_output\":%d,\"reasoning\":%s,\"has_auth\":%s}",
            all[i].context_window, all[i].max_output,
            all[i].supports_thinking ? "true" : "false",
            has_auth ? "true" : "false");
        matched++;
    }

    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"type\":\"response\",\"command\":\"list_models\",\"id\":");
    json_write_escaped(&sb, id);
    sb_printf(&sb, ",\"success\":true,\"count\":%zu,\"models\":[%s]}", matched, items.data ? items.data : "");
    rpc_emit_line(rpc, sb.data);
    sb_free(&items);
    sb_free(&sb);
}

static void emit_list_providers_response(RpcState *rpc, const char *cmd_name, const char *id) {
    size_t n = 0;
    const char *const *provs = pi_provider_names(&n);
    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"type\":\"response\",\"command\":");
    json_write_escaped(&sb, cmd_name);
    sb_puts(&sb, ",\"id\":");
    json_write_escaped(&sb, id);
    sb_puts(&sb, ",\"success\":true,\"providers\":[");
    for (size_t i = 0; i < n; i++) {
        if (i > 0) sb_putc(&sb, ',');
        const char *p = provs[i];
        bool is_acp = pi_acp_is_provider(p);
        bool supports_oauth = pi_oauth_supports_provider(p);
        bool configured = false;
        const char *status_lbl = "not configured";
        if (is_acp) {
            configured = pi_acp_cli_available(p, NULL, 0);
            status_lbl = configured ? "official CLI (ACP)" : "not installed";
        } else {
            PiAuthStatus st = pi_auth_status(p, NULL);
            if (st != PI_AUTH_NONE) {
                configured = true;
                status_lbl = pi_auth_status_label(st);
            } else if (strcmp(p, "google-vertex") == 0 && pi_vertex_adc_available()) {
                configured = true;
                status_lbl = "gcloud ADC";
            }
        }
        sb_puts(&sb, "{\"provider\":");
        json_write_escaped(&sb, p);
        sb_printf(&sb, ",\"configured\":%s,\"status\":", configured ? "true" : "false");
        json_write_escaped(&sb, status_lbl);
        sb_printf(&sb, ",\"supports_oauth\":%s,\"is_acp\":%s}",
            supports_oauth ? "true" : "false",
            is_acp ? "true" : "false");
    }
    sb_puts(&sb, "]}");
    rpc_emit_line(rpc, sb.data);
    sb_free(&sb);
}

static void emit_thinking_level_changed(RpcState *rpc, const char *level, const char *prev_level) {
    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"type\":\"thinking_level_changed\",\"level\":");
    json_write_escaped(&sb, level ? level : "off");
    sb_puts(&sb, ",\"previous_level\":");
    json_write_escaped(&sb, prev_level ? prev_level : "off");
    sb_putc(&sb, '}');
    rpc_emit_line(rpc, sb.data);
    sb_free(&sb);
    if (rpc->ag) {
        pi_js_ext_fire_thinking_select(&rpc->ag->js_ext, level ? level : "off", prev_level ? prev_level : "off");
    }
}

static void emit_get_commands_response(RpcState *rpc, const char *id) {
    PiAgent *ag = rpc->ag;
    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"type\":\"response\",\"command\":\"get_commands\",\"id\":");
    json_write_escaped(&sb, id);
    sb_puts(&sb, ",\"success\":true,\"commands\":[");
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
    /* Include discovered skills if any */
    if (!ag->no_skills) {
        StrBuf sk; sb_init(&sk);
        pi_context_list_skills(ag->cwd, &sk);
        if (sk.data && sk.len > 0) {
            char *p = sk.data;
            while (*p) {
                char *nl = strchr(p, '\n');
                if (nl) *nl = '\0';
                char *line = pi_trim_inplace(p);
                if (pi_starts_with(line, "- ")) {
                    const char *nm = line + 2;
                    const char *sep = strchr(nm, ':');
                    if (!first) sb_putc(&sb, ',');
                    first = false;
                    sb_puts(&sb, "{\"name\":");
                    if (sep) json_write_escaped_n(&sb, nm, (size_t)(sep - nm));
                    else json_write_escaped(&sb, nm);
                    sb_puts(&sb, ",\"description\":");
                    json_write_escaped(&sb, sep ? sep + 1 : "");
                    sb_puts(&sb, ",\"source\":\"skill\"}");
                }
                if (!nl) break;
                p = nl + 1;
            }
        }
        sb_free(&sk);
    }
    sb_puts(&sb, "]}");
    rpc_emit_line(rpc, sb.data);
    sb_free(&sb);
}

static char *normalize_ask_response_json(JsonVal *cmd) {
    if (json_get_bool(cmd, "cancelled", false)) {
        return pi_strdup("{\"cancelled\":true}");
    }
    JsonVal *ans_arr = json_obj_get(cmd, "answers");
    if (ans_arr && ans_arr->type == JSON_ARR) {
        StrBuf sb; sb_init(&sb);
        sb_puts(&sb, "{\"answers\":");
        json_stringify(ans_arr, &sb);
        sb_putc(&sb, '}');
        return sb_take(&sb);
    }
    const char *ans = json_get_str(cmd, "answer", "");
    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"answer\":");
    json_write_escaped(&sb, ans);
    sb_putc(&sb, '}');
    return sb_take(&sb);
}

static void rpc_read_stdin_nonblock(RpcState *rpc, int timeout_ms);
static char *rpc_pop_line(RpcState *rpc);
static void rpc_handle_midturn_line(RpcState *rpc, const char *raw_line);

static char *rpc_ext_ask(const char *question_json, void *host_ctx) {
    RpcState *rpc = (RpcState *)host_ctx;
    if (!rpc || rpc->stdout_broken) return NULL;
    char jerr[128];
    JsonVal *q = json_parse(question_json && question_json[0] ? question_json : "{}", jerr, sizeof(jerr));
    if (!q) return NULL;

    rpc->ask_seq++;
    snprintf(rpc->waiting_ask_id, sizeof(rpc->waiting_ask_id), "ask_%d", rpc->ask_seq);
    rpc->waiting_ask = true;
    rpc->ask_resolved = false;
    free(rpc->ask_result_json);
    rpc->ask_result_json = NULL;

    StrBuf ev; sb_init(&ev);
    sb_puts(&ev, "{\"type\":\"ask_request\",\"ask_id\":");
    json_write_escaped(&ev, rpc->waiting_ask_id);
    sb_puts(&ev, ",\"title\":");
    json_write_escaped(&ev, json_get_str(q, "title", "Question"));
    sb_puts(&ev, ",\"question\":");
    json_write_escaped(&ev, json_get_str(q, "question", ""));
    sb_puts(&ev, ",\"options\":");
    JsonVal *opts = json_obj_get(q, "options");
    if (opts && opts->type == JSON_ARR) json_stringify(opts, &ev);
    else sb_puts(&ev, "[]");
    sb_printf(&ev, ",\"multi_select\":%s", json_get_bool(q, "multi_select", false) ? "true" : "false");
    const char *def_ans = json_get_str(q, "default", "");
    if (def_ans[0]) {
        sb_puts(&ev, ",\"default\":");
        json_write_escaped(&ev, def_ans);
    }
    append_req_id(&ev, rpc);
    sb_putc(&ev, '}');
    json_free(q);
    rpc_emit_line(rpc, ev.data);
    sb_free(&ev);

    while (!rpc->ask_resolved && !rpc->ag->abort_flag && !rpc->stdin_eof && !rpc->stdout_broken) {
        rpc_read_stdin_nonblock(rpc, 50);
        char *line;
        while ((line = rpc_pop_line(rpc)) != NULL) {
            rpc_handle_midturn_line(rpc, line);
            free(line);
            if (rpc->stdout_broken) break;
        }
    }
    rpc->waiting_ask = false;
    if (rpc->ask_resolved && rpc->ask_result_json && !rpc->ag->abort_flag && !rpc->stdout_broken) {
        char *out = rpc->ask_result_json;
        rpc->ask_result_json = NULL;
        return out;
    }
    free(rpc->ask_result_json);
    rpc->ask_result_json = NULL;
    return pi_strdup("{\"cancelled\":true}");
}

/* ---------- Non-blocking stdin reader & mid-turn control ---------- */
static void rpc_read_stdin_nonblock(RpcState *rpc, int timeout_ms) {
    if (rpc->stdin_eof || rpc->stdout_broken) return;
    struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN, .revents = 0 };
    int pr = poll(&pfd, 1, timeout_ms);
    if (pr <= 0) return;
    if (pfd.revents & (POLLIN | POLLHUP | POLLERR)) {
        char buf[4096];
        ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
        if (n > 0) {
            if (!sb_putn(&rpc->rx_buf, buf, (size_t)n)) {
                j_error("RPC input buffer allocation failed", rpc);
                sb_reset(&rpc->rx_buf);
                rpc->stdin_eof = true;
                rpc->quit = true;
                return;
            }
            if (rpc->rx_buf.len > RPC_MAX_LINE_BYTES &&
                memchr(rpc->rx_buf.data, '\n', rpc->rx_buf.len) == NULL) {
                j_error("RPC input line exceeds 16 MiB limit", rpc);
                sb_reset(&rpc->rx_buf);
                rpc->stdin_eof = true;
                rpc->quit = true;
                if (rpc->ag) rpc->ag->abort_flag = 1;
            }
        } else if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            rpc->stdin_eof = true;
        }
    }
}

static char *rpc_pop_line(RpcState *rpc) {
    if (!rpc->rx_buf.data || rpc->rx_buf.len == 0) return NULL;
    char *nl = memchr(rpc->rx_buf.data, '\n', rpc->rx_buf.len);
    if (nl) {
        size_t linelen = (size_t)(nl - rpc->rx_buf.data);
        size_t trimmed = linelen;
        while (trimmed > 0 && rpc->rx_buf.data[trimmed - 1] == '\r') trimmed--;
        char *line = pi_strndup(rpc->rx_buf.data, trimmed);
        size_t remain = rpc->rx_buf.len - (linelen + 1);
        if (remain > 0) memmove(rpc->rx_buf.data, nl + 1, remain);
        rpc->rx_buf.len = remain;
        rpc->rx_buf.data[remain] = '\0';
        return line;
    }
    if (rpc->stdin_eof && rpc->rx_buf.len > 0) {
        size_t trimmed = rpc->rx_buf.len;
        while (trimmed > 0 && rpc->rx_buf.data[trimmed - 1] == '\r') trimmed--;
        char *line = pi_strndup(rpc->rx_buf.data, trimmed);
        sb_reset(&rpc->rx_buf);
        return line;
    }
    return NULL;
}

static void rpc_handle_midturn_line(RpcState *rpc, const char *raw_line) {
    const char *t = raw_line;
    while (*t == ' ' || *t == '\t') t++;
    if (!*t) return;

    char jerr[128];
    JsonVal *cmd = json_parse(t, jerr, sizeof(jerr));
    if (!cmd) {
        (void)rpc_q_push(&rpc->pending_cmds, t);
        return;
    }
    const char *id = json_get_str(cmd, "id", "");
    const char *type = json_get_str(cmd, "type", "");

    if (strcmp(type, "abort") == 0 || strcmp(type, "cancel") == 0) {
        rpc->ag->abort_flag = 1;
        emit_simple_ack(rpc, type, id, true, NULL);
    } else if (strcmp(type, "get_state") == 0) {
        emit_get_state_response(rpc, id);
    } else if (strcmp(type, "steer") == 0) {
        const char *msg = json_get_str(cmd, "message", "");
        if (!msg[0]) {
            emit_simple_ack(rpc, "steer", id, false, "empty message");
        } else if (!rpc_q_push(&rpc->steer_queue, msg)) {
            emit_simple_ack(rpc, "steer", id, false, "queue full");
        } else {
            emit_simple_ack(rpc, "steer", id, true, NULL);
        }
    } else if (strcmp(type, "follow_up") == 0) {
        const char *msg = json_get_str(cmd, "message", "");
        if (!msg[0]) {
            emit_simple_ack(rpc, "follow_up", id, false, "empty message");
        } else if (!rpc_q_push_req(&rpc->follow_up_queue, id, msg)) {
            emit_simple_ack(rpc, "follow_up", id, false, "queue full");
        } else {
            emit_simple_ack(rpc, "follow_up", id, true, NULL);
        }
    } else if (strcmp(type, "tool_approval_response") == 0) {
        const char *aid = json_get_str(cmd, "approval_id", "");
        if (!rpc->waiting_approval) {
            emit_simple_ack(rpc, "tool_approval_response", id, false, "no pending approval");
        } else if (aid[0] && strcmp(aid, rpc->waiting_approval_id) != 0) {
            emit_simple_ack(rpc, "tool_approval_response", id, false, "approval_id mismatch");
        } else {
            rpc->approval_allow = json_get_bool(cmd, "allow", false);
            rpc->approval_resolved = true;
            emit_simple_ack(rpc, "tool_approval_response", id, true, NULL);
        }
    } else if (strcmp(type, "ask_response") == 0) {
        const char *aid = json_get_str(cmd, "ask_id", "");
        if (!rpc->waiting_ask) {
            emit_simple_ack(rpc, "ask_response", id, false, "no pending ask");
        } else if (aid[0] && strcmp(aid, rpc->waiting_ask_id) != 0) {
            emit_simple_ack(rpc, "ask_response", id, false, "ask_id mismatch");
        } else {
            free(rpc->ask_result_json);
            rpc->ask_result_json = normalize_ask_response_json(cmd);
            rpc->ask_resolved = true;
            emit_simple_ack(rpc, "ask_response", id, true, NULL);
        }
    } else if (strcmp(type, "set_thinking") == 0) {
        const char *lvl = json_get_str(cmd, "level", "off");
        const char *prev = pi_thinking_name(rpc->ag->thinking);
        PiThinkingLevel tl = rpc->ag->thinking;
        bool ok = pi_parse_thinking(lvl, &tl);
        if (ok) {
            rpc->ag->thinking = tl;
            const char *next = pi_thinking_name(tl);
            if (strcmp(prev, next) != 0) emit_thinking_level_changed(rpc, next, prev);
        }
        StrBuf sb; sb_init(&sb);
        sb_puts(&sb, "{\"type\":\"response\",\"command\":\"set_thinking\",\"id\":");
        json_write_escaped(&sb, id);
        sb_printf(&sb, ",\"success\":%s,\"level\":\"%s\"}", ok ? "true" : "false", pi_thinking_name(rpc->ag->thinking));
        rpc_emit_line(rpc, sb.data);
        sb_free(&sb);
    } else if (strcmp(type, "set_mode") == 0) {
        const char *mn = json_get_str(cmd, "mode", "default");
        const char *prev = pi_thinking_name(rpc->ag->thinking);
        bool ok = pi_agent_set_mode(rpc->ag, mn);
        if (ok) {
            const char *next = pi_thinking_name(rpc->ag->thinking);
            if (strcmp(prev, next) != 0) emit_thinking_level_changed(rpc, next, prev);
        }
        StrBuf sb; sb_init(&sb);
        sb_puts(&sb, "{\"type\":\"response\",\"command\":\"set_mode\",\"id\":");
        json_write_escaped(&sb, id);
        sb_printf(&sb, ",\"success\":%s,\"mode\":", ok ? "true" : "false");
        json_write_escaped(&sb, rpc->ag->mode_name);
        sb_printf(&sb, ",\"thinking\":\"%s\"}", pi_thinking_name(rpc->ag->thinking));
        rpc_emit_line(rpc, sb.data);
        sb_free(&sb);
    } else {
        if (!rpc_q_push(&rpc->pending_cmds, t)) {
            emit_simple_ack(rpc, type, id, false, "queue full");
        }
    }
    json_free(cmd);
}

static void rpc_poll_tick(void *ud) {
    RpcState *rpc = (RpcState *)ud;
    if (!rpc || !rpc->running || rpc->stdout_broken) return;
    rpc_read_stdin_nonblock(rpc, 0);
    char *line;
    while ((line = rpc_pop_line(rpc)) != NULL) {
        rpc_handle_midturn_line(rpc, line);
        free(line);
        if (rpc->stdout_broken) break;
    }
}

static char *rpc_drain_steer(void *ud) {
    RpcState *rpc = (RpcState *)ud;
    return rpc ? rpc_q_pop(&rpc->steer_queue) : NULL;
}

static void rpc_state_event(const char *kind, const char *payload_json, void *ud) {
    RpcState *rpc = (RpcState *)ud;
    if (!rpc) return;
    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"type\":");
    json_write_escaped(&sb, kind ? kind : "state");
    sb_printf(&sb, ",\"data\":%s", (payload_json && payload_json[0]) ? payload_json : "{}");
    append_req_id(&sb, rpc);
    sb_putc(&sb, '}');
    rpc_emit_line(rpc, sb.data);
    sb_free(&sb);
}

static bool rpc_ext_confirm(const char *title, const char *question, void *host_ctx) {
    RpcState *rpc = (RpcState *)host_ctx;
    if (!rpc || rpc->stdout_broken) return false;
    rpc->approval_seq++;
    snprintf(rpc->waiting_approval_id, sizeof(rpc->waiting_approval_id), "appr_%d", rpc->approval_seq);
    rpc->waiting_approval = true;
    rpc->approval_resolved = false;
    rpc->approval_allow = false;

    StrBuf ev; sb_init(&ev);
    sb_puts(&ev, "{\"type\":\"tool_approval_request\",\"approval_id\":");
    json_write_escaped(&ev, rpc->waiting_approval_id);
    sb_puts(&ev, ",\"title\":");
    json_write_escaped(&ev, title ? title : "Tool Approval");
    sb_puts(&ev, ",\"question\":");
    json_write_escaped(&ev, question ? question : "Allow?");
    if (rpc->ag) {
        if (rpc->ag->pending_approval_tool && rpc->ag->pending_approval_tool[0]) {
            sb_puts(&ev, ",\"tool\":");
            json_write_escaped(&ev, rpc->ag->pending_approval_tool);
            sb_puts(&ev, ",\"args\":");
            write_json_args_obj(&ev, rpc->ag->pending_approval_args);
        }
        sb_puts(&ev, ",\"cwd\":");
        json_write_escaped(&ev, rpc->ag->cwd ? rpc->ag->cwd : "");
        sb_puts(&ev, ",\"active_worktree\":");
        json_write_escaped(&ev, (rpc->ag->session.checkpoint.active_worktree && rpc->ag->session.checkpoint.active_worktree[0])
            ? rpc->ag->session.checkpoint.active_worktree : (rpc->ag->cwd ? rpc->ag->cwd : ""));
        sb_puts(&ev, ",\"branch\":");
        json_write_escaped(&ev, rpc->ag->session.checkpoint.active_branch ? rpc->ag->session.checkpoint.active_branch : "");
    }
    append_req_id(&ev, rpc);
    sb_putc(&ev, '}');
    rpc_emit_line(rpc, ev.data);
    sb_free(&ev);

    while (!rpc->approval_resolved && !rpc->ag->abort_flag && !rpc->stdin_eof && !rpc->stdout_broken) {
        rpc_read_stdin_nonblock(rpc, 50);
        char *line;
        while ((line = rpc_pop_line(rpc)) != NULL) {
            rpc_handle_midturn_line(rpc, line);
            free(line);
            if (rpc->stdout_broken) break;
        }
    }
    bool allow = rpc->approval_resolved && rpc->approval_allow && !rpc->ag->abort_flag && !rpc->stdout_broken;
    rpc->waiting_approval = false;
    return allow;
}

static void rpc_exec_single_prompt(RpcState *rpc, const char *req_id, const char *msg) {
    PiAgent *ag = rpc->ag;
    snprintf(rpc->current_req_id, sizeof(rpc->current_req_id), "%s", req_id ? req_id : "");
    rpc->running = true;
    rpc->error_emitted = false;
    ag->abort_flag = 0;

    StrBuf start; sb_init(&start);
    sb_puts(&start, "{\"type\":\"agent_start\"");
    append_req_id(&start, rpc);
    sb_putc(&start, '}');
    rpc_emit_line(rpc, start.data);
    sb_free(&start);

    PiAgentEvents ev = {
        .on_turn_start = j_turn_start,
        .on_text_delta = j_text_delta,
        .on_thinking_delta = j_think_delta,
        .on_tool_start = j_tool_start,
        .on_tool_end = j_tool_end,
        .on_turn_end = j_turn_end,
        .on_error = j_error,
        .on_subagent_progress = j_subagent_progress,
        .on_compact = j_compact,
        .on_state_event = rpc_state_event,
        .userdata = rpc
    };
    StrBuf err; sb_init(&err);
    bool ok = pi_agent_prompt(ag, msg ? msg : "", &ev, NULL, &err);
    if (!ok && !rpc->error_emitted && err.len > 0) {
        j_error(err.data, rpc);
    }
    sb_free(&err);

    StrBuf end; sb_init(&end);
    sb_printf(&end, "{\"type\":\"agent_end\",\"ok\":%s,\"aborted\":%s,\"hit_max_turns\":%s",
        ok ? "true" : "false", ag->abort_flag ? "true" : "false",
        ag->hit_max_turns ? "true" : "false");
    append_req_id(&end, rpc);
    sb_putc(&end, '}');
    rpc_emit_line(rpc, end.data);
    sb_free(&end);

    rpc->running = false;
    rpc->current_req_id[0] = '\0';
}

/* Iterative follow-up drain (prevents unbounded C stack recursion). */
static void rpc_run_prompt(RpcState *rpc, const char *req_id, const char *msg, bool emit_ack) {
    PiAgent *ag = rpc->ag;
    if (emit_ack) {
        emit_simple_ack(rpc, "prompt", req_id ? req_id : "", true, NULL);
    }
    char *cur_rid = pi_strdup(req_id ? req_id : "");
    char *cur_msg = pi_strdup(msg ? msg : "");

    for (;;) {
        rpc_exec_single_prompt(rpc, cur_rid, cur_msg);
        free(cur_msg);
        cur_msg = NULL;

        /* Discard any leftover steers so they cannot leak into unrelated future prompts. */
        rpc_q_free(&rpc->steer_queue);

        if (ag->abort_flag || rpc->stdout_broken || rpc->quit) {
            rpc_q_free(&rpc->follow_up_queue);
            break;
        }
        char *fu_rid = NULL;
        char *fu = rpc_q_pop_req(&rpc->follow_up_queue, &fu_rid);
        if (!fu) {
            free(fu_rid);
            break;
        }
        if (fu_rid && fu_rid[0]) {
            free(cur_rid);
            cur_rid = fu_rid;
        } else {
            free(fu_rid);
        }
        cur_msg = fu;
    }

    free(cur_rid);
    free(cur_msg);
}

static void rpc_dispatch_command(RpcState *rpc, const char *raw_line) {
    PiAgent *ag = rpc->ag;
    char *trimmed_copy = pi_strdup(raw_line);
    char *trimmed = pi_trim_inplace(trimmed_copy);
    if (!trimmed[0]) { free(trimmed_copy); return; }

    char jerr[128];
    JsonVal *cmd = json_parse(trimmed, jerr, sizeof(jerr));
    free(trimmed_copy);
    if (!cmd) {
        j_error(jerr, rpc);
        return;
    }

    const char *id = json_get_str(cmd, "id", "");
    const char *type = json_get_str(cmd, "type", "");

    if (strcmp(type, "get_state") == 0) {
        emit_get_state_response(rpc, id);
    } else if (strcmp(type, "get_commands") == 0) {
        emit_get_commands_response(rpc, id);
    } else if (strcmp(type, "set_model") == 0) {
        const char *prov = json_get_str(cmd, "provider", NULL);
        const char *mod = json_get_str(cmd, "model", NULL);
        char merr[256] = {0};
        bool ok = pi_agent_set_model(ag, prov, mod, NULL, merr, sizeof(merr));
        StrBuf sb; sb_init(&sb);
        sb_puts(&sb, "{\"type\":\"response\",\"command\":\"set_model\",\"id\":");
        json_write_escaped(&sb, id);
        sb_printf(&sb, ",\"success\":%s", ok ? "true" : "false");
        if (ok) {
            sb_puts(&sb, ",\"provider\":");
            json_write_escaped(&sb, ag->model ? ag->model->provider : "");
            sb_puts(&sb, ",\"model\":");
            json_write_escaped(&sb, ag->model ? ag->model->id : "");
            sb_printf(&sb, ",\"thinking\":\"%s\"", pi_thinking_name(ag->thinking));
        } else {
            sb_puts(&sb, ",\"error\":");
            json_write_escaped(&sb, merr[0] ? merr : "failed to set model");
        }
        sb_putc(&sb, '}');
        rpc_emit_line(rpc, sb.data);
        sb_free(&sb);
    } else if (strcmp(type, "set_thinking") == 0) {
        const char *lvl = json_get_str(cmd, "level", "off");
        const char *prev = pi_thinking_name(ag->thinking);
        PiThinkingLevel tl = ag->thinking;
        bool ok = pi_parse_thinking(lvl, &tl);
        if (ok) {
            ag->thinking = tl;
            const char *next = pi_thinking_name(tl);
            if (strcmp(prev, next) != 0) emit_thinking_level_changed(rpc, next, prev);
        }
        StrBuf sb; sb_init(&sb);
        sb_puts(&sb, "{\"type\":\"response\",\"command\":\"set_thinking\",\"id\":");
        json_write_escaped(&sb, id);
        sb_printf(&sb, ",\"success\":%s,\"level\":\"%s\"}", ok ? "true" : "false", pi_thinking_name(ag->thinking));
        rpc_emit_line(rpc, sb.data);
        sb_free(&sb);
    } else if (strcmp(type, "set_mode") == 0) {
        const char *mn = json_get_str(cmd, "mode", "default");
        const char *prev = pi_thinking_name(ag->thinking);
        bool ok = pi_agent_set_mode(ag, mn);
        if (ok) {
            const char *next = pi_thinking_name(ag->thinking);
            if (strcmp(prev, next) != 0) emit_thinking_level_changed(rpc, next, prev);
        }
        StrBuf sb; sb_init(&sb);
        sb_puts(&sb, "{\"type\":\"response\",\"command\":\"set_mode\",\"id\":");
        json_write_escaped(&sb, id);
        sb_printf(&sb, ",\"success\":%s,\"mode\":", ok ? "true" : "false");
        json_write_escaped(&sb, ag->mode_name);
        sb_printf(&sb, ",\"thinking\":\"%s\"}", pi_thinking_name(ag->thinking));
        rpc_emit_line(rpc, sb.data);
        sb_free(&sb);
    } else if (strcmp(type, "set_cwd") == 0) {
        const char *ncwd = json_get_str(cmd, "cwd", "");
        char cerr[256] = {0};
        bool ok = pi_agent_set_cwd(ag, ncwd, cerr, sizeof(cerr));
        StrBuf sb; sb_init(&sb);
        sb_puts(&sb, "{\"type\":\"response\",\"command\":\"set_cwd\",\"id\":");
        json_write_escaped(&sb, id);
        sb_printf(&sb, ",\"success\":%s", ok ? "true" : "false");
        if (ok) {
            sb_puts(&sb, ",\"cwd\":");
            json_write_escaped(&sb, ag->cwd ? ag->cwd : "");
        } else {
            sb_puts(&sb, ",\"error\":");
            json_write_escaped(&sb, cerr);
        }
        sb_putc(&sb, '}');
        rpc_emit_line(rpc, sb.data);
        sb_free(&sb);
        if (ok) {
            char *wj = pi_agent_workspace_json(ag);
            rpc_state_event("workspace_changed", wj, rpc);
            free(wj);
            char *cj = pi_session_checkpoint_to_json(&ag->session);
            rpc_state_event("checkpoint_updated", cj, rpc);
            free(cj);
        }
    } else if (strcmp(type, "set_tools") == 0) {
        const char *tools_spec = json_get_str(cmd, "tools", NULL);
        const char *excl_spec = json_get_str(cmd, "exclude", NULL);
        bool has_nt = (json_obj_get(cmd, "no_tools") != NULL);
        bool has_nbt = (json_obj_get(cmd, "no_builtin_tools") != NULL);
        bool has_ap = (json_obj_get(cmd, "approve") != NULL);
        bool has_reset = (tools_spec != NULL || excl_spec != NULL || has_nt || has_nbt);
        if (has_reset) {
            pi_agent_reset_tool_filters(ag);
            pi_agent_configure_tools(
                ag,
                tools_spec,
                excl_spec,
                has_nt ? json_get_bool(cmd, "no_tools", false) : false,
                has_nbt ? json_get_bool(cmd, "no_builtin_tools", false) : false
            );
        }
        if (has_ap) {
            ag->require_approve = json_get_bool(cmd, "approve", false);
        }
        StrBuf sb; sb_init(&sb);
        sb_puts(&sb, "{\"type\":\"response\",\"command\":\"set_tools\",\"id\":");
        json_write_escaped(&sb, id);
        sb_printf(&sb, ",\"success\":true,\"tools_enabled\":%s,\"require_approve\":%s}",
            ag->no_tools ? "false" : "true",
            ag->require_approve ? "true" : "false");
        rpc_emit_line(rpc, sb.data);
        sb_free(&sb);
    } else if (strcmp(type, "set_system_prompt") == 0) {
        const char *ovr = json_obj_get(cmd, "system_prompt") ? json_get_str(cmd, "system_prompt", "") : NULL;
        const char *app = json_obj_get(cmd, "append") ? json_get_str(cmd, "append", "") : NULL;
        pi_agent_set_system_prompt(ag, ovr, app);
        StrBuf sb; sb_init(&sb);
        sb_puts(&sb, "{\"type\":\"response\",\"command\":\"set_system_prompt\",\"id\":");
        json_write_escaped(&sb, id);
        sb_printf(&sb, ",\"success\":true,\"length\":%zu}",
            ag->system_prompt ? strlen(ag->system_prompt) : 0);
        rpc_emit_line(rpc, sb.data);
        sb_free(&sb);
    } else if (strcmp(type, "list_tools") == 0) {
        size_t tc = 0;
        PiToolDef *td = pi_agent_build_tools(ag, &tc);
        StrBuf sb; sb_init(&sb);
        sb_puts(&sb, "{\"type\":\"response\",\"command\":\"list_tools\",\"id\":");
        json_write_escaped(&sb, id);
        sb_puts(&sb, ",\"success\":true,\"tools\":[");
        for (size_t i = 0; i < tc; i++) {
            if (i > 0) sb_putc(&sb, ',');
            json_write_escaped(&sb, td[i].name);
        }
        sb_puts(&sb, "]}");
        pi_tools_free_defs(td);
        rpc_emit_line(rpc, sb.data);
        sb_free(&sb);
    } else if (strcmp(type, "list_models") == 0) {
        emit_list_models_response(rpc, id, cmd);
    } else if (strcmp(type, "list_providers") == 0 || strcmp(type, "auth_status") == 0) {
        emit_list_providers_response(rpc, type, id);
    } else if (strcmp(type, "list_sessions") == 0) {
        size_t sc = 0;
        char **list = pi_session_list(ag->cwd, &sc);
        StrBuf sb; sb_init(&sb);
        sb_puts(&sb, "{\"type\":\"response\",\"command\":\"list_sessions\",\"id\":");
        json_write_escaped(&sb, id);
        sb_puts(&sb, ",\"success\":true,\"sessions\":[");
        for (size_t i = 0; i < sc; i++) {
            if (i > 0) sb_putc(&sb, ',');
            const char *base = strrchr(list[i], '/');
            base = base ? base + 1 : list[i];
            PiSessionMeta meta;
            memset(&meta, 0, sizeof(meta));
            (void)pi_session_read_meta(list[i], &meta);
            sb_puts(&sb, "{\"path\":");
            json_write_escaped(&sb, list[i]);
            sb_puts(&sb, ",\"filename\":");
            json_write_escaped(&sb, base);
            sb_puts(&sb, ",\"session_id\":");
            json_write_escaped(&sb, meta.session_id ? meta.session_id : "");
            sb_puts(&sb, ",\"name\":");
            json_write_escaped(&sb, meta.name ? meta.name : "");
            sb_printf(&sb, ",\"msg_count\":%zu,\"mtime\":%lld}",
                meta.msg_count, (long long)meta.mtime_sec);
            pi_session_free_meta(&meta);
        }
        sb_puts(&sb, "]}");
        pi_session_free_list(list, sc);
        rpc_emit_line(rpc, sb.data);
        sb_free(&sb);
    } else if (strcmp(type, "load_session") == 0) {
        const char *spec = json_get_str(cmd, "session", NULL);
        if (!spec || !spec[0]) spec = json_get_str(cmd, "path", NULL);
        char *resolved = spec ? pi_session_resolve_path(ag->cwd, spec) : NULL;
        bool ok = false;
        if (resolved) {
            if (pi_js_ext_fire_session_before(&ag->js_ext, "session_before_switch", resolved)) {
                ok = pi_session_load(&ag->session, resolved);
                if (ok) {
                    StrBuf wwarn; sb_init(&wwarn);
                    (void)pi_agent_apply_session_workspace(ag, &wwarn);
                    if (wwarn.len > 0) fprintf(stderr, "%s\n", wwarn.data);
                    sb_free(&wwarn);
                    pi_js_ext_fire_session_event(&ag->js_ext, "session_tree", resolved);
                }
            }
        }
        StrBuf sb; sb_init(&sb);
        sb_puts(&sb, "{\"type\":\"response\",\"command\":\"load_session\",\"id\":");
        json_write_escaped(&sb, id);
        sb_printf(&sb, ",\"success\":%s", ok ? "true" : "false");
        if (ok) {
            sb_puts(&sb, ",\"session_id\":");
            json_write_escaped(&sb, ag->session.session_id ? ag->session.session_id : "");
            sb_puts(&sb, ",\"path\":");
            json_write_escaped(&sb, ag->session.path ? ag->session.path : "");
            sb_puts(&sb, ",\"name\":");
            json_write_escaped(&sb, ag->session.name ? ag->session.name : "");
            sb_printf(&sb, ",\"count\":%zu", ag->session.msg_count);
        } else {
            sb_puts(&sb, ",\"error\":");
            json_write_escaped(&sb, resolved ? "invalid session file" : "session not found");
        }
        sb_putc(&sb, '}');
        free(resolved);
        rpc_emit_line(rpc, sb.data);
        sb_free(&sb);
        if (ok) {
            char *wj = pi_agent_workspace_json(ag);
            rpc_state_event("workspace_changed", wj, rpc);
            free(wj);
            char *cj = pi_session_checkpoint_to_json(&ag->session);
            rpc_state_event("checkpoint_updated", cj, rpc);
            free(cj);
            if (ag->session.checkpoint.bg_job_count > 0) {
                char *bj = pi_agent_bg_jobs_json();
                rpc_state_event("bg_job_updated", bj, rpc);
                free(bj);
            }
        }
    } else if (strcmp(type, "compact") == 0) {
        const char *focus = json_get_str(cmd, "instructions", NULL);
        if (!focus || !focus[0]) focus = json_get_str(cmd, "focus", NULL);
        StrBuf sum; sb_init(&sum);
        bool ok = pi_agent_compact_ex(ag, (focus && focus[0]) ? focus : NULL, &sum);
        StrBuf sb; sb_init(&sb);
        sb_puts(&sb, "{\"type\":\"response\",\"command\":\"compact\",\"id\":");
        json_write_escaped(&sb, id);
        sb_printf(&sb, ",\"success\":%s,\"ctx_tokens\":%lld,\"summary\":",
            ok ? "true" : "false", (long long)ag->last_turn_ctx_tokens);
        json_write_escaped(&sb, sum.data ? sum.data : "");
        sb_putc(&sb, '}');
        rpc_emit_line(rpc, sb.data);
        sb_free(&sb);
        sb_free(&sum);
    } else if (strcmp(type, "fork") == 0) {
        char ferr[128] = {0};
        const char *sid_before = ag->session.session_id ? ag->session.session_id : "";
        bool ok = pi_js_ext_fire_session_before(&ag->js_ext, "session_before_fork", sid_before) &&
                  pi_js_ext_fire_session_before(&ag->js_ext, "session_before_tree", sid_before) &&
                  pi_session_fork(&ag->session, ag->model ? ag->model->id : "", ferr, sizeof(ferr));
        if (ok) pi_js_ext_fire_session_event(&ag->js_ext, "session_tree", ag->session.session_id ? ag->session.session_id : "");
        StrBuf sb; sb_init(&sb);
        sb_puts(&sb, "{\"type\":\"response\",\"command\":\"fork\",\"id\":");
        json_write_escaped(&sb, id);
        sb_printf(&sb, ",\"success\":%s,\"session_id\":", ok ? "true" : "false");
        json_write_escaped(&sb, ag->session.session_id ? ag->session.session_id : "");
        sb_puts(&sb, ",\"path\":");
        json_write_escaped(&sb, ag->session.path ? ag->session.path : "");
        sb_putc(&sb, '}');
        rpc_emit_line(rpc, sb.data);
        sb_free(&sb);
    } else if (strcmp(type, "set_name") == 0) {
        const char *nm = json_get_str(cmd, "name", "");
        bool ok = pi_session_set_name(&ag->session, nm);
        if (ok) pi_js_ext_fire_session_event(&ag->js_ext, "session_info_changed", ag->session.name ? ag->session.name : "");
        StrBuf sb; sb_init(&sb);
        sb_puts(&sb, "{\"type\":\"response\",\"command\":\"set_name\",\"id\":");
        json_write_escaped(&sb, id);
        sb_printf(&sb, ",\"success\":%s,\"name\":", ok ? "true" : "false");
        json_write_escaped(&sb, ag->session.name ? ag->session.name : "");
        sb_putc(&sb, '}');
        rpc_emit_line(rpc, sb.data);
        sb_free(&sb);
    } else if (strcmp(type, "get_messages") == 0) {
        emit_get_messages_response(rpc, id);
    } else if (strcmp(type, "get_metrics") == 0) {
        char *mj = pi_agent_metrics_json(ag);
        StrBuf sb; sb_init(&sb);
        sb_puts(&sb, "{\"type\":\"response\",\"command\":\"get_metrics\",\"id\":");
        json_write_escaped(&sb, id);
        sb_puts(&sb, ",\"success\":true,\"data\":");
        sb_puts(&sb, mj ? mj : "{}");
        sb_putc(&sb, '}');
        free(mj);
        rpc_emit_line(rpc, sb.data);
        sb_free(&sb);
    } else if (strcmp(type, "export_metrics") == 0) {
        const char *mpath = json_get_str(cmd, "path", "");
        bool ok = mpath[0] ? pi_agent_export_metrics(ag, mpath) : false;
        StrBuf sb; sb_init(&sb);
        sb_puts(&sb, "{\"type\":\"response\",\"command\":\"export_metrics\",\"id\":");
        json_write_escaped(&sb, id);
        sb_printf(&sb, ",\"success\":%s,\"path\":", ok ? "true" : "false");
        json_write_escaped(&sb, mpath);
        sb_putc(&sb, '}');
        rpc_emit_line(rpc, sb.data);
        sb_free(&sb);
    } else if (strcmp(type, "get_capabilities") == 0) {
        char *cj = pi_agent_capabilities_json(ag);
        StrBuf sb; sb_init(&sb);
        sb_puts(&sb, "{\"type\":\"response\",\"command\":\"get_capabilities\",\"id\":");
        json_write_escaped(&sb, id);
        sb_puts(&sb, ",\"success\":true,\"data\":");
        sb_puts(&sb, cj ? cj : "{}");
        sb_putc(&sb, '}');
        free(cj);
        rpc_emit_line(rpc, sb.data);
        sb_free(&sb);
    } else if (strcmp(type, "get_job_events") == 0) {
        uint64_t since = (uint64_t)json_get_num(cmd, "since_seq", 0);
        char *ej = pi_agent_bg_job_events_json(since);
        StrBuf sb; sb_init(&sb);
        sb_puts(&sb, "{\"type\":\"response\",\"command\":\"get_job_events\",\"id\":");
        json_write_escaped(&sb, id);
        sb_puts(&sb, ",\"success\":true,\"data\":");
        sb_puts(&sb, ej ? ej : "{\"latest_seq\":0,\"events\":[]}");
        sb_putc(&sb, '}');
        free(ej);
        rpc_emit_line(rpc, sb.data);
        sb_free(&sb);
    } else if (strcmp(type, "get_ui") == 0) {
        char *snap = pi_js_ext_get_ui_snapshot_json(&ag->js_ext);
        StrBuf sb; sb_init(&sb);
        sb_puts(&sb, "{\"type\":\"response\",\"command\":\"get_ui\",\"id\":");
        json_write_escaped(&sb, id);
        sb_puts(&sb, ",\"success\":true,\"data\":");
        sb_puts(&sb, snap ? snap : "{}");
        sb_putc(&sb, '}');
        free(snap);
        rpc_emit_line(rpc, sb.data);
        sb_free(&sb);
    } else if (strcmp(type, "new_session") == 0) {
        if (!pi_js_ext_fire_session_before(&ag->js_ext, "session_before_switch", "new_session")) {
            emit_simple_ack(rpc, "new_session", id, false, "cancelled by extension");
        } else {
            pi_session_reset(&ag->session);
            pi_acp_close(&ag->acp);
            StrBuf sb; sb_init(&sb);
            sb_puts(&sb, "{\"type\":\"response\",\"command\":\"new_session\",\"id\":");
            json_write_escaped(&sb, id);
            sb_puts(&sb, ",\"success\":true,\"session_id\":");
            json_write_escaped(&sb, ag->session.session_id ? ag->session.session_id : "");
            sb_putc(&sb, '}');
            rpc_emit_line(rpc, sb.data);
            sb_free(&sb);
        }
    } else if (strcmp(type, "abort") == 0 || strcmp(type, "cancel") == 0) {
        ag->abort_flag = 1;
        emit_simple_ack(rpc, type, id, true, NULL);
    } else if (strcmp(type, "steer") == 0) {
        emit_simple_ack(rpc, "steer", id, false, "not running");
    } else if (strcmp(type, "follow_up") == 0) {
        const char *msg = json_get_str(cmd, "message", "");
        if (!msg[0]) {
            emit_simple_ack(rpc, "follow_up", id, false, "empty message");
        } else {
            emit_simple_ack(rpc, "follow_up", id, true, NULL);
            rpc_run_prompt(rpc, id, msg, false);
        }
    } else if (strcmp(type, "tool_approval_response") == 0) {
        emit_simple_ack(rpc, "tool_approval_response", id, false, "no pending approval");
    } else if (strcmp(type, "ask_response") == 0) {
        emit_simple_ack(rpc, "ask_response", id, false, "no pending ask");
    } else if (strcmp(type, "prompt") == 0) {
        const char *msg = json_get_str(cmd, "message", "");
        rpc_run_prompt(rpc, id, msg, true);
    } else if (strcmp(type, "shutdown") == 0) {
        emit_simple_ack(rpc, "shutdown", id, true, NULL);
        rpc->quit = true;
    } else {
        const PiExtRpcCommand *cext = pi_ext_find_rpc_command(&ag->ext, type);
        bool has_jsext = pi_js_ext_has_rpc_command(&ag->js_ext, type);
        if (cext || has_jsext) {
            bool rerr = false;
            char *res = cext
                ? cext->execute(raw_line, cext->userdata, &rerr)
                : pi_js_ext_exec_rpc_command(&ag->js_ext, type, raw_line, &rerr);
            StrBuf sb; sb_init(&sb);
            sb_puts(&sb, "{\"type\":\"response\",\"command\":");
            json_write_escaped(&sb, type);
            sb_puts(&sb, ",\"id\":");
            json_write_escaped(&sb, id);
            sb_printf(&sb, ",\"success\":%s", rerr ? "false" : "true");
            if (rerr) {
                sb_puts(&sb, ",\"error\":");
                json_write_escaped(&sb, res ? res : "extension RPC command failed");
            } else {
                sb_puts(&sb, ",\"data\":");
                if (res && res[0]) {
                    char pjerr[128];
                    JsonVal *pv = json_parse(res, pjerr, sizeof(pjerr));
                    if (pv) {
                        sb_puts(&sb, res);
                        json_free(pv);
                    } else {
                        json_write_escaped(&sb, res);
                    }
                } else {
                    sb_puts(&sb, "null");
                }
            }
            sb_putc(&sb, '}');
            rpc_emit_line(rpc, sb.data);
            sb_free(&sb);
            free(res);
        } else {
            StrBuf sb; sb_init(&sb);
            sb_puts(&sb, "{\"type\":\"response\",\"id\":");
            json_write_escaped(&sb, id);
            sb_puts(&sb, ",\"success\":false,\"error\":\"unknown command\"}");
            rpc_emit_line(rpc, sb.data);
            sb_free(&sb);
        }
    }

    json_free(cmd);
}

static void rpc_on_ui_change(const char *kind, const char *key, const char *payload_json, void *ud) {
    (void)key;
    RpcState *rpc = (RpcState *)ud;
    if (!rpc || !kind) return;
    const char *ev_type = "ui_change";
    if (strcmp(kind, "status") == 0) ev_type = "ui_status";
    else if (strcmp(kind, "widget") == 0) ev_type = "ui_widget";
    else if (strcmp(kind, "title") == 0) ev_type = "ui_title";
    else if (strcmp(kind, "working_message") == 0) ev_type = "ui_working_message";
    else if (strcmp(kind, "overlay") == 0) ev_type = "ui_overlay";

    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"type\":");
    json_write_escaped(&sb, ev_type);
    char jerr[128];
    JsonVal *pv = (payload_json && payload_json[0]) ? json_parse(payload_json, jerr, sizeof(jerr)) : NULL;
    if (pv && pv->type == JSON_OBJ && pv->obj_len > 0) {
        for (size_t i = 0; i < pv->obj_len; i++) {
            sb_putc(&sb, ',');
            json_write_escaped(&sb, pv->obj_pairs[i].key);
            sb_putc(&sb, ':');
            json_stringify(pv->obj_pairs[i].val, &sb);
        }
    }
    json_free(pv);
    sb_putc(&sb, '}');
    rpc_emit_line(rpc, sb.data);
    sb_free(&sb);
}

/* ---------- RPC mode (non-blocking JSONL stdin -> non-blocking JSONL stdout) ---------- */
int pi_run_rpc(PiAgent *ag) {
    RpcState rpc;
    memset(&rpc, 0, sizeof(rpc));
    rpc.ag = ag;
    sb_init(&rpc.rx_buf);

    fflush(stdout);
    int fl = fcntl(STDOUT_FILENO, F_GETFL);
    if (fl >= 0) {
        rpc.stdout_orig_flags = fl;
        rpc.stdout_flags_saved = true;
        (void)fcntl(STDOUT_FILENO, F_SETFL, fl | O_NONBLOCK);
    }

    bool (*old_confirm)(const char *, const char *, void *) = ag->ext.ctx.confirm;
    char *(*old_ask)(const char *, void *) = ag->ext.ctx.ask;
    void *old_host = ag->ext.ctx.host_ctx;
    char *(*old_steer)(void *) = ag->drain_steer;
    void *old_steer_ud = ag->steer_userdata;
    void (*old_ui)(const char *, const char *, const char *, void *) = ag->on_ui_change;
    void *old_ui_ud = ag->ui_change_userdata;

    ag->ext.ctx.confirm = rpc_ext_confirm;
    ag->ext.ctx.ask = rpc_ext_ask;
    ag->ext.ctx.host_ctx = &rpc;
    ag->drain_steer = rpc_drain_steer;
    ag->steer_userdata = &rpc;
    ag->on_ui_change = rpc_on_ui_change;
    ag->ui_change_userdata = &rpc;
    pi_set_poll_tick(rpc_poll_tick, &rpc);

    emit_session_event(&rpc, ag);

    /* Replay any ctx.ui state populated during session_start before RPC started. */
    for (size_t i = 0; i < ag->js_ext.ui_status_count; i++) {
        StrBuf p; sb_init(&p);
        sb_puts(&p, "{\"key\":"); json_write_escaped(&p, ag->js_ext.ui_statuses[i].key);
        sb_puts(&p, ",\"text\":"); json_write_escaped(&p, ag->js_ext.ui_statuses[i].text);
        sb_putc(&p, '}');
        rpc_on_ui_change("status", ag->js_ext.ui_statuses[i].key, p.data, &rpc);
        sb_free(&p);
    }
    for (size_t i = 0; i < ag->js_ext.ui_widget_count; i++) {
        StrBuf p; sb_init(&p);
        sb_puts(&p, "{\"key\":"); json_write_escaped(&p, ag->js_ext.ui_widgets[i].key);
        sb_puts(&p, ",\"placement\":"); json_write_escaped(&p, ag->js_ext.ui_widgets[i].placement);
        sb_puts(&p, ",\"lines\":[");
        for (size_t j = 0; j < ag->js_ext.ui_widgets[i].line_count; j++) {
            if (j > 0) sb_putc(&p, ',');
            json_write_escaped(&p, ag->js_ext.ui_widgets[i].lines[j] ? ag->js_ext.ui_widgets[i].lines[j] : "");
        }
        sb_puts(&p, "]}");
        rpc_on_ui_change("widget", ag->js_ext.ui_widgets[i].key, p.data, &rpc);
        sb_free(&p);
    }
    if (ag->js_ext.ui_title[0]) {
        StrBuf p; sb_init(&p);
        sb_puts(&p, "{\"title\":"); json_write_escaped(&p, ag->js_ext.ui_title); sb_putc(&p, '}');
        rpc_on_ui_change("title", "", p.data, &rpc);
        sb_free(&p);
    }
    if (ag->js_ext.ui_working_msg[0]) {
        StrBuf p; sb_init(&p);
        sb_puts(&p, "{\"message\":"); json_write_escaped(&p, ag->js_ext.ui_working_msg); sb_putc(&p, '}');
        rpc_on_ui_change("working_message", "", p.data, &rpc);
        sb_free(&p);
    }

    while (!rpc.quit && !rpc.stdout_broken) {
        char *queued = rpc_q_pop(&rpc.pending_cmds);
        if (queued) {
            rpc_dispatch_command(&rpc, queued);
            free(queued);
            continue;
        }
        char *line = rpc_pop_line(&rpc);
        if (line) {
            rpc_dispatch_command(&rpc, line);
            free(line);
            continue;
        }
        if (rpc.stdin_eof) break;
        rpc_read_stdin_nonblock(&rpc, 50);
    }

    pi_set_poll_tick(NULL, NULL);
    ag->ext.ctx.confirm = old_confirm;
    ag->ext.ctx.ask = old_ask;
    ag->ext.ctx.host_ctx = old_host;
    ag->drain_steer = old_steer;
    ag->steer_userdata = old_steer_ud;
    ag->on_ui_change = old_ui;
    ag->ui_change_userdata = old_ui_ud;

    if (rpc.stdout_flags_saved) {
        (void)fcntl(STDOUT_FILENO, F_SETFL, rpc.stdout_orig_flags);
    }

    free(rpc.ask_result_json);
    rpc_q_free(&rpc.pending_cmds);
    rpc_q_free(&rpc.steer_queue);
    rpc_q_free(&rpc.follow_up_queue);
    sb_free(&rpc.rx_buf);
    return 0;
}

/* ---------- Regular (non-fullscreen inline) REPL mode ---------- */
int pi_run_regular_repl(PiAgent *ag, const char *initial_prompt) {
    printf("pi-c regular REPL (%s/%s · thinking=%s · mode=%s). Type /help or /quit.\n",
        ag->model ? ag->model->provider : "-",
        ag->model ? ag->model->id : "-",
        pi_thinking_name(ag->thinking),
        ag->mode_name[0] ? ag->mode_name : "default");
    fflush(stdout);

    if (initial_prompt && initial_prompt[0]) {
        pi_run_print(ag, initial_prompt);
    }

    char *line = NULL;
    size_t cap = 0;
    for (;;) {
        printf("\npi> ");
        fflush(stdout);
        ssize_t n = getline(&line, &cap, stdin);
        if (n < 0) break;
        char *t = pi_trim_inplace(line);
        if (!t[0]) continue;
        if (strcmp(t, "/quit") == 0 || strcmp(t, "/exit") == 0) break;
        if (strcmp(t, "/help") == 0) {
            puts("Commands: /model <p/id>, /thinking <lvl>, /mode <default|plan|review|fast>, /compact, /quit");
            continue;
        }
        if (strncmp(t, "/model ", 7) == 0) {
            char merr[256];
            if (pi_agent_set_model(ag, NULL, t + 7, NULL, merr, sizeof(merr))) {
                printf("Model: %s/%s\n", ag->model->provider, ag->model->id);
            } else {
                printf("Error: %s\n", merr);
            }
            continue;
        }
        if (strncmp(t, "/thinking ", 10) == 0) {
            PiThinkingLevel tl;
            if (pi_parse_thinking(t + 10, &tl)) {
                ag->thinking = tl;
                printf("Thinking: %s\n", pi_thinking_name(ag->thinking));
            } else {
                puts("Invalid thinking level (off|minimal|low|medium|high|xhigh)");
            }
            continue;
        }
        if (strncmp(t, "/mode ", 6) == 0) {
            if (pi_agent_set_mode(ag, t + 6)) {
                printf("Mode: %s\n", ag->mode_name);
            } else {
                puts("Invalid mode (default|plan|review|fast)");
            }
            continue;
        }
        if (strcmp(t, "/compact") == 0 || strncmp(t, "/compact ", 9) == 0) {
            const char *focus = (t[8] == ' ') ? pi_trim_inplace(t + 9) : NULL;
            StrBuf sum; sb_init(&sum);
            pi_agent_compact_ex(ag, (focus && focus[0]) ? focus : NULL, &sum);
            puts(sum.data ? sum.data : "Compacted.");
            sb_free(&sum);
            continue;
        }
        pi_run_print(ag, t);
    }
    free(line);
    return 0;
}
