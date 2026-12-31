#ifndef PI_EXT_H
#define PI_EXT_H

#include <signal.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PI_EXT_API_VERSION 2

typedef struct PiExtContext {
    const char *cwd;
    const char *model;
    const char *provider;
    bool interactive;

    /* Emit a status/notification message to the user. level: "info"|"warn"|"error" */
    void (*notify)(const char *level, const char *msg, void *host_ctx);

    /* Prompt user for confirmation. Returns true if allowed.
     * In non-interactive mode, returns false. */
    bool (*confirm)(const char *title, const char *question, void *host_ctx);

    /* Append a short context note to the system prompt. */
    void (*append_system_note)(const char *note, void *host_ctx);

    void *host_ctx;

    /* Optional pointer to the owning agent's abort flag (non-zero when aborted). */
    volatile sig_atomic_t *abort_flag;

    /* Optional callback to ask the user a question or pick from options.
     * Receives JSON {question, title?, options?, multi_select?, default?}.
     * Returns heap-allocated JSON ({"answer":"..."} | {"answers":[...]} | {"cancelled":true})
     * or NULL when non-interactive with no default. */
    char *(*ask)(const char *question_json, void *host_ctx);
} PiExtContext;

typedef struct PiExtHookResult {
    bool block;
    char *reason;      /* optional heap-allocated string (freed by runtime) */
    char *inject_text; /* optional heap-allocated string appended to turn/result (freed by runtime) */
} PiExtHookResult;

typedef struct PiExtTool {
    const char *name;
    const char *description;
    /* JSON Schema object string, e.g. {"type":"object","properties":{...},"required":[...]} */
    const char *parameters_json_schema;
    /* Execute the tool with raw JSON object arguments.
     * Must return a heap-allocated NUL-terminated string (freed by runtime). */
    char *(*execute)(const char *args_json, void *userdata, bool *is_error);
    void *userdata;
    /* Optional: set true for strictly read-only tools so --approve skips confirmation. */
    bool is_readonly;
} PiExtTool;

typedef struct PiExtCommand {
    const char *name;        /* without leading '/' */
    const char *description;
    int (*execute)(const char *args, void *userdata);
    void *userdata;
} PiExtCommand;

typedef struct PiExtRpcCommand {
    const char *name;
    const char *description;
    /* Receives raw JSON command string; returns heap-allocated JSON or text string (freed by runtime). */
    char *(*execute)(const char *params_json, void *userdata, bool *is_error);
    void *userdata;
} PiExtRpcCommand;

typedef struct PiExtHooks {
    void (*on_session_start)(PiExtContext *ctx, void *userdata);
    void (*on_before_turn)(PiExtContext *ctx, const char *user_prompt, PiExtHookResult *out, void *userdata);
    void (*on_tool_call)(PiExtContext *ctx, const char *tool_name, const char *args_json, PiExtHookResult *out, void *userdata);
    void (*on_tool_result)(PiExtContext *ctx, const char *tool_name, const char *result_text, bool is_error, void *userdata);
    void (*on_assistant_done)(PiExtContext *ctx, const char *text, void *userdata);
    void *userdata;
    void (*on_session_shutdown)(PiExtContext *ctx, void *userdata);
    void (*on_agent_start)(PiExtContext *ctx, const char *prompt, void *userdata);
    void (*on_turn_start)(PiExtContext *ctx, int turn, void *userdata);
    void (*on_turn_end)(PiExtContext *ctx, int turn, const char *stop_reason, void *userdata);
} PiExtHooks;

typedef struct PiExtApi {
    int api_version;
    void (*set_metadata)(struct PiExtApi *api, const char *name, const char *version, const char *description);
    int (*register_tool)(struct PiExtApi *api, const PiExtTool *tool);
    int (*register_command)(struct PiExtApi *api, const PiExtCommand *cmd);
    int (*register_hooks)(struct PiExtApi *api, const PiExtHooks *hooks);
    void *runtime;
    int current_ext_idx;
    int (*register_rpc_command)(struct PiExtApi *api, const PiExtRpcCommand *cmd);
} PiExtApi;

/* Declare a compile-in extension entrypoint.
 * File slug should match alphanumeric + underscore identifier. */
#define PI_EXTENSION(slug) void pi_ext_init_##slug(PiExtApi *api)

#ifdef __cplusplus
}
#endif

#endif /* PI_EXT_H */
