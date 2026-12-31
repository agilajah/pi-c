#include "tools.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void default_notify(const char *level, const char *msg, void *host_ctx) {
    (void)host_ctx;
    if (!msg || !msg[0]) return;
    if (level && strcmp(level, "error") == 0) {
        fprintf(stderr, "\x1b[31m[%s] %s\x1b[0m\n", level, msg);
    } else if (level && strcmp(level, "warn") == 0) {
        fprintf(stderr, "\x1b[33m[%s] %s\x1b[0m\n", level, msg);
    } else {
        fprintf(stderr, "\x1b[2m[%s] %s\x1b[0m\n", level ? level : "info", msg);
    }
}

static bool default_confirm(const char *title, const char *question, void *host_ctx) {
    PiExtRuntime *rt = (PiExtRuntime *)host_ctx;
    if (!rt || !rt->ctx.interactive) return false;
    fprintf(stderr, "\n\x1b[33m[%s]\x1b[0m %s [y/N]: ", title ? title : "confirm", question ? question : "Allow?");
    fflush(stderr);
    char buf[32] = {0};
    if (!fgets(buf, sizeof(buf), stdin)) return false;
    return (buf[0] == 'y' || buf[0] == 'Y');
}

static void default_append_note(const char *note, void *host_ctx) {
    PiExtRuntime *rt = (PiExtRuntime *)host_ctx;
    if (!rt || !note || !note[0]) return;
    if (rt->system_notes.len > 0) sb_putc(&rt->system_notes, '\n');
    sb_puts(&rt->system_notes, note);
}

static void api_set_metadata(PiExtApi *api, const char *name, const char *version, const char *description) {
    PiExtRuntime *rt = (PiExtRuntime *)api->runtime;
    if (api->current_ext_idx < 0 || (size_t)api->current_ext_idx >= rt->ext_count) return;
    PiExtMeta *m = &rt->exts[api->current_ext_idx];
    if (name) snprintf(m->name, sizeof(m->name), "%s", name);
    if (version) snprintf(m->version, sizeof(m->version), "%s", version);
    if (description) snprintf(m->description, sizeof(m->description), "%s", description);
}

static int api_register_tool(PiExtApi *api, const PiExtTool *tool) {
    PiExtRuntime *rt = (PiExtRuntime *)api->runtime;
    if (!tool || !tool->name || !tool->execute) return -1;
    if (rt->tool_count >= 64) return -1;
    rt->tools[rt->tool_count++] = *tool;
    return 0;
}

static int api_register_command(PiExtApi *api, const PiExtCommand *cmd) {
    PiExtRuntime *rt = (PiExtRuntime *)api->runtime;
    if (!cmd || !cmd->name || !cmd->execute) return -1;
    if (rt->command_count >= 64) return -1;
    rt->commands[rt->command_count++] = *cmd;
    return 0;
}

static int api_register_rpc_command(PiExtApi *api, const PiExtRpcCommand *cmd) {
    PiExtRuntime *rt = (PiExtRuntime *)api->runtime;
    if (!cmd || !cmd->name || !cmd->execute) return -1;
    if (rt->rpc_command_count >= 64) return -1;
    rt->rpc_commands[rt->rpc_command_count++] = *cmd;
    return 0;
}

static int api_register_hooks(PiExtApi *api, const PiExtHooks *hooks) {
    PiExtRuntime *rt = (PiExtRuntime *)api->runtime;
    if (!hooks || rt->hook_count >= 64) return -1;
    rt->hooks[rt->hook_count++] = *hooks;
    return 0;
}

void pi_ext_runtime_init(PiExtRuntime *rt, const char *cwd, bool interactive) {
    memset(rt, 0, sizeof(*rt));
    sb_init(&rt->system_notes);
    rt->ctx.cwd = cwd;
    rt->ctx.interactive = interactive;
    rt->ctx.notify = default_notify;
    rt->ctx.confirm = default_confirm;
    rt->ctx.append_system_note = default_append_note;
    rt->ctx.host_ctx = rt;
}

void pi_ext_runtime_free(PiExtRuntime *rt) {
    sb_free(&rt->system_notes);
}

/* Generated extension registry */
#define PI_EXT_DECLS
#include "ext_registry.inc"
#undef PI_EXT_DECLS

void pi_ext_load_all(PiExtRuntime *rt) {
    PiExtApi api;
    api.api_version = PI_EXT_API_VERSION;
    api.set_metadata = api_set_metadata;
    api.register_tool = api_register_tool;
    api.register_command = api_register_command;
    api.register_rpc_command = api_register_rpc_command;
    api.register_hooks = api_register_hooks;
    api.runtime = rt;
    api.current_ext_idx = -1;

#define PI_EXT_CALLS
#include "ext_registry.inc"
#undef PI_EXT_CALLS
}

void pi_ext_fire_session_start(PiExtRuntime *rt) {
    for (size_t i = 0; i < rt->hook_count; i++) {
        if (rt->hooks[i].on_session_start) {
            rt->hooks[i].on_session_start(&rt->ctx, rt->hooks[i].userdata);
        }
    }
}

