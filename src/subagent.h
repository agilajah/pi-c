#ifndef PI_SUBAGENT_H
#define PI_SUBAGENT_H

#include "str.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct PiAgent;

typedef struct PiSubagentStats {
    int64_t ttft_ms;
    double tok_per_sec;
    int64_t input_tokens;
    int64_t output_tokens;
    int64_t cache_read_tokens;
    double cost_usd;
    bool partial;
} PiSubagentStats;

typedef struct PiSubagentRecord {
    char *role;
    char *task_preview;
    bool ok;
    int64_t elapsed_ms;
    PiSubagentStats stats;
} PiSubagentRecord;

typedef struct PiSubagentLog {
    PiSubagentRecord items[128];
    size_t count;
} PiSubagentLog;

void pi_subagent_log_init(PiSubagentLog *log);
void pi_subagent_log_free(PiSubagentLog *log);
void pi_subagent_log_add(PiSubagentLog *log, const char *role, const char *task, bool ok, int64_t elapsed_ms);
void pi_subagent_log_add_ex(PiSubagentLog *log, const char *role, const char *task, bool ok, int64_t elapsed_ms, const PiSubagentStats *stats);
char *pi_subagent_format_log(const PiSubagentLog *log);

char *pi_subagent_exec(struct PiAgent *parent, const char *args_json, bool *is_error);
char *pi_subagent_build_preflight_context(struct PiAgent *parent, const char *eff_cwd, const char *args_json);
bool pi_subagent_run_verify_cmd(const char *cwd, const char *verify_cmd, StrBuf *out_buf);
size_t pi_subagent_parse_error_files(const char *output, char **out_paths, size_t max_paths);

#endif /* PI_SUBAGENT_H */
