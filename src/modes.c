#include "modes.h"
#include "json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
    return ok ? 0 : 1;
}

/* ---------- JSONL Event mode ---------- */
static void json_emit_line(const char *line) {
    fputs(line, stdout);
    fputc('\n', stdout);
    fflush(stdout);
}

static void j_turn_start(int turn, void *ud) {
    (void)ud;
    StrBuf sb; sb_init(&sb);
    sb_printf(&sb, "{\"type\":\"turn_start\",\"turn\":%d}", turn);
    json_emit_line(sb.data);
    sb_free(&sb);
}

static void j_text_delta(const char *delta, void *ud) {
    (void)ud;
    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"type\":\"text_delta\",\"delta\":");
    json_write_escaped(&sb, delta);
    sb_putc(&sb, '}');
    json_emit_line(sb.data);
    sb_free(&sb);
}

static void j_think_delta(const char *delta, void *ud) {
    (void)ud;
    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"type\":\"thinking_delta\",\"delta\":");
    json_write_escaped(&sb, delta);
    sb_putc(&sb, '}');
    json_emit_line(sb.data);
    sb_free(&sb);
}

static void j_tool_start(const char *id, const char *name, const char *args_json, void *ud) {
    (void)ud;
    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"type\":\"tool_call_start\",\"id\":");
    json_write_escaped(&sb, id);
    sb_puts(&sb, ",\"name\":");
    json_write_escaped(&sb, name);
    sb_puts(&sb, ",\"args\":");
    json_write_escaped(&sb, args_json ? args_json : "{}");
    sb_putc(&sb, '}');
    json_emit_line(sb.data);
    sb_free(&sb);
}

static void j_tool_end(const char *id, const char *name, const char *result, bool is_error, int64_t elapsed_ms, void *ud) {
    (void)ud;
    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"type\":\"tool_call_end\",\"id\":");
    json_write_escaped(&sb, id);
    sb_puts(&sb, ",\"name\":");
    json_write_escaped(&sb, name);
    sb_printf(&sb, ",\"is_error\":%s,\"elapsed_ms\":%lld,\"result\":",
        is_error ? "true" : "false", (long long)elapsed_ms);
    json_write_escaped(&sb, result ? result : "");
    sb_putc(&sb, '}');
    json_emit_line(sb.data);
    sb_free(&sb);
}

static void j_turn_end(const PiUsage *usage, const char *stop_reason, void *ud) {
    (void)ud;
    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"type\":\"turn_end\",\"stop_reason\":");
    json_write_escaped(&sb, stop_reason ? stop_reason : "stop");
    if (usage) {
        sb_printf(&sb, ",\"usage\":{\"input\":%d,\"output\":%d,\"cost\":%.6f}",
            usage->input_tokens, usage->output_tokens, usage->cost_usd);
    }
    sb_putc(&sb, '}');
    json_emit_line(sb.data);
    sb_free(&sb);
}

static void j_error(const char *msg, void *ud) {
    (void)ud;
    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"type\":\"error\",\"message\":");
    json_write_escaped(&sb, msg ? msg : "unknown error");
    sb_putc(&sb, '}');
    json_emit_line(sb.data);
    sb_free(&sb);
}

int pi_run_json(PiAgent *ag, const char *prompt) {
    StrBuf hdr; sb_init(&hdr);
    sb_puts(&hdr, "{\"type\":\"session\",\"id\":");
    json_write_escaped(&hdr, ag->session.session_id ? ag->session.session_id : "");
    sb_puts(&hdr, ",\"model\":");
    json_write_escaped(&hdr, ag->model ? ag->model->id : "");
    sb_putc(&hdr, '}');
    json_emit_line(hdr.data);
    sb_free(&hdr);

    json_emit_line("{\"type\":\"agent_start\"}");

    PiAgentEvents ev = {
        .on_turn_start = j_turn_start,
        .on_text_delta = j_text_delta,
        .on_thinking_delta = j_think_delta,
        .on_tool_start = j_tool_start,
        .on_tool_end = j_tool_end,
        .on_turn_end = j_turn_end,
        .on_error = j_error
    };
    StrBuf err; sb_init(&err);
    bool ok = pi_agent_prompt(ag, prompt, &ev, NULL, &err);
    sb_free(&err);

    StrBuf end; sb_init(&end);
    sb_printf(&end, "{\"type\":\"agent_end\",\"ok\":%s}", ok ? "true" : "false");
    json_emit_line(end.data);
    sb_free(&end);
    return ok ? 0 : 1;
}

