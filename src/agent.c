#include "agent.h"
#include "context.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void pi_agent_refresh_system(PiAgent *ag) {
    free(ag->system_prompt);
    char *base = pi_context_build_system_prompt(ag->cwd, &ag->ext);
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
}

void pi_agent_load_js_ext(PiAgent *ag, const char *const *extra_files, size_t extra_count) {
    if (!ag) return;
    pi_js_ext_load_dirs(&ag->js_ext, ag->cwd, extra_files, extra_count);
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

PiToolDef *pi_agent_build_tools(const PiAgent *ag, size_t *out_count) {
    size_t base_n = 0;
    PiToolDef *base = pi_tools_build_defs(ag ? &ag->ext : NULL, &base_n);
    size_t js_n = ag ? ag->js_ext.tool_count : 0;
    size_t mcp_n = ag ? ag->mcp.tool_count : 0;
    size_t goal_n = (ag && ag->goal.active) ? 2 : 0;
    size_t total = base_n + js_n + mcp_n + goal_n;

    PiToolDef *defs = (PiToolDef *)calloc(total ? total : 1, sizeof(PiToolDef));
    if (!defs) {
        pi_tools_free_defs(base);
        if (out_count) *out_count = 0;
        return NULL;
    }
    size_t idx = 0;
    for (size_t i = 0; i < base_n; i++) defs[idx++] = base[i];
    pi_tools_free_defs(base);
    if (ag) {
        for (size_t i = 0; i < js_n; i++) {
            defs[idx].name = ag->js_ext.tools[i].name;
            defs[idx].description = ag->js_ext.tools[i].description;
            defs[idx].parameters_json_schema = ag->js_ext.tools[i].params_schema;
            idx++;
        }
        for (size_t i = 0; i < mcp_n; i++) {
            defs[idx].name = ag->mcp.tools[i].full_name;
            defs[idx].description = ag->mcp.tools[i].description;
            defs[idx].parameters_json_schema = ag->mcp.tools[i].input_schema;
            idx++;
        }
        if (goal_n > 0) {
            defs[idx++] = kGoalTools[0];
            defs[idx++] = kGoalTools[1];
        }
    }
    if (out_count) *out_count = total;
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
    if (!pi_ext_fire_tool_call(&bc->ag->ext, tool_name, args_json, &t_block, &t_inj)) {
        sb_free(&t_inj);
        if (is_error) *is_error = true;
        return t_block ? t_block : pi_strdup("blocked by extension");
    }
    free(t_block);
    char *res = pi_agent_exec_tool(bc->ag, tool_name, args_json, is_error);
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
    return res;
}

char *pi_agent_exec_tool(PiAgent *ag, const char *name, const char *args_json, bool *is_error) {
    if (!ag || !name) {
        if (is_error) *is_error = true;
        return pi_strdup("missing tool name");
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
            .abort_flag = &ag->abort_flag
        };
        char *res = pi_codemode_exec(args_json, &host, is_error);
        pi_tools_free_defs(tdefs);
        return res;
    }
    if (strcmp(name, "subagent") == 0) {
        return pi_subagent_exec(ag, args_json, is_error);
    }
    if (pi_goal_is_tool(&ag->goal, name)) {
        char *res = pi_goal_exec_tool(&ag->goal, name, args_json, is_error);
        pi_agent_refresh_system(ag);
        return res;
    }
    if (pi_mcp_has_tool(&ag->mcp, name)) {
        return pi_mcp_call_tool(&ag->mcp, name, args_json, is_error);
    }
    if (pi_js_ext_has_tool(&ag->js_ext, name)) {
        return pi_js_ext_exec_tool(&ag->js_ext, name, args_json, is_error);
    }
    return pi_tools_execute(ag->cwd, &ag->ext, name, args_json, &ag->abort_flag, is_error);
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
    ag->cwd = pi_strdup(cwd ? cwd : ".");
    ag->model = model;
    ag->thinking = thinking;
    ag->max_turns = 64;
    if (model) {
        ag->api_key = pi_get_api_key(model->provider, api_key_override);
        ag->base_url = pi_get_base_url(model);
        ag->ext.ctx.model = model->id;
        ag->ext.ctx.provider = model->provider;
    }
    pi_session_init(&ag->session, ag->cwd, persistent);
    pi_cm_store_init(&ag->cm_store);
    pi_js_ext_init(&ag->js_ext);
    pi_mcp_init(&ag->mcp);
    pi_goal_init(&ag->goal, ag->cwd);
    pi_goal_load(&ag->goal);
    pi_subagent_log_init(&ag->subagent_log);
    pi_ext_runtime_init(&ag->ext, ag->cwd, interactive);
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
    free(ag->cwd);
    free(ag->api_key);
    free(ag->base_url);
    free(ag->system_prompt);
    pi_session_free(&ag->session);
    pi_cm_store_free(&ag->cm_store);
    pi_js_ext_free(&ag->js_ext);
    pi_mcp_free(&ag->mcp);
    pi_goal_free(&ag->goal);
    pi_subagent_log_free(&ag->subagent_log);
    pi_ext_runtime_free(&ag->ext);
    memset(ag, 0, sizeof(*ag));
}

