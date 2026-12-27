#include "goal.h"
#include "json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void pi_goal_init(PiGoalState *g, const char *cwd) {
    memset(g, 0, sizeof(*g));
    g->next_id = 1;
    g->path = pi_path_join(cwd && cwd[0] ? cwd : ".", ".pi/goal.json");
}

static void clear_goal_fields(PiGoalState *g) {
    free(g->objective);
    g->objective = NULL;
    free(g->notes);
    g->notes = NULL;
    for (int i = 0; i < g->item_count; i++) {
        free(g->items[i].text);
        g->items[i].text = NULL;
    }
    g->item_count = 0;
    g->next_id = 1;
    g->iterations = 0;
    g->active = false;
}

void pi_goal_free(PiGoalState *g) {
    if (!g) return;
    clear_goal_fields(g);
    free(g->path);
    g->path = NULL;
}

bool pi_goal_load(PiGoalState *g) {
    if (!g || !g->path || !pi_file_exists(g->path)) return false;
    size_t len = 0;
    char *raw = pi_read_file(g->path, &len);
    if (!raw) return false;
    char jerr[128];
    JsonVal *root = json_parse(raw, jerr, sizeof(jerr));
    free(raw);
    if (!root) return false;

    clear_goal_fields(g);
    g->active = json_get_bool(root, "active", false);
    const char *obj = json_get_str(root, "objective", NULL);
    if (obj) g->objective = pi_strdup(obj);
    const char *notes = json_get_str(root, "notes", NULL);
    if (notes) g->notes = pi_strdup(notes);
    g->iterations = (int)json_get_num(root, "iterations", 0);
    g->next_id = (int)json_get_num(root, "next_id", 1);
    if (g->next_id < 1) g->next_id = 1;

    JsonVal *items = json_obj_get(root, "items");
    size_t n = json_arr_len(items);
    for (size_t i = 0; i < n && g->item_count < 64; i++) {
        JsonVal *it = json_arr_get(items, i);
        int id = (int)json_get_num(it, "id", (double)g->next_id);
        const char *txt = json_get_str(it, "text", "");
        bool done = json_get_bool(it, "done", false);
        g->items[g->item_count].id = id;
        g->items[g->item_count].text = pi_strdup(txt);
        g->items[g->item_count].done = done;
        g->item_count++;
        if (id >= g->next_id) g->next_id = id + 1;
    }
    json_free(root);
    return true;
}

bool pi_goal_save(const PiGoalState *g) {
    if (!g || !g->path) return false;
    char *dir = pi_strdup(g->path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        pi_mkdir_p(dir);
    }
    free(dir);

    StrBuf sb;
    sb_init(&sb);
    sb_printf(&sb, "{\"active\":%s,\"iterations\":%d,\"next_id\":%d,\"objective\":",
              g->active ? "true" : "false", g->iterations, g->next_id);
    json_write_escaped(&sb, g->objective ? g->objective : "");
    sb_puts(&sb, ",\"notes\":");
    json_write_escaped(&sb, g->notes ? g->notes : "");
    sb_puts(&sb, ",\"items\":[");
    for (int i = 0; i < g->item_count; i++) {
        if (i > 0) sb_putc(&sb, ',');
        sb_printf(&sb, "{\"id\":%d,\"done\":%s,\"text\":", g->items[i].id, g->items[i].done ? "true" : "false");
        json_write_escaped(&sb, g->items[i].text ? g->items[i].text : "");
        sb_putc(&sb, '}');
    }
    sb_puts(&sb, "]}\n");
    bool ok = pi_write_file(g->path, sb.data, sb.len);
    sb_free(&sb);
    return ok;
}

void pi_goal_start(PiGoalState *g, const char *objective) {
    clear_goal_fields(g);
    g->active = true;
    g->objective = pi_strdup(objective ? objective : "");
    pi_goal_save(g);
}

void pi_goal_complete(PiGoalState *g, const char *summary) {
    g->active = false;
    if (summary && summary[0]) {
        free(g->notes);
        g->notes = pi_strdup(summary);
    }
    pi_goal_save(g);
}

void pi_goal_cancel(PiGoalState *g) {
    g->active = false;
    pi_goal_save(g);
}

