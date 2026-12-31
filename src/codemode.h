#ifndef PI_CODEMODE_H
#define PI_CODEMODE_H

#include "provider.h"
#include "str.h"
#include <stdbool.h>
#include <stddef.h>
#include <signal.h>

typedef char *(*PiCodeModeToolFn)(const char *tool_name, const char *args_json, void *userdata, bool *is_error);

typedef struct PiCodeModeStore {
    char **keys;
    char **vals; /* JSON strings */
    size_t count;
    size_t cap;
} PiCodeModeStore;

void pi_cm_store_init(PiCodeModeStore *st);
void pi_cm_store_free(PiCodeModeStore *st);
const char *pi_cm_store_get(const PiCodeModeStore *st, const char *key);
void pi_cm_store_set(PiCodeModeStore *st, const char *key, const char *json_val);

typedef struct PiCodeModeHost {
    PiCodeModeToolFn call_tool;
    void *tool_userdata;
    const PiToolDef *tools;
    size_t tool_count;
    PiCodeModeStore *store;
    volatile sig_atomic_t *abort_flag;
} PiCodeModeHost;

/* Execute JavaScript in a sandboxed QuickJS-ng VM with async `tools.<name>(args)`.
 * Returns heap-allocated output string (caller frees). */
char *pi_codemode_exec(const char *args_json, PiCodeModeHost *host, bool *is_error);

/* Plain JS extensions (lazy: zero QuickJS allocation when no .js files exist) */
typedef struct PiJsExtHost {
    void *userdata;
    const char *(*get_cwd)(void *userdata);
    const char *(*get_model)(void *userdata);
    const char *(*get_provider)(void *userdata);
    const char *(*get_session_id)(void *userdata);
    const char *(*get_session_name)(void *userdata);
    void (*set_session_name)(const char *name, void *userdata);
    bool (*append_custom_entry)(const char *custom_type, const char *data_json, void *userdata);
    const char *(*get_thinking)(void *userdata);
    bool (*set_thinking)(const char *level, void *userdata);
    void (*notify)(const char *level, const char *msg, void *userdata);
    bool (*confirm)(const char *title, const char *question, void *userdata);
    char *(*ask)(const char *question_json, void *userdata);
    char *(*list_tools_json)(void *userdata);
    char *(*list_commands_json)(void *userdata);
    void (*get_usage)(int64_t *in_tok, int64_t *out_tok, int64_t *cache_read, int64_t *cache_write, void *userdata);
} PiJsExtHost;

typedef struct PiJsToolEntry {
    char *name;
    char *description;
    char *params_schema;
    bool is_readonly;
    void *js_fn_opaque; /* owned JSValue* stored when runtime is alive */
} PiJsToolEntry;

typedef struct PiJsHookEntry {
    char *event;
    bool active;
    void *js_fn_opaque;
} PiJsHookEntry;

typedef struct PiJsCmdEntry {
    char *name;
    char *description;
    void *js_fn_opaque;
} PiJsCmdEntry;

typedef struct PiJsRpcCmdEntry {
    char *name;
    char *description;
    void *js_fn_opaque;
} PiJsRpcCmdEntry;

typedef struct PiJsExtRuntime {
    void *rt;  /* JSRuntime* or NULL */
    void *ctx; /* JSContext* or NULL */
    PiJsExtHost host;
    bool has_host;
    PiJsToolEntry *tools;
    size_t tool_count;
    size_t tool_cap;
    PiJsHookEntry *hooks;
    size_t hook_count;
    size_t hook_cap;
    PiJsCmdEntry *commands;
    size_t cmd_count;
    size_t cmd_cap;
    PiJsRpcCmdEntry *rpc_commands;
    size_t rpc_cmd_count;
    size_t rpc_cmd_cap;
    size_t loaded_files;
} PiJsExtRuntime;

