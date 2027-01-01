#include "tools.h"
#include "json.h"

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

static char *default_ask(const char *question_json, void *host_ctx) {
    PiExtRuntime *rt = (PiExtRuntime *)host_ctx;
    char err[128];
    JsonVal *q = json_parse(question_json && question_json[0] ? question_json : "{}", err, sizeof(err));
    if (!q) return NULL;
    const char *title = json_get_str(q, "title", "Question");
    const char *question = json_get_str(q, "question", "");
    const char *def_ans = json_get_str(q, "default", "");
    bool multi = json_get_bool(q, "multi_select", false);
    JsonVal *opts = json_obj_get(q, "options");
    size_t opt_n = (opts && opts->type == JSON_ARR) ? json_arr_len(opts) : 0;

    if (!rt || !rt->ctx.interactive) {
        if (def_ans[0]) {
            StrBuf sb; sb_init(&sb);
            sb_puts(&sb, "{\"answer\":");
            json_write_escaped(&sb, def_ans);
            sb_putc(&sb, '}');
            json_free(q);
            return sb_take(&sb);
        }
        json_free(q);
        return NULL;
    }

    fprintf(stderr, "\n\x1b[36m[%s]\x1b[0m %s\n", title[0] ? title : "Question", question);
    for (size_t i = 0; i < opt_n; i++) {
        JsonVal *it = json_arr_get(opts, i);
        const char *lbl = (it && it->type == JSON_STR && it->str_val) ? it->str_val : "";
        fprintf(stderr, "  %zu) %s\n", i + 1, lbl);
    }
    if (multi && opt_n > 0) {
        fprintf(stderr, "Select numbers (comma-separated) or type answer: ");
    } else if (def_ans[0]) {
        fprintf(stderr, "Answer [%s]: ", def_ans);
    } else {
        fprintf(stderr, "Answer: ");
    }
    fflush(stderr);

    char buf[1024] = {0};
    if (!fgets(buf, sizeof(buf), stdin)) {
        json_free(q);
        return pi_strdup("{\"cancelled\":true}");
    }
    char *line = pi_trim_inplace(buf);
    if (!line[0]) {
        if (def_ans[0]) {
            StrBuf sb; sb_init(&sb);
            sb_puts(&sb, "{\"answer\":");
            json_write_escaped(&sb, def_ans);
            sb_putc(&sb, '}');
            json_free(q);
            return sb_take(&sb);
        }
        json_free(q);
        return pi_strdup("{\"cancelled\":true}");
    }

    StrBuf out; sb_init(&out);
    if (multi && opt_n > 0) {
        sb_puts(&out, "{\"answers\":[");
        char *copy = pi_strdup(line);
        char *p = copy;
        bool first = true;
        while (*p) {
            char *comma = strchr(p, ',');
            if (comma) *comma = '\0';
            char *tok = pi_trim_inplace(p);
            if (tok[0]) {
                if (!first) sb_putc(&out, ',');
                first = false;
                char *endp = NULL;
                long idx = strtol(tok, &endp, 10);
                if (endp && *endp == '\0' && idx >= 1 && (size_t)idx <= opt_n) {
                    JsonVal *it = json_arr_get(opts, (size_t)(idx - 1));
                    json_write_escaped(&out, (it && it->str_val) ? it->str_val : tok);
                } else {
                    json_write_escaped(&out, tok);
                }
            }
            if (!comma) break;
            p = comma + 1;
        }
        free(copy);
        sb_puts(&out, "]}");
    } else {
        const char *chosen = line;
        if (opt_n > 0) {
            char *endp = NULL;
            long idx = strtol(line, &endp, 10);
            if (endp && *endp == '\0' && idx >= 1 && (size_t)idx <= opt_n) {
                JsonVal *it = json_arr_get(opts, (size_t)(idx - 1));
                if (it && it->type == JSON_STR && it->str_val) chosen = it->str_val;
            }
        }
        sb_puts(&out, "{\"answer\":");
        json_write_escaped(&out, chosen);
        sb_putc(&out, '}');
    }
    json_free(q);
    return sb_take(&out);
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
    rt->ctx.ask = default_ask;
    rt->ctx.append_system_note = default_append_note;
    rt->ctx.host_ctx = rt;
}

void pi_ext_runtime_free(PiExtRuntime *rt) {
    sb_free(&rt->system_notes);
}

static bool g_ext_filter_configured = false;
static bool g_ext_lean_mode = false;
static char g_ext_enable_csv[512] = {0};
static char g_ext_disable_csv[512] = {0};

static bool csv_contains_slug(const char *csv, const char *slug) {
    if (!csv || !csv[0] || !slug || !slug[0]) return false;
    size_t slen = strlen(slug);
    const char *p = csv;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != ',') p++;
        const char *end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t')) end--;
        if ((size_t)(end - start) == slen && strncmp(start, slug, slen) == 0) {
            return true;
        }
    }
    return false;
}

static bool is_opt_in_orchestration_ext(const char *slug) {
    if (!slug) return false;
    return strcmp(slug, "swarm") == 0 || strcmp(slug, "board") == 0;
}

void pi_ext_configure_filter(bool lean_mode, const char *enable_csv, const char *disable_csv) {
    g_ext_filter_configured = true;
    g_ext_lean_mode = lean_mode;
    snprintf(g_ext_enable_csv, sizeof(g_ext_enable_csv), "%s", enable_csv ? enable_csv : "");
    snprintf(g_ext_disable_csv, sizeof(g_ext_disable_csv), "%s", disable_csv ? disable_csv : "");
}

bool pi_ext_is_lean_mode(void) {
    if (g_ext_filter_configured) return g_ext_lean_mode;
    const char *env = getenv("PI_LEAN");
    return env && (strcmp(env, "1") == 0 || strcmp(env, "true") == 0 || strcmp(env, "on") == 0);
}

bool pi_ext_should_load(const char *slug) {
    if (!slug || !slug[0]) return false;
    const char *en = g_ext_filter_configured ? g_ext_enable_csv : getenv("PI_ENABLE_EXTS");
    const char *dis = g_ext_filter_configured ? g_ext_disable_csv : getenv("PI_DISABLE_EXTS");
    if (csv_contains_slug(en, slug)) return true;
    if (csv_contains_slug(dis, slug)) return false;
    if (pi_ext_is_lean_mode() && is_opt_in_orchestration_ext(slug)) return false;
    return true;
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
