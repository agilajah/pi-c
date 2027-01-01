#ifndef PI_PROVIDER_H
#define PI_PROVIDER_H

#include "str.h"
#include <stdbool.h>
#include <stddef.h>
#include <signal.h>

typedef enum PiRole {
    PI_ROLE_USER = 0,
    PI_ROLE_ASSISTANT,
    PI_ROLE_TOOL
} PiRole;

typedef enum PiBlockType {
    PI_BLOCK_TEXT = 0,
    PI_BLOCK_THINKING,
    PI_BLOCK_TOOL_CALL,
    PI_BLOCK_TOOL_RESULT,
    PI_BLOCK_IMAGE
} PiBlockType;

typedef struct PiContentBlock {
    PiBlockType type;
    char *text;          /* TEXT, THINKING, TOOL_RESULT content, or base64 data for IMAGE */
    char *id;            /* TOOL_CALL id, or TOOL_RESULT tool_call_id */
    char *name;          /* TOOL_CALL name, TOOL_RESULT tool name, or IMAGE label */
    char *args_json;     /* TOOL_CALL JSON arguments string */
    char *thought_sig;   /* Optional Google Gemini 3.x thoughtSignature */
    char *mime_type;     /* IMAGE MIME type (e.g. "image/png") */
    bool is_error;       /* TOOL_RESULT error flag */
} PiContentBlock;

typedef struct PiMessage {
    PiRole role;
    PiContentBlock *blocks;
    size_t block_count;
    size_t block_cap;
    int64_t timestamp_ms;
} PiMessage;

typedef struct PiUsage {
    int64_t input_tokens;
    int64_t output_tokens;
    int64_t cache_read_tokens;
    int64_t cache_write_tokens;
    double cost_usd;
} PiUsage;

typedef enum PiThinkingLevel {
    PI_THINK_OFF = 0,
    PI_THINK_MINIMAL,
    PI_THINK_LOW,
    PI_THINK_MEDIUM,
    PI_THINK_HIGH,
    PI_THINK_XHIGH
} PiThinkingLevel;

typedef enum PiWireFormat {
    PI_WIRE_ANTHROPIC = 0,
    PI_WIRE_OPENAI,
    PI_WIRE_GOOGLE,
    PI_WIRE_BEDROCK,
    PI_WIRE_ACP,
    PI_WIRE_OPENAI_RESPONSES
} PiWireFormat;

typedef struct PiModelInfo {
    const char *provider;
    const char *id;
    const char *alias;
    PiWireFormat wire;
    int context_window;
    int max_output;
    bool supports_thinking;
    double input_cost_per_m;
    double output_cost_per_m;
    const char *default_base_url;
} PiModelInfo;

typedef struct PiToolDef {
    const char *name;
    const char *description;
    const char *parameters_json_schema;
} PiToolDef;

typedef struct PiStreamCallbacks {
    void (*on_text_delta)(const char *delta, void *userdata);
    void (*on_thinking_delta)(const char *delta, void *userdata);
    void (*on_tool_call_delta)(int index, const char *id, const char *name, const char *args_delta, void *userdata);
    void (*on_done)(const PiUsage *usage, const char *stop_reason, void *userdata);
    void (*on_raw_event)(const char *event, const char *data, void *userdata);
    const char *const *extra_headers;
    size_t extra_header_count;
    void *userdata;
} PiStreamCallbacks;

/* Message helpers */
void pi_msg_init(PiMessage *m, PiRole role);
void pi_msg_free(PiMessage *m);
void pi_msg_add_text(PiMessage *m, const char *text);
void pi_msg_add_thinking(PiMessage *m, const char *text);
void pi_msg_add_tool_call(PiMessage *m, const char *id, const char *name, const char *args_json);
void pi_msg_add_tool_result(PiMessage *m, const char *tool_call_id, const char *name, const char *content, bool is_error);
void pi_msg_add_image(PiMessage *m, const char *mime_type, const char *base64_data, const char *label);
const char *pi_role_name(PiRole role);

