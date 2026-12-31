#include "subagent.h"
#include "agent.h"
#include "json.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define PI_MAX_SUBAGENT_DEPTH 3
#define PI_MAX_PARALLEL_SUBAGENTS 128
#define PI_DEFAULT_CONCURRENT_SUBAGENTS 8
#define PI_MAX_CONCURRENT_SUBAGENTS 64
#define PI_SUBAGENT_DEFAULT_TIMEOUT_MS 300000
#define PI_SUBAGENT_CAP_MAX (512 * 1024)
#define PI_SUBAGENT_BATCH_CAP_DEFAULT 4096

static size_t resolve_subagent_concurrency(const JsonVal *args) {
    int c = (int)json_get_num(args, "concurrency", 0);
    if (c <= 0) {
        const char *env = getenv("PI_SUBAGENT_CONCURRENCY");
        if (env && env[0]) c = atoi(env);
    }
    if (c <= 0) c = PI_DEFAULT_CONCURRENT_SUBAGENTS;
    if (c < 1) c = 1;
    if (c > PI_MAX_CONCURRENT_SUBAGENTS) c = PI_MAX_CONCURRENT_SUBAGENTS;
    return (size_t)c;
}

static bool str_has_nonspace(const char *s) {
    if (!s) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p > ' ') return true;
    }
    return false;
}

static bool is_transient_subagent_err(const char *msg) {
    if (!msg || !msg[0]) return false;
    return strstr(msg, "429") != NULL ||
           strstr(msg, "500") != NULL ||
           strstr(msg, "502") != NULL ||
           strstr(msg, "503") != NULL ||
           strstr(msg, "504") != NULL ||
           strstr(msg, "529") != NULL ||
           strstr(msg, "timeout") != NULL ||
           strstr(msg, "connection") != NULL;
}

static bool parent_aborted(const PiAgent *parent) {
    return parent && (parent->abort_flag || (parent->abort_ptr && *parent->abort_ptr));
}

static void emit_subagent_progress(
    PiAgent *parent,
    size_t done,
    size_t total,
    size_t active,
    size_t ok_count,
    size_t err_count,
    const char *role,
    bool last_ok,
    int64_t elapsed_ms,
    const PiSubagentStats *stats
) {
    if (!parent) return;
    const char *rname = (role && role[0]) ? role : "worker";
    if (parent->verbose) {
        if (stats && (stats->ttft_ms > 0 || stats->tok_per_sec > 0.0)) {
            fprintf(stderr, "[subagent %zu/%zu ok=%zu err=%zu active=%zu] %s %s (%lldms ttft=%lldms %.0f tok/s)\n",
                done, total, ok_count, err_count, active, rname, last_ok ? "ok" : "err",
                (long long)elapsed_ms, (long long)stats->ttft_ms, stats->tok_per_sec);
        } else {
            fprintf(stderr, "[subagent %zu/%zu ok=%zu err=%zu active=%zu] %s %s (%lldms)\n",
                done, total, ok_count, err_count, active, rname, last_ok ? "ok" : "err", (long long)elapsed_ms);
        }
    }
    if (parent->active_events && parent->active_events->on_subagent_progress) {
        parent->active_events->on_subagent_progress(
            done, total, active, ok_count, err_count, rname, last_ok, elapsed_ms, stats,
            parent->active_events->userdata
        );
    }
    if (pi_js_ext_has_listener(&parent->js_ext, "tool_execution_update")) {
        char buf[256];
        snprintf(buf, sizeof(buf), "[subagent %zu/%zu ok=%zu err=%zu active=%zu] %s %s (%lldms)",
            done, total, ok_count, err_count, active, rname, last_ok ? "ok" : "err", (long long)elapsed_ms);
        pi_js_ext_fire_tool_execution_update(&parent->js_ext, "", "subagent", buf);
    }
}

void pi_subagent_log_init(PiSubagentLog *log) {
    memset(log, 0, sizeof(*log));
}

void pi_subagent_log_free(PiSubagentLog *log) {
    if (!log) return;
    for (size_t i = 0; i < log->count; i++) {
        free(log->items[i].role);
        free(log->items[i].task_preview);
    }
    memset(log, 0, sizeof(*log));
}

