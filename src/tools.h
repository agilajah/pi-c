#ifndef PI_TOOLS_H
#define PI_TOOLS_H

#include "provider.h"
#include "pi_ext.h"
#include <stdbool.h>
#include <stddef.h>
#include <signal.h>

typedef struct PiExtMeta {
    char name[64];
    char version[32];
    char description[256];
} PiExtMeta;

typedef struct PiExtRuntime {
    PiExtMeta exts[64];
    size_t ext_count;

    PiExtTool tools[64];
    size_t tool_count;

    PiExtCommand commands[64];
    size_t command_count;

    PiExtRpcCommand rpc_commands[64];
    size_t rpc_command_count;

    PiExtHooks hooks[64];
    size_t hook_count;

    PiExtContext ctx;
    StrBuf system_notes;
} PiExtRuntime;

void pi_ext_runtime_init(PiExtRuntime *rt, const char *cwd, bool interactive);
void pi_ext_runtime_free(PiExtRuntime *rt);
void pi_ext_load_all(PiExtRuntime *rt);
void pi_ext_configure_filter(bool lean_mode, const char *enable_csv, const char *disable_csv);
bool pi_ext_is_lean_mode(void);
bool pi_ext_should_load(const char *slug);

void pi_ext_fire_session_start(PiExtRuntime *rt);
void pi_ext_fire_session_shutdown(PiExtRuntime *rt);
void pi_ext_fire_agent_start(PiExtRuntime *rt, const char *prompt);
void pi_ext_fire_turn_start(PiExtRuntime *rt, int turn);
void pi_ext_fire_turn_end(PiExtRuntime *rt, int turn, const char *stop_reason);
bool pi_ext_fire_before_turn(PiExtRuntime *rt, const char *prompt, char **reason_out, StrBuf *inject_out);
bool pi_ext_fire_tool_call(PiExtRuntime *rt, const char *tool_name, const char *args_json, char **reason_out, StrBuf *inject_out);
void pi_ext_fire_tool_result(PiExtRuntime *rt, const char *tool_name, const char *result_text, bool is_error);
void pi_ext_fire_assistant_done(PiExtRuntime *rt, const char *text);

const PiExtCommand *pi_ext_find_command(const PiExtRuntime *rt, const char *name);
const PiExtRpcCommand *pi_ext_find_rpc_command(const PiExtRuntime *rt, const char *name);
bool pi_ext_tool_is_readonly(const PiExtRuntime *rt, const char *name);

/* Built-in + extension tool registry */
PiToolDef *pi_tools_build_defs(const PiExtRuntime *rt, size_t *out_count);
void pi_tools_free_defs(PiToolDef *defs);

/* Execute either a built-in tool or an extension tool. Returns heap string. */
char *pi_tools_execute(
    const char *cwd,
    const PiExtRuntime *rt,
    const char *tool_name,
    const char *args_json,
    volatile sig_atomic_t *abort_flag,
    bool *is_error_out
);

/* Direct helpers for testing / CLI */
typedef struct PiBashJob {
    const char *args_json;
    char *result;      /* heap-allocated output, caller frees */
    bool is_error;
    int64_t elapsed_ms;
} PiBashJob;

void pi_tool_bash_batch(
    const char *cwd,
    PiBashJob *jobs,
    size_t count,
    volatile sig_atomic_t *abort_flag
);

char *pi_tool_bash_ex(
    const char *cwd,
    const char *args_json,
    const char *offload_mode,
    volatile sig_atomic_t *abort_flag,
    bool *is_error
);
typedef struct PiBgJobSnapshot {
    char id[32];
    long pid;
    char cwd[512];
    char cmd[256];
    char log_path[128];
    char git_rev[32];
    int64_t started_ms;
    int exit_code;
    bool running;
} PiBgJobSnapshot;

char *pi_tool_bash_status(const char *args_json, bool *is_error);
char *pi_tool_bash_kill(const char *args_json, bool *is_error);
void pi_bg_jobs_cleanup(void);
size_t pi_bg_jobs_snapshot(PiBgJobSnapshot *out, size_t max_out);
void pi_bg_jobs_restore_one(
    const char *id,
    long pid,
    const char *cwd,
    const char *cmd,
    const char *log_path,
    const char *git_rev,
    int64_t started_ms,
    bool running,
    int exit_code
);

typedef struct PiBgJobEvent {
    uint64_t seq;
    char kind[24];      /* "job.started"|"job.progress"|"job.completed"|"job.failed"|"job.cancelled" */
    char job_id[32];
    char workspace[512];
    char log_path[128];
    int exit_code;
    bool running;
    int64_t timestamp_ms;
} PiBgJobEvent;

size_t pi_bg_jobs_poll_events(uint64_t since_seq, PiBgJobEvent *out, size_t max_out, uint64_t *latest_seq_out);
uint64_t pi_bg_jobs_latest_seq(void);
bool pi_tool_should_offload_cmd(const char *cmd);

/* Parallel execution of independent read-only tool calls (read/grep/find/ls).
 * All four built-ins are free of shared mutable static state, so they can be
 * executed concurrently from a POSIX pthread worker pool. */
typedef struct PiReadonlyJob {
    const char *tool_name; /* "read", "grep", "find", or "ls" */
    const char *args_json;
    char *result;          /* heap-allocated output, caller frees */
    bool is_error;
    int64_t elapsed_ms;
} PiReadonlyJob;

void pi_tool_readonly_batch(const char *cwd, PiReadonlyJob *jobs, size_t count);

char *pi_tool_read(const char *cwd, const char *args_json, bool *is_error);
char *pi_tool_write(const char *cwd, const char *args_json, bool *is_error);
char *pi_tool_edit(const char *cwd, const char *args_json, bool *is_error);
char *pi_tool_bash(const char *cwd, const char *args_json, volatile sig_atomic_t *abort_flag, bool *is_error);
char *pi_tool_grep(const char *cwd, const char *args_json, bool *is_error);
char *pi_tool_find(const char *cwd, const char *args_json, bool *is_error);
char *pi_tool_ls(const char *cwd, const char *args_json, bool *is_error);

#endif /* PI_TOOLS_H */
