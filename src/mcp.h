#ifndef PI_MCP_H
#define PI_MCP_H

#include "str.h"
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

typedef struct PiMcpTool {
    char *full_name;    /* mcp__<server>__<name> */
    char *raw_name;     /* <name> */
    char *description;
    char *input_schema; /* JSON Schema string */
    size_t server_idx;
} PiMcpTool;

typedef struct PiMcpResource {
    char *uri;
    char *name;
    char *description;
    char *mime_type;
    size_t server_idx;
} PiMcpResource;

typedef struct PiMcpPrompt {
    char *full_name;    /* mcp:<server>:<name> */
    char *raw_name;     /* <name> */
    char *description;
    size_t server_idx;
} PiMcpPrompt;

typedef struct PiMcpHeader {
    char *line; /* "Key: Value" */
} PiMcpHeader;

typedef struct PiMcpEnv {
    char *key;
    char *val;
} PiMcpEnv;

typedef struct PiMcpServer {
    char *name;
    bool is_http;
    /* stdio fields */
    char *command;
    char **args;
    size_t arg_count;
    PiMcpEnv *envs;
    size_t env_count;
    pid_t pid;
    int stdin_fd;
    int stdout_fd;
    /* http fields */
    char *url;
    PiMcpHeader *headers;
    size_t header_count;
    char *session_id;
    /* runtime state */
    bool connected;
    int next_rpc_id;
    char *last_error;
} PiMcpServer;

typedef struct PiMcpManager {
    PiMcpServer *servers;
    size_t server_count;
    size_t server_cap;

    PiMcpTool *tools;
    size_t tool_count;
    size_t tool_cap;

    PiMcpResource *resources;
    size_t resource_count;
    size_t resource_cap;

    PiMcpPrompt *prompts;
    size_t prompt_count;
    size_t prompt_cap;
} PiMcpManager;

void pi_mcp_init(PiMcpManager *m);
void pi_mcp_free(PiMcpManager *m);
void pi_mcp_load_and_connect(PiMcpManager *m, const char *cwd, bool disabled);
bool pi_mcp_has_tool(const PiMcpManager *m, const char *full_name);
char *pi_mcp_call_tool(PiMcpManager *m, const char *full_name, const char *args_json, bool *is_error);
char *pi_mcp_list_resources_text(const PiMcpManager *m);
char *pi_mcp_read_resource(PiMcpManager *m, const char *uri, bool *is_error);
const PiMcpPrompt *pi_mcp_find_prompt(const PiMcpManager *m, const char *full_name);
char *pi_mcp_get_prompt(PiMcpManager *m, const char *full_name, const char *args_json, bool *is_error);
char *pi_mcp_format_status(const PiMcpManager *m);

/* CLI entrypoint: pi mcp <add|remove|list|auth> ... */
int pi_mcp_cli(int argc, char **argv, const char *cwd);

#endif /* PI_MCP_H */
