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
typedef struct PiJsToolEntry {
    char *name;
    char *description;
    char *params_schema;
    void *js_fn_opaque; /* owned JSValue* stored when runtime is alive */
} PiJsToolEntry;

typedef struct PiJsHookEntry {
    char *event;
    void *js_fn_opaque;
} PiJsHookEntry;

typedef struct PiJsCmdEntry {
    char *name;
    char *description;
    void *js_fn_opaque;
} PiJsCmdEntry;

typedef struct PiJsExtRuntime {
    void *rt;  /* JSRuntime* or NULL */
    void *ctx; /* JSContext* or NULL */
    PiJsToolEntry *tools;
    size_t tool_count;
    size_t tool_cap;
    PiJsHookEntry *hooks;
    size_t hook_count;
    size_t hook_cap;
    PiJsCmdEntry *commands;
    size_t cmd_count;
    size_t cmd_cap;
    size_t loaded_files;
} PiJsExtRuntime;

void pi_js_ext_init(PiJsExtRuntime *jrt);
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

bool pi_js_ext_fire_before_turn(PiJsExtRuntime *jrt, const char *prompt, char **block_reason_out, StrBuf *inject_out);
bool pi_js_ext_fire_tool_call(PiJsExtRuntime *jrt, const char *tool_name, const char *args_json, char **block_reason_out, StrBuf *inject_out);
void pi_js_ext_fire_tool_result(PiJsExtRuntime *jrt, const char *tool_name, const char *result_text, bool is_error);
void pi_js_ext_fire_assistant_done(PiJsExtRuntime *jrt, const char *text);
char *pi_js_ext_run_command(PiJsExtRuntime *jrt, const char *name, const char *args, bool *found_out, bool *is_error_out);

#endif /* PI_CODEMODE_H */