bool pi_agent_set_model(PiAgent *ag, const char *provider_opt, const char *model_opt, const char *api_key_override, char *err_buf, size_t err_cap) {
    PiModelInfo custom;
    PiThinkingLevel tl = ag->thinking;
    const PiModelInfo *m = pi_resolve_model(provider_opt, model_opt, api_key_override, &tl, &custom, err_buf, err_cap);
    if (!m) return false;
    if (m == &custom) {
        ag->custom_model = custom;
        ag->model = &ag->custom_model;
    } else {
        ag->model = m;
    }
    ag->thinking = tl;
    free(ag->api_key);
    ag->api_key = pi_get_api_key(ag->model->provider, api_key_override);
    free(ag->base_url);
    ag->base_url = pi_get_base_url(ag->model);
    ag->ext.ctx.model = ag->model->id;
    ag->ext.ctx.provider = ag->model->provider;
    return true;
}

typedef struct StreamBridgeCtx {
    const PiAgentEvents *ev;
    StrBuf *last_text;
} StreamBridgeCtx;

static void bridge_text(const char *delta, void *ud) {
    StreamBridgeCtx *b = (StreamBridgeCtx *)ud;
    if (b->last_text) sb_puts(b->last_text, delta);
    if (b->ev && b->ev->on_text_delta) b->ev->on_text_delta(delta, b->ev->userdata);
}

static void bridge_think(const char *delta, void *ud) {
    StreamBridgeCtx *b = (StreamBridgeCtx *)ud;
    if (b->ev && b->ev->on_thinking_delta) b->ev->on_thinking_delta(delta, b->ev->userdata);
}

static void bridge_done(const PiUsage *usage, const char *stop_reason, void *ud) {
    StreamBridgeCtx *b = (StreamBridgeCtx *)ud;
    if (b->ev && b->ev->on_turn_end) b->ev->on_turn_end(usage, stop_reason, b->ev->userdata);
}

