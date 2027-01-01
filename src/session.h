#ifndef PI_SESSION_H
#define PI_SESSION_H

#include "provider.h"
#include <stdbool.h>
#include <stddef.h>

typedef struct PiSessionBgJob {
    char id[32];
    long pid;
    char *cwd;
    char *cmd;
    char *log_path;
    char *git_rev;
    int64_t started_ms;
    int exit_code;
    bool running;
} PiSessionBgJob;

typedef struct PiTaskCheckpoint {
    char *launch_cwd;
    char *active_worktree;
    char *active_branch;
    char *active_head;
    char *last_build_cwd;
    char *last_test_cwd;
    char *recent_files[8];
    size_t recent_file_count;
    char *last_test_cmd;
    char *last_test_status;   /* "pass" or "fail" */
    char *last_test_summary;  /* short 1-line summary */
    char *last_test_log;      /* disk path to raw output log */
    char *test_scope;         /* "focused"|"full"|"unknown" */
    char *test_git_rev;
    int test_exit_code;
    bool test_stale;
    char *artifact_status;    /* "built"|"signed"|"installed"|"verified" */
    char *unresolved_failure;
    char *next_step;
    PiSessionBgJob bg_jobs[16];
    size_t bg_job_count;
} PiTaskCheckpoint;

typedef struct PiSession {
    char *path;
    char *session_id;
    char *name;
    bool name_is_manual;
    char *cwd;
    char *last_entry_id;
    bool persistent;

    PiMessage *messages;
    size_t msg_count;
    size_t msg_cap;

    PiUsage total_usage;
    int compactions;

    char **pins;
    size_t pin_count;

    PiTaskCheckpoint checkpoint;
} PiSession;

void pi_session_init(PiSession *s, const char *cwd, bool persistent);
void pi_session_free(PiSession *s);

typedef struct PiSessionMeta {
    char *path;
    char *session_id;
    char *name;         /* explicit /name or auto-derived human-readable title */
    char *first_prompt; /* cleaned 1-line snippet of first user message */
    size_t msg_count;   /* number of message entries */
    int64_t mtime_sec;  /* file mtime (epoch seconds) */
} PiSessionMeta;

char *pi_session_make_title(const char *prompt);
bool pi_session_is_trivial_prompt(const char *title);
bool pi_session_read_meta(const char *path, PiSessionMeta *out);
void pi_session_free_meta(PiSessionMeta *m);

/* Open/create a new JSONL session file in ~/.pi/c-sessions/<cwd-slug>/ */
bool pi_session_create(PiSession *s, const char *model_id);
bool pi_session_load(PiSession *s, const char *path);
char *pi_session_find_latest(const char *cwd);
char *pi_session_resolve_path(const char *cwd, const char *spec);
char **pi_session_list(const char *cwd, size_t *out_count);
void pi_session_free_list(char **list, size_t count);

bool pi_session_append_msg(PiSession *s, const PiMessage *msg, const PiUsage *usage);
bool pi_session_push_mem_msg(PiSession *s, const PiMessage *msg);
bool pi_session_append_compaction(PiSession *s, const char *summary, size_t dropped_count);
bool pi_session_append_compaction_ex(PiSession *s, const char *summary, size_t dropped_count, size_t tokens_before);
bool pi_session_append_custom(PiSession *s, const char *custom_type, const char *data_json);
bool pi_session_add_pin(PiSession *s, const char *text);
bool pi_session_remove_pin(PiSession *s, size_t idx_1based);
void pi_session_clear_pins(PiSession *s);

void pi_session_checkpoint_set_cwd(PiSession *s, const char *cwd);
void pi_session_checkpoint_set_launch_cwd(PiSession *s, const char *cwd);
void pi_session_checkpoint_set_workspace(PiSession *s, const char *worktree, const char *branch);
void pi_session_checkpoint_set_head(PiSession *s, const char *head);
void pi_session_checkpoint_mark_test_stale(PiSession *s);
void pi_session_checkpoint_set_test_meta(PiSession *s, const char *scope, const char *git_rev, int exit_code, bool stale);
void pi_session_checkpoint_set_build_cwd(PiSession *s, const char *cwd, const char *artifact_status);
void pi_session_checkpoint_record_file(PiSession *s, const char *path);
void pi_session_checkpoint_record_test(PiSession *s, const char *cmd, bool passed, const char *summary);
void pi_session_checkpoint_set_test_ex(PiSession *s, const char *cwd, const char *short_cmd, bool passed, const char *summary, const char *log_path, const char *unresolved);
void pi_session_checkpoint_set_next_step(PiSession *s, const char *next_step);
void pi_session_checkpoint_upsert_job(PiSession *s, const char *id, long pid, const char *cwd, const char *cmd, const char *log_path, const char *git_rev, int64_t started_ms, bool running, int exit_code);
bool pi_session_checkpoint_save(PiSession *s);
char *pi_session_checkpoint_to_json(const PiSession *s);
bool pi_session_checkpoint_format(const PiSession *s, StrBuf *out);
bool pi_session_set_name(PiSession *s, const char *name);
bool pi_session_set_auto_name(PiSession *s, const char *name);
bool pi_session_fork(PiSession *s, const char *model_id, char *err_buf, size_t err_cap);
bool pi_session_rewind(PiSession *s, size_t keep_msg_count);
void pi_session_clear_messages(PiSession *s);
void pi_session_reset(PiSession *s);

/* Export a JSONL session file to a standalone HTML or Markdown transcript */
bool pi_session_export_html(const char *in_jsonl_path, const char *out_html_path, char *err_buf, size_t err_cap);
bool pi_session_export_md(const char *in_jsonl_path, const char *out_md_path, char *err_buf, size_t err_cap);

#endif /* PI_SESSION_H */