/* Model catalog & resolution */
const PiModelInfo *pi_model_catalog(size_t *out_count);
const PiModelInfo *pi_provider_list_all(size_t *out_count);
bool pi_model_has_auth(const PiModelInfo *m, const char *override_key);
const char *const *pi_provider_names(size_t *out_count);
const char *pi_provider_canonical_name(const char *provider);
bool pi_noosfera_vault_supports_provider(const char *provider);
bool pi_provider_is_known(const char *provider);
const char *pi_provider_env_var(const char *provider, const char **alt_out, bool *key_optional_out);
const char *pi_thinking_name(PiThinkingLevel level);
bool pi_parse_thinking(const char *s, PiThinkingLevel *out);
const PiModelInfo *pi_resolve_model(
    const char *provider_opt,
    const char *model_opt,
    const char *api_key_override,
    PiThinkingLevel *thinking_inout,
    PiModelInfo *custom_out,
    char *err_buf,
    size_t err_cap
);
char *pi_get_api_key(const char *provider, const char *override_key);
char *pi_get_base_url(const PiModelInfo *model);
void pi_provider_build_endpoint(const PiModelInfo *model, const char *base_url, StrBuf *url_out);
double pi_calculate_usage_cost(const PiModelInfo *model, const PiUsage *u);
bool pi_bedrock_parse_response(const char *json_str, const PiModelInfo *model, PiMessage *assistant_out, PiUsage *usage_out, char **stop_reason_out, StrBuf *err_buf);

/* Pure request builders & SSE stream decoders (exposed for unit tests) */
typedef struct PiAccTool {
    char *id;
    char *name;
    char *thought_sig;
    StrBuf args;
    bool active;
    bool emitted_start;
} PiAccTool;

typedef struct PiStreamAccumulator {
    PiWireFormat wire;
    PiMessage assistant_msg;
    PiUsage usage;
    char *stop_reason;
    PiStreamCallbacks cbs;

    /* Dynamic per-index scratch for streaming tool calls */
    PiAccTool *tools;
    size_t tool_count;
    size_t tool_cap;

    /* Scratch for text/thinking block assembly */
    StrBuf text_buf;
    StrBuf think_buf;
    int *anthropic_block_type; /* 0=text, 1=thinking, 2=tool_use */
    int *anthropic_tool_idx;
    size_t anthropic_block_cap;
    bool done_called;
    char err_msg[512];
} PiStreamAccumulator;

void pi_stream_acc_init(PiStreamAccumulator *acc, PiWireFormat wire, const PiStreamCallbacks *cbs);
void pi_stream_acc_free(PiStreamAccumulator *acc);
void pi_stream_acc_feed_sse(PiStreamAccumulator *acc, const char *event, const char *data);
void pi_stream_acc_finalize(PiStreamAccumulator *acc, const PiModelInfo *model);

void pi_build_request_json(
    const PiModelInfo *model,
    const char *system_prompt,
    const PiMessage *messages,
    size_t msg_count,
    const PiToolDef *tools,
    size_t tool_count,
    PiThinkingLevel thinking,
    StrBuf *out
);

/* Full streaming call to provider over HTTP SSE via curl */
bool pi_provider_stream(
    const PiModelInfo *model,
    const char *api_key,
    const char *base_url,
    const char *system_prompt,
    const PiMessage *messages,
    size_t msg_count,
    const PiToolDef *tools,
    size_t tool_count,
    PiThinkingLevel thinking,
    const PiStreamCallbacks *cbs,
    PiMessage *assistant_out,
    PiUsage *usage_out,
    char **stop_reason_out,
    volatile sig_atomic_t *abort_flag,
    StrBuf *err_buf
);

/* Google Vertex AI (gcloud ADC) helpers */
bool pi_vertex_gcloud_available(void);
bool pi_vertex_adc_available(void);
char *pi_vertex_resolve_project(void);
char *pi_vertex_fetch_access_token(StrBuf *err_buf);
void pi_vertex_clear_token_cache(void);
int pi_vertex_run_login(void);

/* Provider health tracking (non-secret: 401/403 auth_failed, 429 rate_limited, 5xx degraded, 200 ok) */
void pi_provider_record_health(const char *provider, int http_status, const char *reason);
const char *pi_provider_health_status(const char *provider, char *reason_out, size_t reason_cap);
void pi_provider_reset_health(void);

#endif /* PI_PROVIDER_H */
