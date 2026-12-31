#include "pi_ext.h"
#include "../src/json.h"
#include "../src/str.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct TodoItem {
    int id;
    bool done;
    char *text;
} TodoItem;

static TodoItem g_todos[128];
static int g_todo_count = 0;
static int g_next_id = 1;

static char *todo_format_list(void) {
    StrBuf sb;
    sb_init(&sb);
    if (g_todo_count == 0) {
        sb_puts(&sb, "(no todo items)");
        return sb_take(&sb);
    }
    for (int i = 0; i < g_todo_count; i++) {
        sb_printf(&sb, "[%c] #%d: %s\n", g_todos[i].done ? 'x' : ' ', g_todos[i].id, g_todos[i].text);
    }
    return sb_take(&sb);
}

static char *todo_execute(const char *args_json, void *userdata, bool *is_error) {
    (void)userdata;
    if (is_error) *is_error = false;
    char err[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", err, sizeof(err));
    if (!args) { if (is_error) *is_error = true; return pi_strdup(err); }

    const char *action = json_get_str(args, "action", "list");
    if (strcmp(action, "add") == 0) {
        const char *text = json_get_str(args, "text", NULL);
        if (!text || !text[0]) {
            json_free(args);
            if (is_error) *is_error = true;
            return pi_strdup("todo add requires 'text'");
        }
        if (g_todo_count >= 128) {
            json_free(args);
            if (is_error) *is_error = true;
            return pi_strdup("todo list full (max 128)");
        }
        int id = g_next_id++;
        g_todos[g_todo_count].id = id;
        g_todos[g_todo_count].done = false;
        g_todos[g_todo_count].text = pi_strdup(text);
        g_todo_count++;
        json_free(args);
        StrBuf sb;
        sb_init(&sb);
        sb_printf(&sb, "Added todo #%d: %s", id, g_todos[g_todo_count - 1].text);
        return sb_take(&sb);
    } else if (strcmp(action, "done") == 0) {
        int id = (int)json_get_num(args, "id", 0);
        json_free(args);
        for (int i = 0; i < g_todo_count; i++) {
            if (g_todos[i].id == id) {
                g_todos[i].done = true;
                StrBuf sb;
                sb_init(&sb);
                sb_printf(&sb, "Marked todo #%d done", id);
                return sb_take(&sb);
            }
        }
        if (is_error) *is_error = true;
        StrBuf sb;
        sb_init(&sb);
        sb_printf(&sb, "todo #%d not found", id);
        return sb_take(&sb);
    } else if (strcmp(action, "clear") == 0) {
        for (int i = 0; i < g_todo_count; i++) {
            free(g_todos[i].text);
            g_todos[i].text = NULL;
        }
        g_todo_count = 0;
        g_next_id = 1;
        json_free(args);
        return pi_strdup("Cleared todo list");
    } else {
        json_free(args);
        return todo_format_list();
    }
}

static int todo_cmd(const char *args, void *userdata) {
    (void)userdata;
    if (!args || !args[0] || strcmp(args, "list") == 0) {
        char *list = todo_format_list();
        printf("%s\n", list);
        free(list);
    } else if (pi_starts_with(args, "add ")) {
        StrBuf j;
        sb_init(&j);
        sb_puts(&j, "{\"action\":\"add\",\"text\":");
        json_write_escaped(&j, args + 4);
        sb_putc(&j, '}');
        bool err = false;
        char *r = todo_execute(j.data, NULL, &err);
        printf("%s\n", r);
        free(r);
        sb_free(&j);
    } else if (pi_starts_with(args, "done ")) {
        StrBuf j;
        sb_init(&j);
        sb_printf(&j, "{\"action\":\"done\",\"id\":%d}", atoi(args + 5));
        bool err = false;
        char *r = todo_execute(j.data, NULL, &err);
        printf("%s\n", r);
        free(r);
        sb_free(&j);
    } else if (strcmp(args, "clear") == 0) {
        bool err = false;
        char *r = todo_execute("{\"action\":\"clear\"}", NULL, &err);
        printf("%s\n", r);
        free(r);
    } else {
        printf("Usage: /todo [list|add <text>|done <id>|clear]\n");
    }
    return 0;
}

PI_EXTENSION(todo_tool) {
    api->set_metadata(api, "todo_tool", "1.0.0", "Built-in in-session todo list tool and /todo command");
    PiExtTool tool = {
        "todo",
        "Manage a lightweight in-session task checklist (add, done, list, clear).",
        "{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\",\"enum\":[\"add\",\"done\",\"list\",\"clear\"]},\"text\":{\"type\":\"string\",\"description\":\"Item text for add\"},\"id\":{\"type\":\"integer\",\"description\":\"Item id for done\"}},\"required\":[\"action\"]}",
        todo_execute,
        NULL,
        false
    };
    api->register_tool(api, &tool);
    PiExtCommand cmd = { "todo", "Manage session todo list (/todo [list|add|done|clear])", todo_cmd, NULL };
    api->register_command(api, &cmd);
}