bool pi_agent_prompt(PiAgent *ag, const char *user_prompt, const PiAgentEvents *events, StrBuf *final_text_out, StrBuf *err_buf) {
    if (!ag || !ag->model) {
        if (err_buf) sb_puts(err_buf, "no model configured");
        return false;
    }
    ag->abort_flag = 0;

    if (ag->session.persistent && !ag->session.path) {
        pi_session_create(&ag->session, ag->model->id);
    }

    char *block_reason = NULL;
    StrBuf injected;
    sb_init(&injected);
    if (!pi_ext_fire_before_turn(&ag->ext, user_prompt, &block_reason, &injected)) {
        if (err_buf) sb_puts(err_buf, block_reason ? block_reason : "blocked by extension");
        if (events && events->on_error) events->on_error(block_reason ? block_reason : "blocked by extension", events->userdata);
        free(block_reason);
        sb_free(&injected);
        return false;
    }

    StrBuf full_prompt;
    sb_init(&full_prompt);
    sb_puts(&full_prompt, user_prompt ? user_prompt : "");
    if (injected.len > 0) {
        sb_puts(&full_prompt, "\n\n");
        sb_puts(&full_prompt, injected.data);
    }
    sb_free(&injected);

    PiMessage umsg;
    pi_msg_init(&umsg, PI_ROLE_USER);
    pi_msg_add_text(&umsg, full_prompt.data);
    pi_context_attach_images(ag->cwd, full_prompt.data, NULL, 0, &umsg);
    pi_session_append_msg(&ag->session, &umsg, NULL);
    pi_msg_free(&umsg);
    sb_free(&full_prompt);

    bool ok = true;
    for (int turn = 1; turn <= ag->max_turns; turn++) {
        size_t tool_count = 0;
        PiToolDef *tool_defs = pi_agent_build_tools(ag, &tool_count);
        if (ag->abort_flag) {
            if (err_buf) sb_puts(err_buf, "aborted");
            ok = false;
            pi_tools_free_defs(tool_defs);
            break;
        }
        if (events && events->on_turn_start) events->on_turn_start(turn, events->userdata);

        StrBuf turn_text;
        sb_init(&turn_text);
        StreamBridgeCtx sbc = { .ev = events, .last_text = &turn_text };
        PiStreamCallbacks cbs = {
            .on_text_delta = bridge_text,
            .on_thinking_delta = bridge_think,
            .on_tool_call_delta = NULL,
            .on_done = bridge_done,
            .userdata = &sbc
        };

        PiMessage amsg;
        PiUsage usage = {0};
        char *stop_reason = NULL;
        StrBuf call_err;
        sb_init(&call_err);

        ok = pi_provider_stream(
            ag->model,
            ag->api_key,
            ag->base_url,
            ag->system_prompt,
            ag->session.messages,
            ag->session.msg_count,
            tool_defs,
            tool_count,
            ag->thinking,
            &cbs,
            &amsg,
            &usage,
            &stop_reason,
            &ag->abort_flag,
            &call_err
        );
        pi_tools_free_defs(tool_defs);

        if (!ok) {
            if (err_buf) sb_puts(err_buf, call_err.data);
            if (events && events->on_error) events->on_error(call_err.data, events->userdata);
            sb_free(&call_err);
            sb_free(&turn_text);
            free(stop_reason);
            pi_msg_free(&amsg);
            break;
        }
        sb_free(&call_err);

        pi_session_append_msg(&ag->session, &amsg, &usage);

        /* Collect tool calls from assistant message */
        size_t n_calls = 0;
        for (size_t i = 0; i < amsg.block_count; i++) {
            if (amsg.blocks[i].type == PI_BLOCK_TOOL_CALL) n_calls++;
        }

        if (n_calls == 0) {
            if (final_text_out) sb_puts(final_text_out, turn_text.data ? turn_text.data : "");
            pi_ext_fire_assistant_done(&ag->ext, turn_text.data ? turn_text.data : "");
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
                        if (!pi_ext_fire_tool_call(&ag->ext, bk->name, bk->args_json, &t_block, &inj[k])) {
                            blocked_res[k] = t_block ? t_block : pi_strdup("blocked by extension");
                        } else {
                            free(t_block);
                            job_map[k] = (int)runnable;
                            jobs[runnable].args_json = bk->args_json;
                            runnable++;
                        }
                    }

                    if (runnable > 0) {
                        pi_tool_bash_batch(ag->cwd, jobs, runnable, &ag->abort_flag);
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

            if (!pi_ext_fire_tool_call(&ag->ext, b->name, b->args_json, &t_block, &t_inj)) {
                is_err = true;
                res = t_block ? t_block : pi_strdup("blocked by extension");
                t_block = NULL;
            } else {
                res = pi_agent_exec_tool(ag, b->name, b->args_json, &is_err);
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
            free(t_block);
            sb_free(&t_inj);

            int64_t elapsed = pi_now_ms() - t0;
            pi_ext_fire_tool_result(&ag->ext, b->name, res, is_err);
            if (events && events->on_tool_end) {
                events->on_tool_end(b->id, b->name, res, is_err, elapsed, events->userdata);
            }
            pi_msg_add_tool_result(&tmsg, b->id, b->name, res, is_err);
            free(res);
            i++;
        }
        pi_session_append_msg(&ag->session, &tmsg, NULL);
        pi_msg_free(&tmsg);
        pi_msg_free(&amsg);
    }

    return ok;
}

bool pi_agent_compact(PiAgent *ag, StrBuf *summary_out) {
    if (!ag || ag->session.msg_count <= 2) {
        if (summary_out) sb_puts(summary_out, "Nothing to compact (conversation is short).");
        return true;
    }
    size_t dropped = ag->session.msg_count;
    StrBuf sum;
    sb_init(&sum);

    /* Attempt AI-powered compaction first when credentials are available. */
    bool used_ai = false;
    if (ag->model && ((ag->api_key && ag->api_key[0]) || ag->model->wire == PI_WIRE_OPENAI)) {
        StrBuf transcript;
        sb_init(&transcript);
        for (size_t i = 0; i < ag->session.msg_count && transcript.len < 24576; i++) {
            const PiMessage *m = &ag->session.messages[i];
            sb_printf(&transcript, "\n[%s]\n", pi_role_name(m->role));
            for (size_t j = 0; j < m->block_count && transcript.len < 24576; j++) {
                const PiContentBlock *b = &m->blocks[j];
                if (b->type == PI_BLOCK_TEXT && b->text) {
                    size_t l = strlen(b->text);
                    if (l > 1200) l = 1200;
                    sb_putn(&transcript, b->text, l);
                    sb_putc(&transcript, '\n');
                } else if (b->type == PI_BLOCK_TOOL_CALL) {
                    sb_printf(&transcript, "[tool_call %s] %s\n", b->name ? b->name : "", b->args_json ? b->args_json : "{}");
                } else if (b->type == PI_BLOCK_TOOL_RESULT && b->text) {
                    size_t l = strlen(b->text);
                    if (l > 400) l = 400;
                    sb_printf(&transcript, "[tool_result %s%s] ", b->name ? b->name : "", b->is_error ? " ERR" : "");
                    sb_putn(&transcript, b->text, l);
                    sb_putc(&transcript, '\n');
                } else if (b->type == PI_BLOCK_IMAGE) {
                    sb_printf(&transcript, "[image %s]\n", b->name ? b->name : "");
                }
            }
        }

        PiMessage req_msg;
        pi_msg_init(&req_msg, PI_ROLE_USER);
        pi_msg_add_text(&req_msg, transcript.data ? transcript.data : "");
        sb_free(&transcript);

        PiMessage resp_msg;
        PiUsage usage = {0};
        char *stop_reason = NULL;
        StrBuf cerr;
        sb_init(&cerr);
        const char *sys_prompt =
            "Summarize this coding session so work can continue seamlessly. Include: "
            "1) Goal, 2) Files modified & key decisions, 3) Errors resolved, 4) Next steps. "
            "Use concise markdown bullets under 300 words.";
        bool ok = pi_provider_stream(
            ag->model,
            ag->api_key,
            ag->base_url,
            sys_prompt,
            &req_msg,
            1,
            NULL,
            0,
            PI_THINK_OFF,
            NULL,
            &resp_msg,
            &usage,
            &stop_reason,
            &ag->abort_flag,
            &cerr
        );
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
                sb_printf(&sum, "Compacted %zu messages (AI summary):\n\n%s", dropped, ai_text.data);
                used_ai = true;
            }
            sb_free(&ai_text);
        }
        pi_msg_free(&resp_msg);
    }

    if (!used_ai) {
        sb_printf(&sum, "Compacted %zu messages:\n", dropped);
        for (size_t i = 0; i < ag->session.msg_count; i++) {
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

    pi_session_append_compaction(&ag->session, sum.data, dropped);
    pi_session_clear_messages(&ag->session);

    PiMessage cm;
    pi_msg_init(&cm, PI_ROLE_USER);
    pi_msg_add_text(&cm, sum.data);
    pi_session_append_msg(&ag->session, &cm, NULL);
    pi_msg_free(&cm);

    if (summary_out) sb_puts(summary_out, sum.data);
    sb_free(&sum);
    return true;
}
