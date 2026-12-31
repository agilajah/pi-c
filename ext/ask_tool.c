#include "pi_ext.h"
#include "../src/json.h"
#include "../src/str.h"
#include "../src/tools.h"

#include <stdlib.h>
#include <string.h>

static char *ask_execute(const char *args_json, void *userdata, bool *is_error) {
    if (is_error) *is_error = false;
    PiExtRuntime *rt = (PiExtRuntime *)userdata;
    char err[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", err, sizeof(err));
    if (!args) {
        if (is_error) *is_error = true;
        return pi_strdup(err);
    }
    const char *question = json_get_str(args, "question", "");
    const char *def_ans = json_get_str(args, "default", "");
    if (!question[0]) {
        json_free(args);
        if (is_error) *is_error = true;
        return pi_strdup("ask requires a non-empty 'question'");
    }

    if (rt && rt->ctx.ask) {
        char *res = rt->ctx.ask(args_json, rt->ctx.host_ctx);
        json_free(args);
        if (res) return res;
        if (is_error) *is_error = true;
        return pi_strdup("cannot prompt user in non-interactive mode (provide a default or run interactively/RPC)");
    }

    if (def_ans[0]) {
        StrBuf sb;
        sb_init(&sb);
        sb_puts(&sb, "{\"answer\":");
        json_write_escaped(&sb, def_ans);
        sb_putc(&sb, '}');
        json_free(args);
        return sb_take(&sb);
    }

    json_free(args);
    if (is_error) *is_error = true;
    return pi_strdup("cannot prompt user in non-interactive mode (provide a default or run interactively/RPC)");
}

PI_EXTENSION(ask_tool) {
    api->set_metadata(api, "ask_tool", "1.0.0", "Built-in user question tool (terminal & bidirectional RPC)");
    PiExtTool tool = {
        "ask",
        "Ask the user a clarifying question or offer choices (single or multi-select). Works interactively in the terminal and over --mode rpc via ask_request/ask_response.",
        "{\"type\":\"object\",\"properties\":{"
            "\"question\":{\"type\":\"string\",\"description\":\"Question to ask the user\"},"
            "\"title\":{\"type\":\"string\",\"description\":\"Short header label\"},"
            "\"options\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":\"Optional list of choices\"},"
            "\"multi_select\":{\"type\":\"boolean\",\"description\":\"Allow picking multiple options\"},"
            "\"default\":{\"type\":\"string\",\"description\":\"Fallback answer if non-interactive or blank\"}"
        "},\"required\":[\"question\"]}",
        ask_execute,
        api->runtime,
        true
    };
    api->register_tool(api, &tool);
}