void pi_js_ext_init(PiJsExtRuntime *jrt);
void pi_js_ext_set_host(PiJsExtRuntime *jrt, const PiJsExtHost *host);
void pi_js_ext_free(PiJsExtRuntime *jrt);
void pi_js_ext_load_dirs(
    PiJsExtRuntime *jrt,
    const char *cwd,
    const char *const *extra_files,
    size_t extra_count
);
void pi_js_ext_load_dirs_ex(
    PiJsExtRuntime *jrt,
    const char *cwd,
    const char *const *extra_files,
    size_t extra_count,
    bool no_extensions
);
char *pi_js_ext_exec_tool(
    PiJsExtRuntime *jrt,
    const char *tool_name,
    const char *args_json,
    bool *is_error
);
bool pi_js_ext_has_tool(const PiJsExtRuntime *jrt, const char *tool_name);
bool pi_js_ext_tool_is_readonly(const PiJsExtRuntime *jrt, const char *tool_name);
bool pi_js_ext_has_rpc_command(const PiJsExtRuntime *jrt, const char *name);
char *pi_js_ext_exec_rpc_command(PiJsExtRuntime *jrt, const char *name, const char *params_json, bool *is_error);

void pi_js_ext_fire_session_start(PiJsExtRuntime *jrt);
void pi_js_ext_fire_session_shutdown(PiJsExtRuntime *jrt);
void pi_js_ext_fire_agent_start(PiJsExtRuntime *jrt, const char *prompt);
void pi_js_ext_fire_turn_start(PiJsExtRuntime *jrt, int turn);
void pi_js_ext_fire_turn_end(PiJsExtRuntime *jrt, int turn, const char *stop_reason);
bool pi_js_ext_fire_before_turn(PiJsExtRuntime *jrt, const char *prompt, char **block_reason_out, StrBuf *inject_out, char **sys_override_out);
bool pi_js_ext_fire_tool_call(PiJsExtRuntime *jrt, const char *tool_name, const char *args_json, char **block_reason_out, StrBuf *inject_out);
void pi_js_ext_fire_tool_result(PiJsExtRuntime *jrt, const char *tool_name, char **result_inout, bool *is_error_inout);
void pi_js_ext_fire_assistant_done(PiJsExtRuntime *jrt, const char *text);
bool pi_js_ext_fire_input(PiJsExtRuntime *jrt, const char *text, char **transformed_out, bool *handled_out);
void pi_js_ext_fire_message_event(PiJsExtRuntime *jrt, const char *event_name, const char *role, const char *text);
void pi_js_ext_fire_tool_exec_event(PiJsExtRuntime *jrt, const char *event_name, const char *tool_name, const char *args_or_res, bool is_error);
void pi_js_ext_fire_context(PiJsExtRuntime *jrt, size_t msg_count, StrBuf *inject_out);
void pi_js_ext_fire_model_select(PiJsExtRuntime *jrt, const char *prov, const char *model, const char *prev_prov, const char *prev_model);
void pi_js_ext_fire_thinking_select(PiJsExtRuntime *jrt, const char *level, const char *prev_level);
bool pi_js_ext_fire_session_before(PiJsExtRuntime *jrt, const char *event_name, const char *detail);
void pi_js_ext_fire_session_event(PiJsExtRuntime *jrt, const char *event_name, const char *detail);
void pi_js_ext_fire_context_with_system(PiJsExtRuntime *jrt, size_t msg_count, const char *sys_prompt, char **sys_override_out);
void pi_js_ext_fire_provider_event(PiJsExtRuntime *jrt, const char *event_name, const char *provider, const char *model, bool ok);
void pi_js_ext_fire_lifecycle_event(PiJsExtRuntime *jrt, const char *event_name, const char *detail);
bool pi_js_ext_fire_project_trust(PiJsExtRuntime *jrt, const char *cwd, bool default_trusted);
char *pi_js_ext_run_command(PiJsExtRuntime *jrt, const char *name, const char *args, bool *found_out, bool *is_error_out);

#endif /* PI_CODEMODE_H */