void pi_subagent_log_add_ex(PiSubagentLog *log, const char *role, const char *task, bool ok, int64_t elapsed_ms, const PiSubagentStats *stats) {
    if (!log) return;
    if (log->count >= 128) {
        free(log->items[0].role);
        free(log->items[0].task_preview);
        memmove(&log->items[0], &log->items[1], 127 * sizeof(PiSubagentRecord));
        log->count = 127;
    }
    PiSubagentRecord *r = &log->items[log->count++];
    memset(r, 0, sizeof(*r));
    r->role = pi_strdup(role && role[0] ? role : "worker");
    size_t tl = task ? strlen(task) : 0;
    if (tl > 64) tl = 64;
    r->task_preview = task ? pi_strndup(task, tl) : pi_strdup("");
    r->ok = ok;
    r->elapsed_ms = elapsed_ms;
    if (stats) r->stats = *stats;
}

void pi_subagent_log_add(PiSubagentLog *log, const char *role, const char *task, bool ok, int64_t elapsed_ms) {
    pi_subagent_log_add_ex(log, role, task, ok, elapsed_ms, NULL);
}

char *pi_subagent_format_log(const PiSubagentLog *log) {
    StrBuf sb;
    sb_init(&sb);
    if (!log || log->count == 0) {
        sb_puts(&sb, "No subagent runs yet in this session.");
        return sb_take(&sb);
    }
    sb_printf(&sb, "Subagent runs (%zu):\n", log->count);
    for (size_t i = 0; i < log->count; i++) {
        const PiSubagentRecord *r = &log->items[i];
        sb_printf(&sb, "  - [%s] %s (%lld ms",
            r->ok ? "ok" : "err", r->role, (long long)r->elapsed_ms);
        if (r->stats.ttft_ms > 0) sb_printf(&sb, " · ttft %lld ms", (long long)r->stats.ttft_ms);
        if (r->stats.tok_per_sec > 0.0) sb_printf(&sb, " · %.0f tok/s", r->stats.tok_per_sec);
        if (r->stats.input_tokens > 0 || r->stats.output_tokens > 0) {
            sb_printf(&sb, " · ↑%lld ↓%lld", (long long)r->stats.input_tokens, (long long)r->stats.output_tokens);
        }
        if (r->stats.cache_read_tokens > 0) {
            sb_printf(&sb, " · R%lld", (long long)r->stats.cache_read_tokens);
        }
        if (r->stats.cost_usd > 0.0) {
            sb_printf(&sb, " · $%.4f", r->stats.cost_usd);
        }
        sb_printf(&sb, "): %s\n", r->task_preview);
    }
    return sb_take(&sb);
}

static bool model_has_thinking_suffix(const char *spec) {
    if (!spec || !spec[0]) return false;
    const char *colon = strrchr(spec, ':');
    if (!colon || colon == spec) return false;
    PiThinkingLevel tmp;
    return pi_parse_thinking(colon + 1, &tmp);
}