/* ---------- RPC mode (JSONL stdin -> JSONL stdout) ---------- */
int pi_run_rpc(PiAgent *ag) {
    PiAgentEvents ev = {
        .on_turn_start = j_turn_start,
        .on_text_delta = j_text_delta,
        .on_thinking_delta = j_think_delta,
        .on_tool_start = j_tool_start,
        .on_tool_end = j_tool_end,
        .on_turn_end = j_turn_end,
        .on_error = j_error
    };

    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, stdin)) >= 0) {
        (void)n;
        char *trimmed = pi_trim_inplace(line);
        if (!trimmed[0]) continue;
        char jerr[128];
        JsonVal *cmd = json_parse(trimmed, jerr, sizeof(jerr));
        if (!cmd) {
            j_error(jerr, NULL);
            continue;
        }
        const char *id = json_get_str(cmd, "id", "");
        const char *type = json_get_str(cmd, "type", "");

        if (strcmp(type, "get_state") == 0) {
            StrBuf sb; sb_init(&sb);
            sb_puts(&sb, "{\"type\":\"response\",\"command\":\"get_state\",\"id\":");
            json_write_escaped(&sb, id);
            sb_puts(&sb, ",\"success\":true,\"data\":{\"provider\":");
            json_write_escaped(&sb, ag->model ? ag->model->provider : "");
            sb_puts(&sb, ",\"model\":");
            json_write_escaped(&sb, ag->model ? ag->model->id : "");
            sb_printf(&sb, ",\"messages\":%zu,\"extensions\":%zu}}", ag->session.msg_count, ag->ext.ext_count);
            json_emit_line(sb.data);
            sb_free(&sb);
        } else if (strcmp(type, "set_model") == 0) {
            const char *prov = json_get_str(cmd, "provider", NULL);
            const char *mod = json_get_str(cmd, "model", NULL);
            char merr[256];
            bool ok = pi_agent_set_model(ag, prov, mod, NULL, merr, sizeof(merr));
            StrBuf sb; sb_init(&sb);
            sb_puts(&sb, "{\"type\":\"response\",\"command\":\"set_model\",\"id\":");
            json_write_escaped(&sb, id);
            sb_printf(&sb, ",\"success\":%s", ok ? "true" : "false");
            if (!ok) {
                sb_puts(&sb, ",\"error\":");
                json_write_escaped(&sb, merr);
            }
            sb_putc(&sb, '}');
            json_emit_line(sb.data);
            sb_free(&sb);
        } else if (strcmp(type, "set_thinking") == 0) {
            const char *lvl = json_get_str(cmd, "level", "off");
            PiThinkingLevel tl = ag->thinking;
            bool ok = pi_parse_thinking(lvl, &tl);
            if (ok) ag->thinking = tl;
            StrBuf sb; sb_init(&sb);
            sb_puts(&sb, "{\"type\":\"response\",\"command\":\"set_thinking\",\"id\":");
            json_write_escaped(&sb, id);
            sb_printf(&sb, ",\"success\":%s,\"level\":\"%s\"}", ok ? "true" : "false", pi_thinking_name(ag->thinking));
            json_emit_line(sb.data);
            sb_free(&sb);
        } else if (strcmp(type, "set_mode") == 0) {
            const char *mn = json_get_str(cmd, "mode", "default");
            bool ok = pi_agent_set_mode(ag, mn);
            StrBuf sb; sb_init(&sb);
            sb_puts(&sb, "{\"type\":\"response\",\"command\":\"set_mode\",\"id\":");
            json_write_escaped(&sb, id);
            sb_printf(&sb, ",\"success\":%s,\"mode\":", ok ? "true" : "false");
            json_write_escaped(&sb, ag->mode_name);
            sb_putc(&sb, '}');
            json_emit_line(sb.data);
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
            json_emit_line(sb.data);
            sb_free(&sb);
        } else if (strcmp(type, "compact") == 0) {
            StrBuf sum; sb_init(&sum);
            bool ok = pi_agent_compact(ag, &sum);
            StrBuf sb; sb_init(&sb);
            sb_puts(&sb, "{\"type\":\"response\",\"command\":\"compact\",\"id\":");
            json_write_escaped(&sb, id);
            sb_printf(&sb, ",\"success\":%s,\"summary\":", ok ? "true" : "false");
            json_write_escaped(&sb, sum.data ? sum.data : "");
            sb_putc(&sb, '}');
            json_emit_line(sb.data);
            sb_free(&sb);
            sb_free(&sum);
        } else if (strcmp(type, "fork") == 0) {
            char ferr[128];
            bool ok = pi_session_fork(&ag->session, ag->model ? ag->model->id : "", ferr, sizeof(ferr));
            StrBuf sb; sb_init(&sb);
            sb_puts(&sb, "{\"type\":\"response\",\"command\":\"fork\",\"id\":");
            json_write_escaped(&sb, id);
            sb_printf(&sb, ",\"success\":%s,\"session_id\":", ok ? "true" : "false");
            json_write_escaped(&sb, ag->session.session_id ? ag->session.session_id : "");
            sb_putc(&sb, '}');
            json_emit_line(sb.data);
            sb_free(&sb);
        } else if (strcmp(type, "set_name") == 0) {
            const char *nm = json_get_str(cmd, "name", "");
            bool ok = pi_session_set_name(&ag->session, nm);
            StrBuf sb; sb_init(&sb);
            sb_puts(&sb, "{\"type\":\"response\",\"command\":\"set_name\",\"id\":");
            json_write_escaped(&sb, id);
            sb_printf(&sb, ",\"success\":%s,\"name\":", ok ? "true" : "false");
            json_write_escaped(&sb, ag->session.name ? ag->session.name : "");
            sb_putc(&sb, '}');
            json_emit_line(sb.data);
            sb_free(&sb);
        } else if (strcmp(type, "get_messages") == 0) {
            StrBuf sb; sb_init(&sb);
            sb_puts(&sb, "{\"type\":\"response\",\"command\":\"get_messages\",\"id\":");
            json_write_escaped(&sb, id);
            sb_printf(&sb, ",\"success\":true,\"count\":%zu}", ag->session.msg_count);
            json_emit_line(sb.data);
            sb_free(&sb);
        } else if (strcmp(type, "new_session") == 0) {
            pi_session_clear_messages(&ag->session);
            StrBuf sb; sb_init(&sb);
            sb_puts(&sb, "{\"type\":\"response\",\"command\":\"new_session\",\"id\":");
            json_write_escaped(&sb, id);
            sb_puts(&sb, ",\"success\":true}");
            json_emit_line(sb.data);
            sb_free(&sb);
        } else if (strcmp(type, "prompt") == 0) {
            const char *msg = json_get_str(cmd, "message", "");
            StrBuf resp; sb_init(&resp);
            sb_puts(&resp, "{\"type\":\"response\",\"command\":\"prompt\",\"id\":");
            json_write_escaped(&resp, id);
            sb_puts(&resp, ",\"success\":true}");
            json_emit_line(resp.data);
            sb_free(&resp);

            StrBuf err; sb_init(&err);
            bool ok = pi_agent_prompt(ag, msg, &ev, NULL, &err);
            sb_free(&err);
            StrBuf end; sb_init(&end);
            sb_printf(&end, "{\"type\":\"agent_end\",\"ok\":%s}", ok ? "true" : "false");
            json_emit_line(end.data);
            sb_free(&end);
        } else if (strcmp(type, "shutdown") == 0) {
            StrBuf sb; sb_init(&sb);
            sb_puts(&sb, "{\"type\":\"response\",\"command\":\"shutdown\",\"id\":");
            json_write_escaped(&sb, id);
            sb_puts(&sb, ",\"success\":true}");
            json_emit_line(sb.data);
            sb_free(&sb);
            json_free(cmd);
            break;
        } else {
            StrBuf sb; sb_init(&sb);
            sb_puts(&sb, "{\"type\":\"response\",\"id\":");
            json_write_escaped(&sb, id);
            sb_puts(&sb, ",\"success\":false,\"error\":\"unknown command\"}");
            json_emit_line(sb.data);
            sb_free(&sb);
        }
        json_free(cmd);
    }
    free(line);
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
        char *tr = pi_trim_inplace(line);
        if (!tr[0]) continue;
        if (tr[0] == '/') {
            char *sp = strchr(tr + 1, ' ');
            char *cmd = sp ? pi_strndup(tr + 1, (size_t)(sp - (tr + 1))) : pi_strdup(tr + 1);
            char *args = sp ? pi_trim_inplace(sp + 1) : (char *)"";
            if (strcmp(cmd, "quit") == 0 || strcmp(cmd, "exit") == 0) {
                free(cmd);
                break;
            } else if (strcmp(cmd, "help") == 0) {
                puts("Commands: /model <id>, /thinking <off|minimal|low|medium|high|xhigh>, /mode <default|plan|review|fast>, /compact, /fork, /name <title>, /templates, /quit");
            } else if (strcmp(cmd, "model") == 0 && args[0]) {
                char merr[256];
                if (pi_agent_set_model(ag, NULL, args, NULL, merr, sizeof(merr))) {
                    printf("Switched to %s/%s\n", ag->model->provider, ag->model->id);
                } else {
                    fprintf(stderr, "error: %s\n", merr);
                }
            } else if (strcmp(cmd, "thinking") == 0 && args[0]) {
                PiThinkingLevel tl;
                if (pi_parse_thinking(args, &tl)) {
                    ag->thinking = tl;
                    printf("Thinking: %s\n", pi_thinking_name(tl));
                } else {
                    fprintf(stderr, "error: valid levels: off, minimal, low, medium, high, xhigh\n");
                }
            } else if (strcmp(cmd, "mode") == 0) {
                if (!args[0]) printf("Mode: %s\n", ag->mode_name);
                else if (pi_agent_set_mode(ag, args)) printf("Mode: %s\n", ag->mode_name);
                else fprintf(stderr, "error: valid modes: default, plan, review, fast\n");
            } else if (strcmp(cmd, "compact") == 0) {
                StrBuf sum; sb_init(&sum);
                pi_agent_compact(ag, &sum);
                puts(sum.data ? sum.data : "");
                sb_free(&sum);
            } else if (strcmp(cmd, "fork") == 0) {
                char ferr[128];
                if (pi_session_fork(&ag->session, ag->model ? ag->model->id : "", ferr, sizeof(ferr))) {
                    printf("Forked session -> %s\n", ag->session.session_id ? ag->session.session_id : "");
                } else {
                    fprintf(stderr, "error: %s\n", ferr);
                }
            } else if (strcmp(cmd, "name") == 0) {
                if (args[0]) {
                    pi_session_set_name(&ag->session, args);
                    printf("Session named: %s\n", args);
                } else {
                    printf("Session name: %s\n", ag->session.name ? ag->session.name : "(unnamed)");
                }
            } else if (strcmp(cmd, "templates") == 0) {
                StrBuf out; sb_init(&out);
                pi_templates_list(&ag->templates, &out);
                fputs(out.data, stdout);
                sb_free(&out);
            } else {
                const PiPromptTemplate *tpl = pi_templates_find(&ag->templates, cmd);
                if (tpl) {
                    char *exp = pi_templates_expand(tpl, args);
                    pi_run_print(ag, exp);
                    free(exp);
                } else {
                    fprintf(stderr, "Unknown command '/%s'. Type /help.\n", cmd);
                }
            }
            free(cmd);
            continue;
        }
        pi_run_print(ag, tr);
    }
    free(line);
    return 0;
}
