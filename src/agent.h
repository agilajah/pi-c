#ifndef PI_AGENT_H
#define PI_AGENT_H

#include "acp.h"
#include "codemode.h"
#include "goal.h"
#include "mcp.h"
#include "provider.h"
#include "session.h"
#include "subagent.h"
#include "templates.h"
#include "tools.h"
#include <stdbool.h>
#include <stdint.h>
#include <signal.h>

typedef struct PiTaskMetrics {
    bool enabled;
    int64_t started_ms;
    int64_t model_wait_ms;
    int64_t tool_exec_ms;
    int64_t build_test_ms;
    int turns;
    int tool_calls;
    int readonly_cache_hits;
    int loop_interventions;
    int retries;
    int worker_calls;
    int worker_ok;
    int worker_partial;
    int worker_err;
} PiTaskMetrics;

typedef struct PiAgentEvents {
    void (*on_turn_start)(int turn, void *userdata);
    void (*on_text_delta)(const char *delta, void *userdata);
    void (*on_thinking_delta)(const char *delta, void *userdata);
    void (*on_tool_start)(const char *id, const char *name, const char *args_json, void *userdata);
    void (*on_tool_end)(const char *id, const char *name, const char *result, bool is_error, int64_t elapsed_ms, void *userdata);
    void (*on_turn_end)(const PiUsage *usage, const char *stop_reason, void *userdata);
    void (*on_error)(const char *message, void *userdata);
    void (*on_subagent_progress)(size_t done, size_t total, size_t active, size_t ok_count, size_t err_count, const char *role, bool last_ok, int64_t elapsed_ms, const PiSubagentStats *stats, void *userdata);
    void (*on_compact)(const char *summary, size_t dropped, size_t kept, bool is_auto, void *userdata);
    void (*on_state_event)(const char *event_kind, const char *payload_json, void *userdata);
    void *userdata;
} PiAgentEvents;