static char *run_single_subagent(
    PiAgent *parent,
    const char *task,
    const char *role,
    const char *provider_opt,
    const char *model_opt,
    const char *thinking_opt,
    const char *tools_opt,
    int max_turns,
    PiSubagentStats *stats_out,
    bool *is_error
) {
    if (is_error) *is_error = false;
    if (stats_out) memset(stats_out, 0, sizeof(*stats_out));
    if (max_turns < 1) max_turns = 15;
    if (max_turns > 30) max_turns = 30;

    PiAgent child;
    const PiModelInfo *use_model = parent->model;
    PiModelInfo custom_m;
    PiThinkingLevel tl = parent->thinking;
    bool explicit_think = model_has_thinking_suffix(model_opt);
    if ((provider_opt && provider_opt[0]) || (model_opt && model_opt[0])) {
        char merr[128] = {0};
        const PiModelInfo *resolved = pi_resolve_model(provider_opt, model_opt, NULL, &tl, &custom_m, merr, sizeof(merr));
        if (!resolved) {
            if (is_error) *is_error = true;
            StrBuf em;
            sb_init(&em);
            sb_printf(&em, "subagent model resolution failed: %s", merr[0] ? merr : "unknown model");
            return sb_take(&em);
        }
        use_model = resolved;
    }

    if (thinking_opt && thinking_opt[0]) {
        if (!pi_parse_thinking(thinking_opt, &tl)) {
            if (is_error) *is_error = true;
            StrBuf em;
            sb_init(&em);
            sb_printf(&em, "invalid subagent thinking level '%s' (expected off|minimal|low|medium|high|xhigh)", thinking_opt);
            return sb_take(&em);
        }
        explicit_think = true;
    }
    if (!explicit_think && use_model && use_model->id && strstr(use_model->id, "ultrafast") != NULL) {
        tl = PI_THINK_OFF;
    }

    bool same_provider = (parent->model && use_model && strcmp(parent->model->provider, use_model->provider) == 0);
    pi_agent_init(&child, parent->cwd, use_model, same_provider ? parent->api_key : NULL, tl, false, false);
    if (use_model == &custom_m) {
        child.custom_model = custom_m;
        child.model = &child.custom_model;
    }
    if (same_provider && parent->base_url) {
        free(child.base_url);
        child.base_url = pi_strdup(parent->base_url);
    }
    child.depth = parent->depth + 1;
    child.max_turns = max_turns;
    child.no_mcp = parent->no_mcp;
    child.no_skills = true;
    child.no_context_files = true;
    child.verbose = parent->verbose;
    if (tools_opt && pi_strcasecmp(tools_opt, "all") == 0) {
        /* Keep full toolset explicitly requested by caller. */
    } else if (tools_opt && pi_strcasecmp(tools_opt, "readonly") == 0) {
        (void)pi_agent_configure_tools(&child, "read,grep,find,ls", NULL, false, false);
    } else if (tools_opt && tools_opt[0]) {
        (void)pi_agent_configure_tools(&child, tools_opt, NULL, false, false);
    } else {
        (void)pi_agent_configure_tools(&child, "read,edit,write,bash,grep,find,ls", NULL, false, false);
    }
    pi_agent_refresh_system(&child);

    /* Inherit safety & control plane from parent agent. */
    child.require_approve = parent->require_approve;
    child.ext.ctx.confirm = parent->ext.ctx.confirm;
    child.ext.ctx.host_ctx = parent->ext.ctx.host_ctx;
    child.drain_steer = parent->drain_steer;
    child.steer_userdata = parent->steer_userdata;
    child.abort_ptr = parent->abort_ptr ? parent->abort_ptr : &parent->abort_flag;
    child.ext.ctx.abort_flag = child.abort_ptr;
    child.root_ag = parent->root_ag ? parent->root_ag : parent;

    StrBuf out, err;
    sb_init(&out);
    sb_init(&err);
    int64_t t0 = pi_now_ms();
    bool ok = pi_agent_prompt(&child, task, NULL, &out, &err);

    /* Retry up to 2x with backoff on transient first-turn errors (429/5xx/timeout/connection). */
    const int backoff_ms[2] = { 400, 1200 };
    for (int rtry = 0; rtry < 2; rtry++) {
        if (ok || parent_aborted(parent) || child.session.msg_count > 1 || !is_transient_subagent_err(err.data)) {
            break;
        }
        (void)poll(NULL, 0, backoff_ms[rtry]);
        sb_reset(&out);
        sb_reset(&err);
        ok = pi_agent_prompt(&child, task, NULL, &out, &err);
    }

    /* Anti-empty synthesis: if the worker finished cleanly without text, force 1 tool-less summary turn. */
    if (ok && !parent_aborted(parent) && !str_has_nonspace(out.data)) {
        child.no_tools = true;
        child.max_turns = 1;
        StrBuf syn_err;
        sb_init(&syn_err);
        sb_reset(&out);
        (void)pi_agent_prompt(&child, "Summarize your findings and final answer concisely now without calling any tools.", NULL, &out, &syn_err);
        sb_free(&syn_err);
        if (!str_has_nonspace(out.data)) {
            sb_puts(&out, "(subagent completed without final text output)");
        }
    }

    int64_t elapsed = pi_now_ms() - t0;
    PiSubagentStats st;
    memset(&st, 0, sizeof(st));
    st.ttft_ms = child.last_turn_ttft_ms;
    st.tok_per_sec = child.last_turn_tok_per_sec;
    st.input_tokens = child.session.total_usage.input_tokens;
    st.output_tokens = child.session.total_usage.output_tokens;
    st.cache_read_tokens = child.session.total_usage.cache_read_tokens;
    st.cost_usd = child.session.total_usage.cost_usd;
    if (stats_out) *stats_out = st;
    pi_agent_free(&child);

    pi_subagent_log_add_ex(&parent->subagent_log, role, task, ok, elapsed, &st);

    StrBuf res;
    sb_init(&res);
    if (!ok) {
        if (is_error) *is_error = true;
        sb_printf(&res, "[subagent:%s error] %s", role && role[0] ? role : "worker", err.data ? err.data : "failed");
    } else {
        sb_printf(&res, "[subagent:%s]\n%s", role && role[0] ? role : "worker", out.data ? out.data : "");
    }
    sb_free(&out);
    sb_free(&err);
    return sb_take(&res);
}

