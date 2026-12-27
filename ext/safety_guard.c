#include "pi_ext.h"
#include "../src/json.h"
#include "../src/str.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool g_guard_enabled = true;

static bool is_dangerous_bash(const char *cmd, const char **why) {
    if (!cmd) return false;
    if (strstr(cmd, "rm -rf /") && !strstr(cmd, "rm -rf /tmp")) {
        *why = "dangerous recursive delete on root";
        return true;
    }
    if (strstr(cmd, "rm -rf ~") || strstr(cmd, "rm -rf $HOME")) {
        *why = "dangerous recursive delete on home directory";
        return true;
    }
    if (pi_starts_with(cmd, "sudo ") || strstr(cmd, " sudo ")) {
        *why = "elevated sudo command";
        return true;
    }
    if (strstr(cmd, "git push --force") || strstr(cmd, "git push -f")) {
        *why = "force git push";
        return true;
    }
    return false;
}

static bool is_protected_path(const char *path) {
    if (!path) return false;
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    return strcmp(base, ".env") == 0 || pi_starts_with(base, ".env.");
}

static void guard_on_tool_call(PiExtContext *ctx, const char *tool_name, const char *args_json, PiExtHookResult *out, void *userdata) {
    (void)userdata;
    if (!g_guard_enabled || !tool_name || !args_json) return;

    char err[128];
    JsonVal *args = json_parse(args_json, err, sizeof(err));
    if (!args) return;

    if (strcmp(tool_name, "bash") == 0) {
        const char *cmd = json_get_str(args, "command", NULL);
        const char *why = NULL;
        if (is_dangerous_bash(cmd, &why)) {
            bool allowed = false;
            if (ctx && ctx->confirm) {
                allowed = ctx->confirm("safety_guard", why, ctx->host_ctx);
            }
            if (!allowed) {
                out->block = true;
                StrBuf sb;
                sb_init(&sb);
                sb_printf(&sb, "safety_guard blocked bash call (%s). Use /guard off to disable.", why);
                out->reason = sb_take(&sb);
            }
        }
    } else if (strcmp(tool_name, "write") == 0 || strcmp(tool_name, "edit") == 0) {
        const char *path = json_get_str(args, "path", NULL);
        if (is_protected_path(path)) {
            bool allowed = false;
            if (ctx && ctx->confirm) {
                StrBuf q;
                sb_init(&q);
                sb_printf(&q, "Allow modifying protected file '%s'?", path);
                allowed = ctx->confirm("safety_guard", q.data, ctx->host_ctx);
                sb_free(&q);
            }
            if (!allowed) {
                out->block = true;
                StrBuf sb;
                sb_init(&sb);
                sb_printf(&sb, "safety_guard blocked %s on protected file '%s'.", tool_name, path);
                out->reason = sb_take(&sb);
            }
        }
    }
    json_free(args);
}

static int guard_cmd(const char *args, void *userdata) {
    (void)userdata;
    if (!args || !args[0] || strcmp(args, "status") == 0) {
        printf("safety_guard: %s\n", g_guard_enabled ? "ON" : "OFF");
    } else if (strcmp(args, "on") == 0) {
        g_guard_enabled = true;
        printf("safety_guard: ON\n");
    } else if (strcmp(args, "off") == 0) {
        g_guard_enabled = false;
        printf("safety_guard: OFF\n");
    } else {
        printf("Usage: /guard [on|off|status]\n");
    }
    return 0;
}

PI_EXTENSION(safety_guard) {
    api->set_metadata(api, "safety_guard", "1.0.0", "Blocks dangerous bash commands and .env edits");
    PiExtHooks hooks = { 0 };
    hooks.on_tool_call = guard_on_tool_call;
    api->register_hooks(api, &hooks);
    PiExtCommand cmd = { "guard", "Toggle or inspect safety guard (/guard [on|off|status])", guard_cmd, NULL };
    api->register_command(api, &cmd);
}
