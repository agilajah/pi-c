#ifndef PI_AGENT_H
#define PI_AGENT_H

#include "codemode.h"
#include "goal.h"
#include "mcp.h"
#include "provider.h"
#include "session.h"
#include "subagent.h"
#include "tools.h"
#include <stdbool.h>
#include <signal.h>

typedef struct PiAgentEvents {
    void (*on_turn_start)(int turn, void *userdata);
    void (*on_text_delta)(const char *delta, void *userdata);
    void (*on_thinking_delta)(const char *delta, void *userdata);
    void (*on_tool_start)(const char *id, const char *name, const char *args_json, void *userdata);
    void (*on_tool_end)(const char *id, const char *name, const char *result, bool is_error, int64_t elapsed_ms, void *userdata);
    void (*on_turn_end)(const PiUsage *usage, const char *stop_reason, void *userdata);
    void (*on_error)(const char *message, void *userdata);
    void *userdata;
} PiAgentEvents;

typedef struct PiAgent {
    char *cwd;
    const PiModelInfo *model;
    PiModelInfo custom_model;
    char *api_key;
    char *base_url;
    PiThinkingLevel thinking;
    PiSession session;
    PiExtRuntime ext;
    PiCodeModeStore cm_store;
    PiJsExtRuntime js_ext;
    PiMcpManager mcp;
    PiGoalState goal;
    PiSubagentLog subagent_log;
    char *system_prompt;
    int max_turns;
    int depth;
    bool no_mcp;
    volatile sig_atomic_t abort_flag;
} PiAgent;

void pi_agent_init(
    PiAgent *ag,
    const char *cwd,
    const PiModelInfo *model,
    const char *api_key_override,
    PiThinkingLevel thinking,
    bool persistent,
    bool interactive
);
void pi_agent_free(PiAgent *ag);
void pi_agent_refresh_system(PiAgent *ag);
void pi_agent_load_mcp(PiAgent *ag, bool disabled);
void pi_agent_load_js_ext(PiAgent *ag, const char *const *extra_files, size_t extra_count);
bool pi_agent_set_model(PiAgent *ag, const char *provider_opt, const char *model_opt, const char *api_key_override, char *err_buf, size_t err_cap);

/* Build complete tool list (built-ins + C ext + JS ext + MCP + active goal tools) */
PiToolDef *pi_agent_build_tools(const PiAgent *ag, size_t *out_count);

/* Execute a single tool via the agent's full dispatcher */
char *pi_agent_exec_tool(PiAgent *ag, const char *name, const char *args_json, bool *is_error);

/* Run a full user prompt turn (including multi-step tool call loop). */
bool pi_agent_prompt(PiAgent *ag, const char *user_prompt, const PiAgentEvents *events, StrBuf *final_text_out, StrBuf *err_buf);

/* Compact older session messages into a summary. */
bool pi_agent_compact(PiAgent *ag, StrBuf *summary_out);

#endif /* PI_AGENT_H */