void pi_ext_fire_session_shutdown(PiExtRuntime *rt) {
    for (size_t i = 0; i < rt->hook_count; i++) {
        if (rt->hooks[i].on_session_shutdown) {
            rt->hooks[i].on_session_shutdown(&rt->ctx, rt->hooks[i].userdata);
        }
    }
}

void pi_ext_fire_agent_start(PiExtRuntime *rt, const char *prompt) {
    for (size_t i = 0; i < rt->hook_count; i++) {
        if (rt->hooks[i].on_agent_start) {
            rt->hooks[i].on_agent_start(&rt->ctx, prompt, rt->hooks[i].userdata);
        }
    }
}

void pi_ext_fire_turn_start(PiExtRuntime *rt, int turn) {
    for (size_t i = 0; i < rt->hook_count; i++) {
        if (rt->hooks[i].on_turn_start) {
            rt->hooks[i].on_turn_start(&rt->ctx, turn, rt->hooks[i].userdata);
        }
    }
}

void pi_ext_fire_turn_end(PiExtRuntime *rt, int turn, const char *stop_reason) {
    for (size_t i = 0; i < rt->hook_count; i++) {
        if (rt->hooks[i].on_turn_end) {
            rt->hooks[i].on_turn_end(&rt->ctx, turn, stop_reason, rt->hooks[i].userdata);
        }
    }
}

bool pi_ext_fire_before_turn(PiExtRuntime *rt, const char *prompt, char **reason_out, StrBuf *inject_out) {
    for (size_t i = 0; i < rt->hook_count; i++) {
        if (!rt->hooks[i].on_before_turn) continue;
        PiExtHookResult res = {0};
        rt->hooks[i].on_before_turn(&rt->ctx, prompt, &res, rt->hooks[i].userdata);
        if (res.inject_text && inject_out) {
            if (inject_out->len > 0) sb_putc(inject_out, '\n');
            sb_puts(inject_out, res.inject_text);
        }
        free(res.inject_text);
        if (res.block) {
            if (reason_out) *reason_out = res.reason ? res.reason : pi_strdup("blocked by extension");
            else free(res.reason);
            return false;
        }
        free(res.reason);
    }
    return true;
}

bool pi_ext_fire_tool_call(PiExtRuntime *rt, const char *tool_name, const char *args_json, char **reason_out, StrBuf *inject_out) {
    for (size_t i = 0; i < rt->hook_count; i++) {
        if (!rt->hooks[i].on_tool_call) continue;
        PiExtHookResult res = {0};
        rt->hooks[i].on_tool_call(&rt->ctx, tool_name, args_json, &res, rt->hooks[i].userdata);
        if (res.inject_text && inject_out) {
            if (inject_out->len > 0) sb_putc(inject_out, '\n');
            sb_puts(inject_out, res.inject_text);
        }
        free(res.inject_text);
        if (res.block) {
            if (reason_out) *reason_out = res.reason ? res.reason : pi_strdup("blocked by extension");
            else free(res.reason);
            return false;
        }
        free(res.reason);
    }
    return true;
}

void pi_ext_fire_tool_result(PiExtRuntime *rt, const char *tool_name, const char *result_text, bool is_error) {
    for (size_t i = 0; i < rt->hook_count; i++) {
        if (rt->hooks[i].on_tool_result) {
            rt->hooks[i].on_tool_result(&rt->ctx, tool_name, result_text, is_error, rt->hooks[i].userdata);
        }
    }
}

void pi_ext_fire_assistant_done(PiExtRuntime *rt, const char *text) {
    for (size_t i = 0; i < rt->hook_count; i++) {
        if (rt->hooks[i].on_assistant_done) {
            rt->hooks[i].on_assistant_done(&rt->ctx, text, rt->hooks[i].userdata);
        }
    }
}

const PiExtCommand *pi_ext_find_command(const PiExtRuntime *rt, const char *name) {
    if (!rt || !name) return NULL;
    for (size_t i = 0; i < rt->command_count; i++) {
        if (rt->commands[i].name && strcmp(rt->commands[i].name, name) == 0) {
            return &rt->commands[i];
        }
    }
    return NULL;
}

const PiExtRpcCommand *pi_ext_find_rpc_command(const PiExtRuntime *rt, const char *name) {
    if (!rt || !name) return NULL;
    for (size_t i = 0; i < rt->rpc_command_count; i++) {
        if (rt->rpc_commands[i].name && strcmp(rt->rpc_commands[i].name, name) == 0) {
            return &rt->rpc_commands[i];
        }
    }
    return NULL;
}

bool pi_ext_tool_is_readonly(const PiExtRuntime *rt, const char *name) {
    if (!rt || !name) return false;
    for (size_t i = 0; i < rt->tool_count; i++) {
        if (rt->tools[i].name && strcmp(rt->tools[i].name, name) == 0) {
            return rt->tools[i].is_readonly;
        }
    }
    return false;
}