typedef struct PiAgent {
    char *cwd;
    const PiModelInfo *model;
    PiModelInfo custom_model;
    char *api_key;
    char *api_key_override;
    char *base_url;
    PiThinkingLevel thinking;
    PiSession session;
    PiExtRuntime ext;
    PiCodeModeStore cm_store;
    PiJsExtRuntime js_ext;
    PiMcpManager mcp;
    PiGoalState goal;
    PiSubagentLog subagent_log;
    PiAcpClient acp;
    char *system_prompt;
    char *system_prompt_override;
    char **append_system_prompts;
    size_t append_system_prompt_count;
    char **extra_skills;
    size_t extra_skill_count;
    bool no_skills;
    bool no_context_files;
    bool no_extensions;
    bool no_tools;
    bool no_builtin_tools;
    bool verbose;
    bool require_approve;
    char **tool_allow;
    size_t tool_allow_count;
    char **tool_exclude;
    size_t tool_exclude_count;
    char mode_name[32];
    char **model_cycle_patterns;
    size_t model_cycle_pattern_count;
    PiTemplateSet templates;
    int max_turns;
    double max_cost_usd;
    bool rollback_on_incomplete;
    char offload_mode[32];
    int depth;
    int call_tool_depth;
    const PiAgentEvents *active_events;
    bool no_mcp;
    int64_t last_turn_ttft_ms;
    int64_t last_turn_elapsed_ms;
    int64_t last_turn_ctx_tokens;
    size_t last_turn_think_chars;
    double last_turn_tok_per_sec;
    bool hit_max_turns;
    bool hit_max_cost;
    bool last_turn_decode_burst;
    char session_affinity[48];
    char *(*drain_steer)(void *userdata);
    void *steer_userdata;
    bool workspace_missing;
    char *missing_worktree_path;
    void (*on_ui_change)(const char *kind, const char *key, const char *payload_json, void *userdata);
    void *ui_change_userdata;
    const char *pending_approval_tool;
    const char *pending_approval_args;
    volatile sig_atomic_t *abort_ptr;
    struct PiAgent *root_ag;
    volatile sig_atomic_t abort_flag;

    /* v0.1.8 P0 foundations */
    uint64_t bg_event_cursor;
    char worktree_policy[16];  /* "ask"|"auto"|"sticky"|"keep_a"|"multi" */
    char *drift_target_wt;
    int drift_edit_count;
    char *drift_decided_wt;
    PiTaskMetrics metrics;

    /* v0.1.9 P0 salvage & soft deadline */
    int64_t deadline_ms;
    int64_t deadline_budget_ms;
    bool hit_timeout;
    char salvage_path[256];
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
void pi_agent_load_templates(PiAgent *ag, const char *const *extra_paths, size_t extra_count, bool disabled);
bool pi_agent_configure_tools(PiAgent *ag, const char *tools_spec, const char *exclude_spec, bool no_tools, bool no_builtin_tools);
bool pi_agent_set_mode(PiAgent *ag, const char *mode_name);
void pi_agent_set_model_cycle(PiAgent *ag, const char *patterns_csv);
void pi_agent_add_append_prompt(PiAgent *ag, const char *text);
void pi_agent_add_extra_skill(PiAgent *ag, const char *path);
bool pi_agent_tool_allowed(const PiAgent *ag, const char *name);
bool pi_agent_set_model(PiAgent *ag, const char *provider_opt, const char *model_opt, const char *api_key_override, char *err_buf, size_t err_cap);
bool pi_agent_set_cwd(PiAgent *ag, const char *new_cwd, char *err_buf, size_t err_cap);
void pi_agent_reset_tool_filters(PiAgent *ag);
void pi_agent_set_system_prompt(PiAgent *ag, const char *override_prompt, const char *append_prompt);

/* Build complete tool list (built-ins + C ext + JS ext + MCP + active goal tools) */
PiToolDef *pi_agent_build_tools(const PiAgent *ag, size_t *out_count);

/* Execute a single tool via the agent's full dispatcher */
char *pi_agent_exec_tool(PiAgent *ag, const char *name, const char *args_json, bool *is_error);

/* Run a full user prompt turn (including multi-step tool call loop). */
bool pi_agent_prompt(PiAgent *ag, const char *user_prompt, const PiAgentEvents *events, StrBuf *final_text_out, StrBuf *err_buf);

/* Compact older session messages into a summary. */
bool pi_agent_compact(PiAgent *ag, StrBuf *summary_out);
bool pi_agent_compact_ex(PiAgent *ag, const char *focus, StrBuf *summary_out);
size_t pi_agent_prune_tool_outputs(PiAgent *ag, size_t keep_recent_msgs, size_t max_chars);
bool pi_agent_is_context_overflow_error(const char *err_msg);

/* Estimate total tokens currently in ag->session.messages. */
size_t pi_agent_estimate_tokens(const PiAgent *ag);

/* Conservative classifier for duplicate-guard tracking of read-only bash inspections. */
bool pi_agent_is_readonly_bash(const char *cmd);

/* Normalized fuzzy tool signature used by the loop detector. */
char *pi_agent_fuzzy_tool_sig(const char *name, const char *args_json);
char *pi_agent_fuzzy_tool_sig_ex(const char *cwd, const char *name, const char *args_json);

/* Re-bind agent cwd and restore persisted background jobs after loading a session. */
bool pi_agent_apply_session_workspace(PiAgent *ag, StrBuf *warn_out);

/* Structured JSON serializers for RPC / AG-UI live state parity. */
char *pi_agent_workspace_json(const PiAgent *ag);
char *pi_agent_steps_json(const PiAgent *ag);
char *pi_agent_bg_jobs_json(void);
char *pi_agent_bg_job_events_json(uint64_t since_seq);

/* v0.1.8 P0 helpers: metrics, capabilities, worktree reconciliation, cycle detection */
char *pi_agent_metrics_json(const PiAgent *ag);
bool pi_agent_export_metrics(const PiAgent *ag, const char *path);
char *pi_agent_capabilities_json(const PiAgent *ag);
/* v0.1.9 P0 helpers: effective worktree, policy, salvage, coalesced job events */
const char *pi_agent_effective_cwd(const PiAgent *ag);
bool pi_agent_set_worktree_policy(PiAgent *ag, const char *policy);
char *pi_agent_format_salvage(const PiAgent *ag, const char *reason, int64_t elapsed_ms);
char *pi_agent_format_coalesced_job_events(const PiBgJobEvent *evs, size_t n);

bool pi_agent_reconcile_edit_worktree(PiAgent *ag, const char *edited_path, StrBuf *note_out);
const char *pi_agent_tool_purpose_class(const char *name, const char *args_json);
bool pi_agent_detect_cycle_history(
    const char *const *sigs,
    const char *const *purposes,
    const uint64_t *res_hashes,
    size_t count,
    char *reason_out,
    size_t reason_cap
);

/* Digest a 1-sentence human-readable session title (AI when available, else local). */
char *pi_agent_digest_session_title(PiAgent *ag);

/* Snapshot & rollback helpers for transactional incomplete-run recovery. */
bool pi_git_snapshot_tree(const char *cwd, char *tree_out, size_t cap);
bool pi_git_rollback_tree(const char *cwd, const char *tree_hash, char *patch_out, size_t patch_cap);

#endif /* PI_AGENT_H */