typedef struct SubProc {
    size_t idx;
    pid_t pid;
    int fd;
    StrBuf cap;
    int64_t t0;
    int64_t deadline;
    bool aborted;
    bool timed_out;
    bool truncated;
} SubProc;

static void kill_and_reap_subproc(pid_t pid) {
    if (kill(-pid, SIGKILL) != 0 && errno == ESRCH) {
        (void)kill(pid, SIGKILL);
    }
    int wst = 0;
    int64_t end_ms = pi_now_ms() + 1000;
    while (pi_now_ms() < end_ms) {
        if (waitpid(pid, &wst, WNOHANG) != 0) return;
        struct pollfd p = { .fd = -1, .events = 0, .revents = 0 };
        (void)poll(&p, 0, 20);
    }
    (void)kill(pid, SIGKILL);
    (void)waitpid(pid, &wst, 0);
}

static void close_inherited_parent_fds(PiAgent *parent) {
    if (!parent) return;
    if (parent->acp.stdin_fd >= 0) { close(parent->acp.stdin_fd); parent->acp.stdin_fd = -1; }
    if (parent->acp.stdout_fd >= 0) { close(parent->acp.stdout_fd); parent->acp.stdout_fd = -1; }
    if (parent->acp.stderr_fd >= 0) { close(parent->acp.stderr_fd); parent->acp.stderr_fd = -1; }
    parent->acp.pid = -1;
    parent->acp.connected = false;
    parent->acp.session_ready = false;
    for (size_t i = 0; i < parent->mcp.server_count; i++) {
        if (parent->mcp.servers[i].stdin_fd >= 0) {
            close(parent->mcp.servers[i].stdin_fd);
            parent->mcp.servers[i].stdin_fd = -1;
        }
        if (parent->mcp.servers[i].stdout_fd >= 0) {
            close(parent->mcp.servers[i].stdout_fd);
            parent->mcp.servers[i].stdout_fd = -1;
        }
        parent->mcp.servers[i].pid = -1;
        parent->mcp.servers[i].connected = false;
    }
}