void pi_goal_format_prompt(const PiGoalState *g, StrBuf *out) {
    if (!g || !g->active || !out) return;
    sb_puts(out, "\n\n# Active Goal\n");
    sb_printf(out, "Objective: %s\n", g->objective ? g->objective : "");
    if (g->item_count > 0) {
        sb_puts(out, "Criteria:\n");
        for (int i = 0; i < g->item_count; i++) {
            sb_printf(out, "- [%c] #%d: %s\n", g->items[i].done ? 'x' : ' ', g->items[i].id, g->items[i].text);
        }
    }
    if (g->notes && g->notes[0]) {
        sb_printf(out, "Notes: %s\n", g->notes);
    }
    sb_puts(out, "Use `goal_update` to track progress and `goal_complete` when the objective is verified.\n");
}

char *pi_goal_format_status(const PiGoalState *g) {
    StrBuf sb;
    sb_init(&sb);
    if (!g || !g->objective || !g->objective[0]) {
        sb_puts(&sb, "No active goal. Start one with: /goal <objective>");
        return sb_take(&sb);
    }
    sb_printf(&sb, "Goal [%s]: %s\n", g->active ? "ACTIVE" : "DONE", g->objective);
    for (int i = 0; i < g->item_count; i++) {
        sb_printf(&sb, "  [%c] #%d: %s\n", g->items[i].done ? 'x' : ' ', g->items[i].id, g->items[i].text);
    }
    if (g->notes && g->notes[0]) sb_printf(&sb, "Notes: %s\n", g->notes);
    return sb_take(&sb);
}

bool pi_goal_is_tool(const PiGoalState *g, const char *tool_name) {
    if (!g || !g->active || !tool_name) return false;
    return strcmp(tool_name, "goal_update") == 0 || strcmp(tool_name, "goal_complete") == 0;
}

char *pi_goal_exec_tool(PiGoalState *g, const char *tool_name, const char *args_json, bool *is_error) {
    if (is_error) *is_error = false;
    if (!g || !g->active) {
        if (is_error) *is_error = true;
        return pi_strdup("no active goal");
    }
    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) {
        if (is_error) *is_error = true;
        return pi_strdup(jerr);
    }

    if (strcmp(tool_name, "goal_complete") == 0) {
        const char *summary = json_get_str(args, "summary", "Goal completed");
        pi_goal_complete(g, summary);
        StrBuf sb;
        sb_init(&sb);
        sb_printf(&sb, "Goal marked complete: %s", summary);
        json_free(args);
        return sb_take(&sb);
    }

    const char *action = json_get_str(args, "action", "status");
    if (strcmp(action, "add") == 0) {
        const char *text = json_get_str(args, "text", NULL);
        if (!text || !text[0] || g->item_count >= 64) {
            json_free(args);
            if (is_error) *is_error = true;
            return pi_strdup("goal_update add requires 'text' (max 64 items)");
        }
        int id = g->next_id++;
        g->items[g->item_count].id = id;
        g->items[g->item_count].text = pi_strdup(text);
        g->items[g->item_count].done = false;
        g->item_count++;
        pi_goal_save(g);
        json_free(args);
        StrBuf sb; sb_init(&sb);
        sb_printf(&sb, "Added goal criterion #%d: %s", id, text);
        return sb_take(&sb);
    } else if (strcmp(action, "done") == 0 || strcmp(action, "undone") == 0) {
        int id = (int)json_get_num(args, "id", 0);
        bool mark = (strcmp(action, "done") == 0);
        json_free(args);
        for (int i = 0; i < g->item_count; i++) {
            if (g->items[i].id == id) {
                g->items[i].done = mark;
                pi_goal_save(g);
                StrBuf sb; sb_init(&sb);
                sb_printf(&sb, "Goal criterion #%d marked %s", id, mark ? "done" : "pending");
                return sb_take(&sb);
            }
        }
        if (is_error) *is_error = true;
        StrBuf sb; sb_init(&sb);
        sb_printf(&sb, "goal criterion #%d not found", id);
        return sb_take(&sb);
    } else if (strcmp(action, "note") == 0) {
        const char *text = json_get_str(args, "text", "");
        free(g->notes);
        g->notes = pi_strdup(text);
        pi_goal_save(g);
        json_free(args);
        return pi_strdup("Updated goal notes");
    }

    json_free(args);
    return pi_goal_format_status(g);
}
