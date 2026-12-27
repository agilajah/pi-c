#include "agent.h"
#include "context.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void pi_agent_refresh_system(PiAgent *ag) {
    free(ag->system_prompt);
    ag->system_prompt = pi_context_build_system_prompt(ag->cwd, &ag->ext);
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
    ag->max_turns = 25;
    if (model) {
        ag->api_key = pi_get_api_key(model->provider, api_key_override);
        ag->base_url = pi_get_base_url(model);
        ag->ext.ctx.model = model->id;
        ag->ext.ctx.provider = model->provider;
    }
    pi_session_init(&ag->session, ag->cwd, persistent);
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
    pi_session_append_msg(&ag->session, &umsg, NULL);
    pi_msg_free(&umsg);
    sb_free(&full_prompt);

    size_t tool_count = 0;
    PiToolDef *tool_defs = pi_tools_build_defs(&ag->ext, &tool_count);
    bool ok = true;

    for (int turn = 1; turn <= ag->max_turns; turn++) {
        if (ag->abort_flag) {
            if (err_buf) sb_puts(err_buf, "aborted");
            ok = false;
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

        /* Execute each requested tool call and append tool results */
        PiMessage tmsg;
        pi_msg_init(&tmsg, PI_ROLE_TOOL);
        for (size_t i = 0; i < amsg.block_count; i++) {
            const PiContentBlock *b = &amsg.blocks[i];
            if (b->type != PI_BLOCK_TOOL_CALL) continue;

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
                res = pi_tools_execute(ag->cwd, &ag->ext, b->name, b->args_json, &ag->abort_flag, &is_err);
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
        }
        pi_session_append_msg(&ag->session, &tmsg, NULL);
        pi_msg_free(&tmsg);
        pi_msg_free(&amsg);
    }

    pi_tools_free_defs(tool_defs);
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
