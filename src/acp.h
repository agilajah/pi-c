#ifndef PI_ACP_H
#define PI_ACP_H

#include "json.h"
#include "provider.h"
#include "str.h"
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

typedef struct PiAcpCallbacks {
    void (*on_text_delta)(const char *delta, void *userdata);
    void (*on_thinking_delta)(const char *delta, void *userdata);
    void (*on_tool_start)(const char *id, const char *name, const char *args_json, void *userdata);
    void (*on_tool_end)(const char *id, const char *name, const char *result, bool is_error, int64_t elapsed_ms, void *userdata);
    void (*on_turn_end)(const PiUsage *usage, const char *stop_reason, void *userdata);
    void (*on_error)(const char *message, void *userdata);
    bool (*on_confirm)(const char *title, const char *question, void *userdata);
    void *userdata;
} PiAcpCallbacks;

typedef struct PiAcpClient {
    pid_t pid;
    int stdin_fd;
    int stdout_fd;
    int stderr_fd;
    char *provider;       /* "agy-acp" or "gemini-acp" */
    char *cwd;
    char *mode_name;
    bool auto_approve;
    char *session_id;
    char *active_model;
    char *agent_name;
    char *agent_version;
    int next_id;
    bool connected;
    bool session_ready;
    StrBuf rx_buf;
    StrBuf stderr_tail;
} PiAcpClient;

void pi_acp_init(PiAcpClient *c);
void pi_acp_close(PiAcpClient *c);

bool pi_acp_is_provider(const char *provider);
bool pi_acp_cli_available(const char *provider, char *resolved_path, size_t cap);

bool pi_acp_connect(
    PiAcpClient *c,
    const char *provider,
    const char *cwd,
    const char *mode_name,
    bool auto_approve,
    StrBuf *err_buf
);

bool pi_acp_set_model(PiAcpClient *c, const char *model_id, StrBuf *err_buf);

bool pi_acp_prompt(
    PiAcpClient *c,
    const char *prompt_text,
    const char *mode_name,
    bool require_approve,
    const PiAcpCallbacks *cbs,
    volatile sig_atomic_t *abort_flag,
    StrBuf *final_text_out,
    PiUsage *usage_out,
    char **stop_reason_out,
    StrBuf *err_buf
);

/* Run interactive official CLI login (inherits user TTY). */
int pi_acp_run_login(const char *provider);

/* Helpers exposed for unit tests */
char *pi_acp_pick_permission_option(const JsonVal *options_arr, bool allow);
void pi_acp_dispatch_update(const JsonVal *update_obj, const PiAcpCallbacks *cbs, StrBuf *text_acc);

#endif /* PI_ACP_H */
