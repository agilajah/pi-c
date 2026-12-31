#ifndef PI_SUBAGENT_H
#define PI_SUBAGENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct PiAgent;

typedef struct PiSubagentRecord {
    char *role;
    char *task_preview;
    bool ok;
    int64_t elapsed_ms;
} PiSubagentRecord;

typedef struct PiSubagentLog {
    PiSubagentRecord items[128];
    size_t count;
} PiSubagentLog;

void pi_subagent_log_init(PiSubagentLog *log);
void pi_subagent_log_free(PiSubagentLog *log);
void pi_subagent_log_add(PiSubagentLog *log, const char *role, const char *task, bool ok, int64_t elapsed_ms);
char *pi_subagent_format_log(const PiSubagentLog *log);

char *pi_subagent_exec(struct PiAgent *parent, const char *args_json, bool *is_error);

#endif /* PI_SUBAGENT_H */