char *pi_subagent_exec(PiAgent *parent, const char *args_json, bool *is_error) {
    if (is_error) *is_error = false;
    if (!parent) {
        if (is_error) *is_error = true;
        return pi_strdup("subagent parent unavailable");
    }
    if (parent->depth >= PI_MAX_SUBAGENT_DEPTH) {
        if (is_error) *is_error = true;
        return pi_strdup("subagent max nesting depth (3) reached");
    }

    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) {
        if (is_error) *is_error = true;
        return pi_strdup(jerr);
    }

    int default_timeout = (int)json_get_num(args, "timeout_ms", PI_SUBAGENT_DEFAULT_TIMEOUT_MS);
    if (default_timeout < 1000) default_timeout = 1000;
    if (default_timeout > 600000) default_timeout = 600000;

    JsonVal *tasks = json_obj_get(args, "tasks");
    if (tasks && tasks->type == JSON_ARR && json_arr_len(tasks) > 0) {
        size_t n = json_arr_len(tasks);
        if (n > PI_MAX_PARALLEL_SUBAGENTS) n = PI_MAX_PARALLEL_SUBAGENTS;
        size_t max_conc = resolve_subagent_concurrency(args);
        int req_cap = (int)json_get_num(args, "max_output_chars", 0);
        size_t per_cap = (req_cap > 0)
            ? (size_t)req_cap
            : (n > 8 ? PI_SUBAGENT_BATCH_CAP_DEFAULT : PI_SUBAGENT_CAP_MAX);
        if (per_cap < 256) per_cap = 256;
        if (per_cap > PI_SUBAGENT_CAP_MAX) per_cap = PI_SUBAGENT_CAP_MAX;

        char **task_strs = (char **)calloc(n, sizeof(char *));
        char **roles = (char **)calloc(n, sizeof(char *));
        char **providers = (char **)calloc(n, sizeof(char *));
        char **models = (char **)calloc(n, sizeof(char *));
        char **thinkings = (char **)calloc(n, sizeof(char *));
        char **tools_arr = (char **)calloc(n, sizeof(char *));
        int *turns = (int *)calloc(n, sizeof(int));
        int *timeouts = (int *)calloc(n, sizeof(int));
        char **results = (char **)calloc(n, sizeof(char *));
        bool *oks = (bool *)calloc(n, sizeof(bool));
        int64_t *elapsed_arr = (int64_t *)calloc(n, sizeof(int64_t));
        PiSubagentStats *stats_arr = (PiSubagentStats *)calloc(n, sizeof(PiSubagentStats));

        for (size_t i = 0; i < n; i++) {
            JsonVal *it = json_arr_get(tasks, i);
            const char *t = json_get_str(it, "task", "");
            const char *r = json_get_str(it, "role", "worker");
            const char *pv = json_get_str(it, "provider", NULL);
            const char *m = json_get_str(it, "model", NULL);
            const char *th = json_get_str(it, "thinking", NULL);
            const char *tl_opt = json_get_str(it, "tools", NULL);
            int tm = (int)json_get_num(it, "timeout_ms", default_timeout);
            if (tm < 1000) tm = 1000;
            if (tm > 600000) tm = 600000;
            task_strs[i] = pi_strdup(t);
            roles[i] = pi_strdup(r && r[0] ? r : "worker");
            providers[i] = pv ? pi_strdup(pv) : NULL;
            models[i] = m ? pi_strdup(m) : NULL;
            thinkings[i] = th ? pi_strdup(th) : NULL;
            tools_arr[i] = tl_opt ? pi_strdup(tl_opt) : NULL;
            turns[i] = (int)json_get_num(it, "max_turns", 15);
            timeouts[i] = tm;
        }
        json_free(args);

        /* When approval gating is active, run tasks sequentially in-process so interactive RPC approvals work safely. */
        size_t done_count = 0, ok_count = 0, err_count = 0;
        if (parent->require_approve) {
            for (size_t i = 0; i < n; i++) {
                if (parent_aborted(parent)) {
                    oks[i] = false;
                    results[i] = pi_strdup("[aborted]");
                    done_count++; err_count++;
                    emit_subagent_progress(parent, done_count, n, 0, ok_count, err_count, roles[i], false, 0, NULL);
                    continue;
                }
                int64_t t0 = pi_now_ms();
                bool serr = false;
                results[i] = run_single_subagent(parent, task_strs[i], roles[i], providers[i], models[i], thinkings[i], tools_arr[i], turns[i], &stats_arr[i], &serr);
                elapsed_arr[i] = pi_now_ms() - t0;
                oks[i] = !serr;
                done_count++;
                if (oks[i]) ok_count++; else err_count++;
                emit_subagent_progress(parent, done_count, n, 0, ok_count, err_count, roles[i], oks[i], elapsed_arr[i], &stats_arr[i]);
            }
        } else {
            SubProc procs[PI_MAX_CONCURRENT_SUBAGENTS];
            size_t active = 0;
            size_t next_to_launch = 0;
            size_t cur_limit = max_conc;
            size_t ok_streak = 0;
            int64_t cooldown_until_ms = 0;
            char buf[4096];

            while (next_to_launch < n || active > 0) {
                while (next_to_launch < n && active < cur_limit) {
                    if (parent_aborted(parent)) {
                        size_t i = next_to_launch++;
                        oks[i] = false;
                        results[i] = pi_strdup("[aborted]");
                        done_count++; err_count++;
                        emit_subagent_progress(parent, done_count, n, active, ok_count, err_count, roles[i], false, 0, NULL);
                        continue;
                    }
                    if (pi_now_ms() < cooldown_until_ms) {
                        if (active == 0) (void)poll(NULL, 0, 50);
                        break;
                    }
                    size_t i = next_to_launch++;
                    if (active > 0) (void)poll(NULL, 0, 15); /* light burst stagger */
                    int fds[2];
                    if (pipe(fds) != 0) {
                        results[i] = pi_strdup("pipe() failed");
                        done_count++; err_count++;
                        emit_subagent_progress(parent, done_count, n, active, ok_count, err_count, roles[i], false, 0, NULL);
                        continue;
                    }
                    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
                    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
                    pid_t pid = fork();
                    if (pid < 0) {
                        close(fds[0]); close(fds[1]);
                        results[i] = pi_strdup("fork() failed");
                        done_count++; err_count++;
                        emit_subagent_progress(parent, done_count, n, active, ok_count, err_count, roles[i], false, 0, NULL);
                        continue;
                    }
                    if (pid == 0) {
                        setpgid(0, 0);
                        close(fds[0]);
                        /* Detach stdio & parent daemon handles so child cannot corrupt RPC stdout or hold pipes open. */
                        int devnull = open("/dev/null", O_RDWR);
                        if (devnull >= 0) {
                            dup2(devnull, STDIN_FILENO);
                            dup2(devnull, STDOUT_FILENO);
                            dup2(devnull, STDERR_FILENO);
                            if (devnull > STDERR_FILENO) close(devnull);
                        }
                        pi_set_poll_tick(NULL, NULL);
                        close_inherited_parent_fds(parent);

                        bool serr = false;
                        PiSubagentStats cst;
                        memset(&cst, 0, sizeof(cst));
                        char *sr = run_single_subagent(parent, task_strs[i], roles[i], providers[i], models[i], thinkings[i], tools_arr[i], turns[i], &cst, &serr);
                        unsigned char status_byte = serr ? 1 : 0;
                        ssize_t w0 = write(fds[1], &status_byte, 1);
                        (void)w0;
                        ssize_t w1 = write(fds[1], &cst, sizeof(cst));
                        (void)w1;
                        size_t slen = sr ? strlen(sr) : 0;
                        if (slen > per_cap) slen = per_cap;
                        size_t off = 0;
                        while (off < slen) {
                            ssize_t w = write(fds[1], sr + off, slen - off);
                            if (w <= 0) break;
                            off += (size_t)w;
                        }
                        free(sr);
                        close(fds[1]);
                        _exit(0);
                    }
                    (void)setpgid(pid, pid);
                    close(fds[1]);
                    fcntl(fds[0], F_SETFL, O_NONBLOCK);
                    memset(&procs[active], 0, sizeof(procs[active]));
                    procs[active].idx = i;
                    procs[active].pid = pid;
                    procs[active].fd = fds[0];
                    procs[active].t0 = pi_now_ms();
                    procs[active].deadline = procs[active].t0 + timeouts[i];
                    sb_init(&procs[active].cap);
                    active++;
                }
                if (active == 0) continue;

                struct pollfd pfds[PI_MAX_CONCURRENT_SUBAGENTS];
                for (size_t i = 0; i < active; i++) {
                    pfds[i].fd = procs[i].fd;
                    pfds[i].events = POLLIN;
                    pfds[i].revents = 0;
                }
                int pr = poll(pfds, (nfds_t)active, 50);
                pi_fire_poll_tick();
                if (pr < 0 && errno == EINTR) continue;
                int64_t now = pi_now_ms();
                bool abort_now = parent_aborted(parent);

                size_t i = 0;
                while (i < active) {
                    bool done = false;
                    if (abort_now) {
                        procs[i].aborted = true;
                        done = true;
                    } else if (now >= procs[i].deadline) {
                        procs[i].timed_out = true;
                        done = true;
                    } else if (pr > 0 && (pfds[i].revents & (POLLIN | POLLHUP | POLLERR))) {
                        ssize_t r;
                        size_t hdr_sz = 1 + sizeof(PiSubagentStats);
                        while ((r = read(procs[i].fd, buf, sizeof(buf))) > 0) {
                            if (procs[i].cap.len < per_cap + hdr_sz) {
                                size_t room = (per_cap + hdr_sz) - procs[i].cap.len;
                                size_t take = (size_t)r < room ? (size_t)r : room;
                                sb_putn(&procs[i].cap, buf, take);
                                if ((size_t)r > take) procs[i].truncated = true;
                            } else {
                                procs[i].truncated = true;
                            }
                        }
                        if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) done = true;
                    }
                    if (done) {
                        close(procs[i].fd);
                        if (procs[i].aborted || procs[i].timed_out) {
                            kill_and_reap_subproc(procs[i].pid);
                        } else {
                            int wst = 0;
                            waitpid(procs[i].pid, &wst, 0);
                        }
                        size_t idx = procs[i].idx;
                        elapsed_arr[idx] = pi_now_ms() - procs[i].t0;
                        if (procs[i].aborted) {
                            oks[idx] = false;
                            results[idx] = pi_strdup("[aborted]");
                        } else if (procs[i].timed_out) {
                            oks[idx] = false;
                            results[idx] = pi_strdup("[timed out]");
                        } else if (procs[i].cap.len >= 1 + sizeof(PiSubagentStats)) {
                            size_t hdr_sz = 1 + sizeof(PiSubagentStats);
                            oks[idx] = (procs[i].cap.data[0] == 0);
                            memcpy(&stats_arr[idx], procs[i].cap.data + 1, sizeof(PiSubagentStats));
                            StrBuf out;
                            sb_init(&out);
                            sb_putn(&out, procs[i].cap.data + hdr_sz, procs[i].cap.len - hdr_sz);
                            if (procs[i].truncated) sb_puts(&out, "\n[output truncated]");
                            results[idx] = sb_take(&out);
                        } else {
                            oks[idx] = false;
                            results[idx] = pi_strdup("subagent produced no output");
                        }
                        /* Adaptive 429 auto-throttle */
                        if (!oks[idx] && results[idx] &&
                            (strstr(results[idx], "429") != NULL || pi_icontains(results[idx], "rate limit"))) {
                            cur_limit = cur_limit / 2;
                            if (cur_limit < 2) cur_limit = 2;
                            ok_streak = 0;
                            cooldown_until_ms = pi_now_ms() + 800;
                        } else if (oks[idx]) {
                            ok_streak++;
                            if (ok_streak >= 4 && cur_limit < max_conc) {
                                cur_limit++;
                                ok_streak = 0;
                            }
                        }
                        sb_free(&procs[i].cap);
                        active--;
                        if (i < active) procs[i] = procs[active];
                        done_count++;
                        if (oks[idx]) ok_count++; else err_count++;
                        emit_subagent_progress(parent, done_count, n, active, ok_count, err_count, roles[idx], oks[idx], elapsed_arr[idx], &stats_arr[idx]);
                    } else {
                        i++;
                    }
                }
            }
        }

        StrBuf merged;
        sb_init(&merged);
        bool any_err = false;
        for (size_t i = 0; i < n; i++) {
            pi_subagent_log_add_ex(&parent->subagent_log, roles[i], task_strs[i], oks[i], elapsed_arr[i], &stats_arr[i]);
            if (!oks[i]) any_err = true;
            if (i > 0) sb_puts(&merged, "\n\n");
            sb_printf(&merged, "--- subagent #%zu (%s) ---\n%s", i + 1, roles[i], results[i] ? results[i] : "");
            free(task_strs[i]);
            free(roles[i]);
            free(providers[i]);
            free(models[i]);
            free(thinkings[i]);
            free(tools_arr[i]);
            free(results[i]);
        }
        free(task_strs); free(roles); free(providers); free(models); free(thinkings); free(tools_arr); free(turns); free(timeouts);
        free(results); free(oks); free(elapsed_arr); free(stats_arr);
        if (any_err && is_error) *is_error = true;
        return sb_take(&merged);
    }

    const char *task = json_get_str(args, "task", NULL);
    const char *role = json_get_str(args, "role", "worker");
    const char *provider_opt = json_get_str(args, "provider", NULL);
    const char *model_opt = json_get_str(args, "model", NULL);
    const char *thinking_opt = json_get_str(args, "thinking", NULL);
    const char *tools_opt = json_get_str(args, "tools", NULL);
    int max_turns = (int)json_get_num(args, "max_turns", 15);
    if (!task || !task[0]) {
        json_free(args);
        if (is_error) *is_error = true;
        return pi_strdup("subagent requires 'task' string or 'tasks' array");
    }
    char *task_copy = pi_strdup(task);
    char *role_copy = pi_strdup(role && role[0] ? role : "worker");
    char *provider_copy = provider_opt ? pi_strdup(provider_opt) : NULL;
    char *model_copy = model_opt ? pi_strdup(model_opt) : NULL;
    char *thinking_copy = thinking_opt ? pi_strdup(thinking_opt) : NULL;
    char *tools_copy = tools_opt ? pi_strdup(tools_opt) : NULL;
    json_free(args);

    char *res = run_single_subagent(parent, task_copy, role_copy, provider_copy, model_copy, thinking_copy, tools_copy, max_turns, NULL, is_error);
    free(task_copy);
    free(role_copy);
    free(provider_copy);
    free(model_copy);
    free(thinking_copy);
    free(tools_copy);
    return res;
}
