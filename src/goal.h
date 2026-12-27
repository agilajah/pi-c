#ifndef PI_GOAL_H
#define PI_GOAL_H

#include "str.h"
#include <stdbool.h>
#include <stddef.h>

typedef struct PiGoalItem {
    int id;
    char *text;
    bool done;
} PiGoalItem;

typedef struct PiGoalState {
    bool active;
    char *objective;
    char *notes;
    int iterations;
    PiGoalItem items[64];
    int item_count;
    int next_id;
    char *path;
} PiGoalState;

void pi_goal_init(PiGoalState *g, const char *cwd);
void pi_goal_free(PiGoalState *g);
bool pi_goal_load(PiGoalState *g);
bool pi_goal_save(const PiGoalState *g);

void pi_goal_start(PiGoalState *g, const char *objective);
void pi_goal_complete(PiGoalState *g, const char *summary);
void pi_goal_cancel(PiGoalState *g);

void pi_goal_format_prompt(const PiGoalState *g, StrBuf *out);
char *pi_goal_format_status(const PiGoalState *g);

bool pi_goal_is_tool(const PiGoalState *g, const char *tool_name);
char *pi_goal_exec_tool(PiGoalState *g, const char *tool_name, const char *args_json, bool *is_error);

#endif /* PI_GOAL_H */
