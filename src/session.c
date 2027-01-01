#include "session.h"
#include "json.h"
#include "settings.h"

#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static char *canon_dup(const char *path) {
    if (!path || !path[0]) return NULL;
    char resolved[PATH_MAX];
    if (realpath(path, resolved)) return pi_strdup(resolved);
    return pi_strdup(path);
}

static char *session_dir_for_cwd(const char *cwd) {
    char *override = pi_settings_session_dir();
    if (override) return override;
    char *home = pi_home_dir();
    char *slug = pi_cwd_slug(cwd);
    StrBuf sb;
    sb_init(&sb);
    sb_printf(&sb, "%s/.pi/c-sessions/%s", home, slug);
    free(home);
    free(slug);
    return sb_take(&sb);
}

void pi_session_init(PiSession *s, const char *cwd, bool persistent) {
    memset(s, 0, sizeof(*s));
    s->cwd = pi_strdup(cwd ? cwd : ".");
    s->persistent = persistent;
    s->session_id = pi_rand_id();
}

void pi_session_clear_messages(PiSession *s) {
    for (size_t i = 0; i < s->msg_count; i++) pi_msg_free(&s->messages[i]);
    free(s->messages);
    s->messages = NULL;
    s->msg_count = 0;
    s->msg_cap = 0;
}

static void checkpoint_clear_job(PiSessionBgJob *jb) {
    if (!jb) return;
    free(jb->cwd);
    free(jb->cmd);
    free(jb->log_path);
    free(jb->git_rev);
    memset(jb, 0, sizeof(*jb));
}

static void checkpoint_clear(PiTaskCheckpoint *cp) {
    if (!cp) return;
    free(cp->launch_cwd);
    free(cp->active_worktree);
    free(cp->active_branch);
    free(cp->active_head);
    free(cp->last_build_cwd);
    free(cp->last_test_cwd);
    for (size_t i = 0; i < cp->recent_file_count; i++) free(cp->recent_files[i]);
    free(cp->last_test_cmd);
    free(cp->last_test_status);
    free(cp->last_test_summary);
    free(cp->last_test_log);
    free(cp->test_scope);
    free(cp->test_git_rev);
    free(cp->artifact_status);
    free(cp->unresolved_failure);
    free(cp->next_step);
    for (size_t i = 0; i < cp->bg_job_count; i++) checkpoint_clear_job(&cp->bg_jobs[i]);
    memset(cp, 0, sizeof(*cp));
}

void pi_session_free(PiSession *s) {
    if (!s) return;
    pi_session_clear_messages(s);
    free(s->path);
    free(s->session_id);
    free(s->name);
    free(s->cwd);
    free(s->last_entry_id);
    for (size_t i = 0; i < s->pin_count; i++) free(s->pins[i]);
    free(s->pins);
    checkpoint_clear(&s->checkpoint);
    memset(s, 0, sizeof(*s));
}

void pi_session_reset(PiSession *s) {
    if (!s) return;
    pi_session_clear_messages(s);
    free(s->path);
    s->path = NULL;
    free(s->last_entry_id);
    s->last_entry_id = NULL;
    free(s->name);
    s->name = NULL;
    s->name_is_manual = false;
    for (size_t i = 0; i < s->pin_count; i++) free(s->pins[i]);
    free(s->pins);
    s->pins = NULL;
    s->pin_count = 0;
    checkpoint_clear(&s->checkpoint);
    free(s->session_id);
    s->session_id = pi_rand_id();
    memset(&s->total_usage, 0, sizeof(s->total_usage));
    s->compactions = 0;
}

static bool clone_msg_into_session(PiSession *s, const PiMessage *src) {
    if (s->msg_count == s->msg_cap) {
        size_t ncap = s->msg_cap ? s->msg_cap * 2 : 16;
        PiMessage *nm = (PiMessage *)realloc(s->messages, ncap * sizeof(PiMessage));
        if (!nm) return false;
        s->messages = nm;
        s->msg_cap = ncap;
    }
    PiMessage *dst = &s->messages[s->msg_count++];
    pi_msg_init(dst, src->role);
    dst->timestamp_ms = src->timestamp_ms;
    for (size_t i = 0; i < src->block_count; i++) {
        const PiContentBlock *b = &src->blocks[i];
        switch (b->type) {
            case PI_BLOCK_TEXT: pi_msg_add_text(dst, b->text); break;
            case PI_BLOCK_THINKING: pi_msg_add_thinking(dst, b->text); break;
            case PI_BLOCK_TOOL_CALL:
                pi_msg_add_tool_call(dst, b->id, b->name, b->args_json);
                if (b->thought_sig && dst->block_count > 0) {
                    dst->blocks[dst->block_count - 1].thought_sig = pi_strdup(b->thought_sig);
                }
                break;
            case PI_BLOCK_TOOL_RESULT: pi_msg_add_tool_result(dst, b->id, b->name, b->text, b->is_error); break;
            case PI_BLOCK_IMAGE: pi_msg_add_image(dst, b->mime_type, b->text, b->name); break;
        }
    }
    return true;
}

static bool append_jsonl_line(const char *path, const char *line) {
    if (!path || !line) return false;
    FILE *f = fopen(path, "ab");
    if (!f) return false;
    fputs(line, f);
    fputc('\n', f);
    return fclose(f) == 0;
}

static void write_valid_json_value(StrBuf *sb, const char *json_str, const char *fallback) {
    if (json_str && json_str[0]) {
        char jerr[128];
        JsonVal *v = json_parse(json_str, jerr, sizeof(jerr));
        if (v) {
            sb_puts(sb, json_str);
            json_free(v);
            return;
        }
    }
    sb_puts(sb, fallback ? fallback : "null");
}

static void write_valid_json_obj_sess(StrBuf *sb, const char *json_str) {
    if (json_str && json_str[0]) {
        char jerr[128];
        JsonVal *v = json_parse(json_str, jerr, sizeof(jerr));
        if (v && v->type == JSON_OBJ) {
            sb_puts(sb, json_str);
            json_free(v);
            return;
        }
        json_free(v);
    }
    sb_puts(sb, "{}");
}

bool pi_session_create(PiSession *s, const char *model_id) {
    if (!s->persistent) return true;
    char *dir = session_dir_for_cwd(s->cwd);
    if (!pi_mkdir_p(dir)) {
        free(dir);
        return false;
    }
    char *ts = pi_iso_timestamp();
    char *iso_utc = pi_iso_timestamp_utc();
    if (!s->session_id) s->session_id = pi_rand_id();
    StrBuf p;
    sb_init(&p);
    sb_printf(&p, "%s/%s-%s.jsonl", dir, ts, s->session_id);
    free(dir);
    free(ts);
    free(s->path);
    s->path = sb_take(&p);

    StrBuf line;
    sb_init(&line);
    sb_puts(&line, "{\"type\":\"session\",\"version\":3,\"id\":");
    json_write_escaped(&line, s->session_id);
    sb_puts(&line, ",\"timestamp\":");
    json_write_escaped(&line, iso_utc);
    sb_puts(&line, ",\"cwd\":");
    json_write_escaped(&line, s->cwd);
    sb_putc(&line, '}');
    bool ok = append_jsonl_line(s->path, line.data);
    sb_free(&line);

    if (ok && model_id && model_id[0]) {
        char *eid = pi_rand_id();
        StrBuf mc;
        sb_init(&mc);
        sb_puts(&mc, "{\"type\":\"model_change\",\"id\":");
        json_write_escaped(&mc, eid);
        sb_puts(&mc, ",\"parentId\":null,\"timestamp\":");
        json_write_escaped(&mc, iso_utc);
        sb_puts(&mc, ",\"provider\":\"\",\"modelId\":");
        json_write_escaped(&mc, model_id);
        sb_putc(&mc, '}');
        if (append_jsonl_line(s->path, mc.data)) {
            free(s->last_entry_id);
            s->last_entry_id = eid;
        } else {
            free(eid);
        }
        sb_free(&mc);
    }
    free(iso_utc);
    return ok;
}

static bool write_msg_jsonl_line(PiSession *s, const PiMessage *msg, const PiUsage *usage);

bool pi_session_append_msg(PiSession *s, const PiMessage *msg, const PiUsage *usage) {
    if (!clone_msg_into_session(s, msg)) return false;
    if (usage) {
        s->total_usage.input_tokens += usage->input_tokens;
        s->total_usage.output_tokens += usage->output_tokens;
        s->total_usage.cache_read_tokens += usage->cache_read_tokens;
        s->total_usage.cache_write_tokens += usage->cache_write_tokens;
        s->total_usage.cost_usd += usage->cost_usd;
    }
    if (!s->persistent || !s->path) return true;
    return write_msg_jsonl_line(s, msg, usage);
}

bool pi_session_push_mem_msg(PiSession *s, const PiMessage *msg) {
    if (!s || !msg) return false;
    return clone_msg_into_session(s, msg);
}

bool pi_session_append_compaction_ex(PiSession *s, const char *summary, size_t dropped_count, size_t tokens_before) {
    s->compactions++;
    if (!s->persistent || !s->path) return true;
    char *eid = pi_rand_id();
    char *iso_utc = pi_iso_timestamp_utc();
    StrBuf line;
    sb_init(&line);
    sb_puts(&line, "{\"type\":\"compaction\",\"id\":");
    json_write_escaped(&line, eid);
    sb_puts(&line, ",\"parentId\":");
    if (s->last_entry_id) json_write_escaped(&line, s->last_entry_id);
    else sb_puts(&line, "null");
    sb_puts(&line, ",\"timestamp\":");
    json_write_escaped(&line, iso_utc);
    sb_puts(&line, ",\"summary\":");
    json_write_escaped(&line, summary ? summary : "");
    sb_puts(&line, ",\"firstKeptEntryId\":");
    json_write_escaped(&line, s->last_entry_id ? s->last_entry_id : eid);
    sb_printf(&line, ",\"tokensBefore\":%zu,\"dropped\":%zu}", tokens_before, dropped_count);
    bool ok = append_jsonl_line(s->path, line.data);
    sb_free(&line);
    free(iso_utc);
    free(s->last_entry_id);
    s->last_entry_id = eid;
    return ok;
}

bool pi_session_append_compaction(PiSession *s, const char *summary, size_t dropped_count) {
    return pi_session_append_compaction_ex(s, summary, dropped_count, 0);
}

static bool pin_add_mem(PiSession *s, const char *text) {
    if (!s || !text || !text[0] || s->pin_count >= 16) return false;
    for (size_t i = 0; i < s->pin_count; i++) {
        if (s->pins[i] && strcmp(s->pins[i], text) == 0) return true;
    }
    char **np = (char **)realloc(s->pins, (s->pin_count + 1) * sizeof(char *));
    if (!np) return false;
    s->pins = np;
    s->pins[s->pin_count++] = pi_strdup(text);
    return true;
}

static bool pin_remove_mem(PiSession *s, size_t idx_1based) {
    if (!s || idx_1based == 0 || idx_1based > s->pin_count) return false;
    size_t idx = idx_1based - 1;
    free(s->pins[idx]);
    for (size_t i = idx; i + 1 < s->pin_count; i++) s->pins[i] = s->pins[i + 1];
    s->pin_count--;
    return true;
}

bool pi_session_add_pin(PiSession *s, const char *text) {
    if (!s || !text) return false;
    char *copy = pi_strdup(text);
    char *t = pi_trim_inplace(copy);
    if (!t[0]) { free(copy); return false; }
    bool already = false;
    for (size_t i = 0; i < s->pin_count; i++) {
        if (s->pins[i] && strcmp(s->pins[i], t) == 0) { already = true; break; }
    }
    if (!already && !pin_add_mem(s, t)) { free(copy); return false; }
    bool ok = true;
    if (!already) {
        StrBuf d; sb_init(&d);
        sb_puts(&d, "{\"text\":");
        json_write_escaped(&d, t);
        sb_putc(&d, '}');
        ok = pi_session_append_custom(s, "pin", d.data);
        sb_free(&d);
    }
    free(copy);
    return ok;
}

bool pi_session_remove_pin(PiSession *s, size_t idx_1based) {
    if (!pin_remove_mem(s, idx_1based)) return false;
    char data[64];
    snprintf(data, sizeof(data), "{\"index\":%zu}", idx_1based);
    return pi_session_append_custom(s, "unpin", data);
}

void pi_session_clear_pins(PiSession *s) {
    if (!s) return;
    for (size_t i = 0; i < s->pin_count; i++) free(s->pins[i]);
    free(s->pins);
    s->pins = NULL;
    s->pin_count = 0;
    (void)pi_session_append_custom(s, "unpin", "{\"all\":true}");
}

void pi_session_checkpoint_set_cwd(PiSession *s, const char *cwd) {
    if (!s || !cwd || !cwd[0]) return;
    free(s->checkpoint.active_worktree);
    s->checkpoint.active_worktree = canon_dup(cwd);
}

void pi_session_checkpoint_set_launch_cwd(PiSession *s, const char *cwd) {
    if (!s || !cwd || !cwd[0]) return;
    free(s->checkpoint.launch_cwd);
    s->checkpoint.launch_cwd = canon_dup(cwd);
}

void pi_session_checkpoint_set_workspace(PiSession *s, const char *worktree, const char *branch) {
    if (!s) return;
    if (worktree && worktree[0]) {
        free(s->checkpoint.active_worktree);
        s->checkpoint.active_worktree = canon_dup(worktree);
    }
    if (branch) {
        free(s->checkpoint.active_branch);
        s->checkpoint.active_branch = branch[0] ? pi_strdup(branch) : NULL;
    }
}

void pi_session_checkpoint_set_head(PiSession *s, const char *head) {
    if (!s) return;
    free(s->checkpoint.active_head);
    s->checkpoint.active_head = (head && head[0]) ? pi_strdup(head) : NULL;
}

void pi_session_checkpoint_mark_test_stale(PiSession *s) {
    if (!s) return;
    if (s->checkpoint.last_test_cmd && s->checkpoint.last_test_cmd[0]) {
        s->checkpoint.test_stale = true;
    }
}

void pi_session_checkpoint_set_test_meta(PiSession *s, const char *scope, const char *git_rev, int exit_code, bool stale) {
    if (!s) return;
    free(s->checkpoint.test_scope);
    s->checkpoint.test_scope = (scope && scope[0]) ? pi_strdup(scope) : pi_strdup("unknown");
    free(s->checkpoint.test_git_rev);
    s->checkpoint.test_git_rev = (git_rev && git_rev[0]) ? pi_strdup(git_rev) : NULL;
    s->checkpoint.test_exit_code = exit_code;
    s->checkpoint.test_stale = stale;
}

void pi_session_checkpoint_set_build_cwd(PiSession *s, const char *cwd, const char *artifact_status) {
    if (!s) return;
    if (cwd && cwd[0]) {
        free(s->checkpoint.last_build_cwd);
        s->checkpoint.last_build_cwd = canon_dup(cwd);
    }
    if (artifact_status && artifact_status[0]) {
        free(s->checkpoint.artifact_status);
        s->checkpoint.artifact_status = pi_strdup(artifact_status);
    }
}

void pi_session_checkpoint_set_next_step(PiSession *s, const char *next_step) {
    if (!s) return;
    free(s->checkpoint.next_step);
    s->checkpoint.next_step = (next_step && next_step[0]) ? pi_strdup(next_step) : NULL;
}

void pi_session_checkpoint_upsert_job(
    PiSession *s,
    const char *id,
    long pid,
    const char *cwd,
    const char *cmd,
    const char *log_path,
    const char *git_rev,
    int64_t started_ms,
    bool running,
    int exit_code
) {
    if (!s || !id || !id[0]) return;
    PiTaskCheckpoint *cp = &s->checkpoint;
    size_t idx = cp->bg_job_count;
    for (size_t i = 0; i < cp->bg_job_count; i++) {
        if (strcmp(cp->bg_jobs[i].id, id) == 0) {
            idx = i;
            break;
        }
    }
    if (idx == cp->bg_job_count) {
        if (cp->bg_job_count < 16) {
            cp->bg_job_count++;
        } else {
            checkpoint_clear_job(&cp->bg_jobs[0]);
            for (size_t i = 0; i < 15; i++) cp->bg_jobs[i] = cp->bg_jobs[i + 1];
            idx = 15;
            memset(&cp->bg_jobs[idx], 0, sizeof(cp->bg_jobs[idx]));
        }
    }
    PiSessionBgJob *jb = &cp->bg_jobs[idx];
    checkpoint_clear_job(jb);
    snprintf(jb->id, sizeof(jb->id), "%s", id);
    jb->pid = pid;
    jb->cwd = (cwd && cwd[0]) ? pi_strdup(cwd) : NULL;
    jb->cmd = (cmd && cmd[0]) ? pi_strdup(cmd) : NULL;
    jb->log_path = (log_path && log_path[0]) ? pi_strdup(log_path) : NULL;
    jb->git_rev = (git_rev && git_rev[0]) ? pi_strdup(git_rev) : NULL;
    jb->started_ms = started_ms;
    jb->running = running;
    jb->exit_code = exit_code;
}

void pi_session_checkpoint_record_file(PiSession *s, const char *path) {
    if (!s || !path || !path[0]) return;
    PiTaskCheckpoint *cp = &s->checkpoint;
    for (size_t i = 0; i < cp->recent_file_count; i++) {
        if (cp->recent_files[i] && strcmp(cp->recent_files[i], path) == 0) {
            char *keep = cp->recent_files[i];
            for (size_t j = i; j + 1 < cp->recent_file_count; j++) {
                cp->recent_files[j] = cp->recent_files[j + 1];
            }
            cp->recent_files[cp->recent_file_count - 1] = keep;
            return;
        }
    }
    if (cp->recent_file_count < 8) {
        cp->recent_files[cp->recent_file_count++] = pi_strdup(path);
    } else {
        free(cp->recent_files[0]);
        for (size_t i = 0; i < 7; i++) cp->recent_files[i] = cp->recent_files[i + 1];
        cp->recent_files[7] = pi_strdup(path);
    }
}

void pi_session_checkpoint_set_test_ex(
    PiSession *s,
    const char *cwd,
    const char *short_cmd,
    bool passed,
    const char *summary,
    const char *log_path,
    const char *unresolved
) {
    if (!s) return;
    PiTaskCheckpoint *cp = &s->checkpoint;
    if (cwd && cwd[0]) {
        free(cp->last_test_cwd);
        cp->last_test_cwd = pi_strdup(cwd);
    }
    if (short_cmd && short_cmd[0]) {
        free(cp->last_test_cmd);
        char cbuf[96];
        snprintf(cbuf, sizeof(cbuf), "%.80s", short_cmd);
        pi_trim_inplace(cbuf);
        cp->last_test_cmd = pi_strdup(cbuf);
    }
    free(cp->last_test_status);
    cp->last_test_status = pi_strdup(passed ? "pass" : "fail");
    free(cp->last_test_summary);
    if (summary && summary[0]) {
        char buf[160];
        snprintf(buf, sizeof(buf), "%s", summary);
        pi_trim_inplace(buf);
        cp->last_test_summary = pi_strdup(buf);
    } else {
        cp->last_test_summary = NULL;
    }
    free(cp->last_test_log);
    cp->last_test_log = (log_path && log_path[0]) ? pi_strdup(log_path) : NULL;
    free(cp->unresolved_failure);
    if (!passed && unresolved && unresolved[0]) {
        char ubuf[180];
        snprintf(ubuf, sizeof(ubuf), "%s", unresolved);
        pi_trim_inplace(ubuf);
        cp->unresolved_failure = pi_strdup(ubuf);
    } else {
        cp->unresolved_failure = NULL;
    }
}

void pi_session_checkpoint_record_test(PiSession *s, const char *cmd, bool passed, const char *summary) {
    pi_session_checkpoint_set_test_ex(s, NULL, cmd, passed, summary, NULL, passed ? NULL : summary);
}

static void ckpt_write_kv_str(StrBuf *d, bool *need_comma, const char *k, const char *v) {
    if (!v || !v[0]) return;
    if (*need_comma) sb_putc(d, ',');
    sb_putc(d, '"');
    sb_puts(d, k);
    sb_puts(d, "\":");
    json_write_escaped(d, v);
    *need_comma = true;
}

char *pi_session_checkpoint_to_json(const PiSession *s) {
    if (!s) return pi_strdup("{}");
    const PiTaskCheckpoint *cp = &s->checkpoint;
    StrBuf d;
    sb_init(&d);
    sb_putc(&d, '{');
    bool need_comma = false;
    ckpt_write_kv_str(&d, &need_comma, "launch_cwd", cp->launch_cwd);
    ckpt_write_kv_str(&d, &need_comma, "worktree", cp->active_worktree);
    ckpt_write_kv_str(&d, &need_comma, "branch", cp->active_branch);
    ckpt_write_kv_str(&d, &need_comma, "active_head", cp->active_head);
    ckpt_write_kv_str(&d, &need_comma, "last_build_cwd", cp->last_build_cwd);
    ckpt_write_kv_str(&d, &need_comma, "last_test_cwd", cp->last_test_cwd);
    if (cp->recent_file_count > 0) {
        if (need_comma) sb_putc(&d, ',');
        sb_puts(&d, "\"files\":[");
        for (size_t i = 0; i < cp->recent_file_count; i++) {
            if (i > 0) sb_putc(&d, ',');
            json_write_escaped(&d, cp->recent_files[i] ? cp->recent_files[i] : "");
        }
        sb_putc(&d, ']');
        need_comma = true;
    }
    ckpt_write_kv_str(&d, &need_comma, "last_test_cmd", cp->last_test_cmd);
    ckpt_write_kv_str(&d, &need_comma, "last_test_status", cp->last_test_status);
    ckpt_write_kv_str(&d, &need_comma, "last_test_summary", cp->last_test_summary);
    ckpt_write_kv_str(&d, &need_comma, "last_test_log", cp->last_test_log);
    ckpt_write_kv_str(&d, &need_comma, "test_scope", cp->test_scope);
    ckpt_write_kv_str(&d, &need_comma, "test_git_rev", cp->test_git_rev);
    if (cp->last_test_cmd && cp->last_test_cmd[0]) {
        if (need_comma) sb_putc(&d, ',');
        sb_printf(&d, "\"test_exit_code\":%d,\"test_stale\":%s",
            cp->test_exit_code, cp->test_stale ? "true" : "false");
        need_comma = true;
    }
    ckpt_write_kv_str(&d, &need_comma, "artifact_status", cp->artifact_status);
    ckpt_write_kv_str(&d, &need_comma, "unresolved_failure", cp->unresolved_failure);
    ckpt_write_kv_str(&d, &need_comma, "next_step", cp->next_step);
    if (cp->bg_job_count > 0) {
        if (need_comma) sb_putc(&d, ',');
        sb_puts(&d, "\"bg_jobs\":[");
        for (size_t i = 0; i < cp->bg_job_count; i++) {
            const PiSessionBgJob *jb = &cp->bg_jobs[i];
            if (i > 0) sb_putc(&d, ',');
            sb_puts(&d, "{\"id\":");
            json_write_escaped(&d, jb->id);
            sb_printf(&d, ",\"pid\":%ld,\"started_ms\":%lld,\"running\":%s,\"exit_code\":%d",
                jb->pid, (long long)jb->started_ms, jb->running ? "true" : "false", jb->exit_code);
            if (jb->cwd && jb->cwd[0]) { sb_puts(&d, ",\"cwd\":"); json_write_escaped(&d, jb->cwd); }
            if (jb->cmd && jb->cmd[0]) { sb_puts(&d, ",\"cmd\":"); json_write_escaped(&d, jb->cmd); }
            if (jb->log_path && jb->log_path[0]) { sb_puts(&d, ",\"log_path\":"); json_write_escaped(&d, jb->log_path); }
            if (jb->git_rev && jb->git_rev[0]) { sb_puts(&d, ",\"git_rev\":"); json_write_escaped(&d, jb->git_rev); }
            sb_putc(&d, '}');
        }
        sb_putc(&d, ']');
    }
    sb_putc(&d, '}');
    return sb_take(&d);
}

bool pi_session_checkpoint_save(PiSession *s) {
    if (!s) return false;
    const PiTaskCheckpoint *cp = &s->checkpoint;
    if ((!cp->launch_cwd || !cp->launch_cwd[0]) &&
        (!cp->active_worktree || !cp->active_worktree[0]) &&
        (!cp->last_build_cwd || !cp->last_build_cwd[0]) &&
        (!cp->last_test_cwd || !cp->last_test_cwd[0]) &&
        cp->recent_file_count == 0 &&
        (!cp->last_test_cmd || !cp->last_test_cmd[0]) &&
        (!cp->artifact_status || !cp->artifact_status[0]) &&
        (!cp->next_step || !cp->next_step[0]) &&
        cp->bg_job_count == 0) {
        return true;
    }
    char *json = pi_session_checkpoint_to_json(s);
    bool ok = pi_session_append_custom(s, "task_checkpoint", json);
    free(json);
    return ok;
}

bool pi_session_checkpoint_format(const PiSession *s, StrBuf *out) {
    if (!s || !out) return false;
    const PiTaskCheckpoint *cp = &s->checkpoint;
    bool has_wt = cp->active_worktree && cp->active_worktree[0];
    bool has_branch = cp->active_branch && cp->active_branch[0];
    bool has_launch = cp->launch_cwd && cp->launch_cwd[0];
    bool has_build = cp->last_build_cwd && cp->last_build_cwd[0];
    bool has_tcwd = cp->last_test_cwd && cp->last_test_cwd[0];
    bool has_files = cp->recent_file_count > 0;
    bool has_test = cp->last_test_cmd && cp->last_test_cmd[0];
    bool has_unres = cp->unresolved_failure && cp->unresolved_failure[0];
    bool has_art = cp->artifact_status && cp->artifact_status[0];
    bool has_jobs = cp->bg_job_count > 0;
    bool has_next = cp->next_step && cp->next_step[0];
    if (!has_wt && !has_files && !has_test && !has_build && !has_tcwd &&
        !has_unres && !has_art && !has_jobs && !has_next) {
        return false;
    }

    sb_puts(out, "# Task Checkpoint (Auto-Saved Across Compaction & Resume)\n");
    if (has_wt) {
        sb_printf(out, "- workspace: %s", cp->active_worktree);
        if (has_branch) sb_printf(out, " (branch: %s", cp->active_branch);
        if (cp->active_head && cp->active_head[0]) {
            sb_printf(out, has_branch ? ", HEAD: %s)" : " (HEAD: %s)", cp->active_head);
        } else if (has_branch) {
            sb_putc(out, ')');
        }
        if (has_launch && strcmp(cp->launch_cwd, cp->active_worktree) != 0) {
            sb_printf(out, " [launch_cwd: %s]", cp->launch_cwd);
        }
        sb_putc(out, '\n');
    } else if (has_launch) {
        sb_printf(out, "- launch_cwd: %s\n", cp->launch_cwd);
    }
    if (has_build || has_tcwd) {
        sb_puts(out, "- ");
        if (has_build) sb_printf(out, "last_build_cwd: %s", cp->last_build_cwd);
        if (has_build && has_tcwd) sb_puts(out, " | ");
        if (has_tcwd) sb_printf(out, "last_test_cwd: %s", cp->last_test_cwd);
        sb_putc(out, '\n');
    }
    if (has_files) {
        sb_puts(out, "- recent_files: ");
        for (size_t i = 0; i < cp->recent_file_count; i++) {
            if (i > 0) sb_puts(out, ", ");
            sb_puts(out, cp->recent_files[i]);
        }
        sb_putc(out, '\n');
    }
    if (has_test) {
        sb_printf(out, "- verification: %s",
            cp->last_test_status ? cp->last_test_status : "unknown");
        if (cp->test_scope && cp->test_scope[0]) sb_printf(out, " [%s]", cp->test_scope);
        if (cp->test_stale) sb_puts(out, " [STALE — re-verify after edits]");
        sb_printf(out, " (`%s`)", cp->last_test_cmd);
        if (cp->test_git_rev && cp->test_git_rev[0]) sb_printf(out, " @%s", cp->test_git_rev);
        if (cp->last_test_summary && cp->last_test_summary[0]) {
            sb_printf(out, " — %s", cp->last_test_summary);
        }
        if (cp->last_test_log && cp->last_test_log[0]) {
            sb_printf(out, " (log: %s)", cp->last_test_log);
        }
        sb_putc(out, '\n');
    }
    if (has_unres) {
        sb_printf(out, "- unresolved: %s\n", cp->unresolved_failure);
    }
    if (has_art) {
        sb_printf(out, "- artifact: %s\n", cp->artifact_status);
    }
    if (has_jobs) {
        sb_puts(out, "- active_jobs: ");
        for (size_t i = 0; i < cp->bg_job_count; i++) {
            const PiSessionBgJob *jb = &cp->bg_jobs[i];
            if (i > 0) sb_puts(out, "; ");
            sb_printf(out, "%s (%s, pid=%ld", jb->id, jb->running ? "running" : "exited", jb->pid);
            if (jb->log_path && jb->log_path[0]) sb_printf(out, ", log=%s", jb->log_path);
            sb_putc(out, ')');
        }
        sb_putc(out, '\n');
    }
    if (has_next) {
        sb_printf(out, "- next: %s\n", cp->next_step);
    }
    return true;
}

bool pi_session_append_custom(PiSession *s, const char *custom_type, const char *data_json) {
    if (!s || !custom_type || !custom_type[0]) return false;
    if (!s->persistent || !s->path) return true;
    char *eid = pi_rand_id();
    char *iso_utc = pi_iso_timestamp_utc();
    StrBuf line;
    sb_init(&line);
    sb_puts(&line, "{\"type\":\"custom\",\"id\":");
    json_write_escaped(&line, eid);
    sb_puts(&line, ",\"parentId\":");
    if (s->last_entry_id) json_write_escaped(&line, s->last_entry_id);
    else sb_puts(&line, "null");
    sb_puts(&line, ",\"timestamp\":");
    json_write_escaped(&line, iso_utc);
    sb_puts(&line, ",\"customType\":");
    json_write_escaped(&line, custom_type);
    sb_puts(&line, ",\"data\":");
    write_valid_json_value(&line, data_json, "null");
    sb_putc(&line, '}');
    bool ok = append_jsonl_line(s->path, line.data);
    sb_free(&line);
    free(iso_utc);
    if (ok) {
        free(s->last_entry_id);
        s->last_entry_id = eid;
    } else {
        free(eid);
    }
    return ok;
}

static bool write_msg_jsonl_line(PiSession *s, const PiMessage *msg, const PiUsage *usage) {
    char *iso_utc = pi_iso_timestamp_utc();
    int64_t ts_ms = pi_epoch_ms();

    /* Upstream pi v3 stores one entry per toolResult message. */
    if (msg->role == PI_ROLE_TOOL) {
        bool all_ok = true;
        for (size_t i = 0; i < msg->block_count; i++) {
            const PiContentBlock *b = &msg->blocks[i];
            if (b->type != PI_BLOCK_TOOL_RESULT) continue;
            char *eid = pi_rand_id();
            StrBuf line;
            sb_init(&line);
            sb_puts(&line, "{\"type\":\"message\",\"id\":");
            json_write_escaped(&line, eid);
            sb_puts(&line, ",\"parentId\":");
            if (s->last_entry_id) json_write_escaped(&line, s->last_entry_id);
            else sb_puts(&line, "null");
            sb_puts(&line, ",\"timestamp\":");
            json_write_escaped(&line, iso_utc);
            sb_puts(&line, ",\"message\":{\"role\":\"toolResult\",\"toolCallId\":");
            json_write_escaped(&line, b->id ? b->id : "");
            sb_puts(&line, ",\"toolName\":");
            json_write_escaped(&line, b->name ? b->name : "");
            sb_puts(&line, ",\"content\":[{\"type\":\"text\",\"text\":");
            json_write_escaped(&line, b->text ? b->text : "");
            sb_printf(&line, "}],\"isError\":%s,\"timestamp\":%lld}}",
                b->is_error ? "true" : "false", (long long)ts_ms);
            bool ok = append_jsonl_line(s->path, line.data);
            sb_free(&line);
            if (ok) {
                free(s->last_entry_id);
                s->last_entry_id = eid;
            } else {
                free(eid);
                all_ok = false;
            }
        }
        free(iso_utc);
        return all_ok;
    }

    char *eid = pi_rand_id();
    StrBuf line;
    sb_init(&line);
    sb_puts(&line, "{\"type\":\"message\",\"id\":");
    json_write_escaped(&line, eid);
    sb_puts(&line, ",\"parentId\":");
    if (s->last_entry_id) json_write_escaped(&line, s->last_entry_id);
    else sb_puts(&line, "null");
    sb_puts(&line, ",\"timestamp\":");
    json_write_escaped(&line, iso_utc);
    sb_puts(&line, ",\"message\":{\"role\":");
    json_write_escaped(&line, msg->role == PI_ROLE_ASSISTANT ? "assistant" : "user");
    sb_puts(&line, ",\"content\":[");
    bool first_b = true;
    for (size_t i = 0; i < msg->block_count; i++) {
        const PiContentBlock *b = &msg->blocks[i];
        if (!first_b) sb_putc(&line, ',');
        first_b = false;
        sb_putc(&line, '{');
        if (b->type == PI_BLOCK_TEXT) {
            sb_puts(&line, "\"type\":\"text\",\"text\":");
            json_write_escaped(&line, b->text ? b->text : "");
        } else if (b->type == PI_BLOCK_THINKING) {
            sb_puts(&line, "\"type\":\"thinking\",\"thinking\":");
            json_write_escaped(&line, b->text ? b->text : "");
        } else if (b->type == PI_BLOCK_TOOL_CALL) {
            sb_puts(&line, "\"type\":\"toolCall\",\"id\":");
            json_write_escaped(&line, b->id ? b->id : "");
            sb_puts(&line, ",\"name\":");
            json_write_escaped(&line, b->name ? b->name : "");
            sb_puts(&line, ",\"arguments\":");
            write_valid_json_obj_sess(&line, b->args_json);
            if (b->thought_sig && b->thought_sig[0]) {
                sb_puts(&line, ",\"thoughtSignature\":");
                json_write_escaped(&line, b->thought_sig);
            }
        } else if (b->type == PI_BLOCK_TOOL_RESULT) {
            sb_puts(&line, "\"type\":\"text\",\"text\":");
            json_write_escaped(&line, b->text ? b->text : "");
        } else if (b->type == PI_BLOCK_IMAGE) {
            sb_puts(&line, "\"type\":\"image\",\"mimeType\":");
            json_write_escaped(&line, b->mime_type ? b->mime_type : "image/png");
            sb_puts(&line, ",\"data\":");
            json_write_escaped(&line, b->text ? b->text : "");
        }
        sb_putc(&line, '}');
    }
    sb_printf(&line, "],\"timestamp\":%lld", (long long)ts_ms);
    if (usage) {
        sb_printf(&line, ",\"usage\":{\"input\":%lld,\"output\":%lld,\"cacheRead\":%lld,\"cacheWrite\":%lld,\"cost\":{\"total\":%.6f}}",
            (long long)usage->input_tokens, (long long)usage->output_tokens,
            (long long)usage->cache_read_tokens, (long long)usage->cache_write_tokens,
            usage->cost_usd);
    }
    sb_puts(&line, "}}");

    bool ok = append_jsonl_line(s->path, line.data);
    sb_free(&line);
    free(iso_utc);
    if (ok) {
        free(s->last_entry_id);
        s->last_entry_id = eid;
    } else {
        free(eid);
    }
    return ok;
}

bool pi_session_is_trivial_prompt(const char *title) {
    if (!title) return true;
    char buf[128];
    snprintf(buf, sizeof(buf), "%s", title);
    char *t = pi_trim_inplace(buf);
    size_t l = strlen(t);
    while (l > 0 && (t[l - 1] == '?' || t[l - 1] == '!' || t[l - 1] == '.' || t[l - 1] == ',' || t[l - 1] == ' ')) {
        t[--l] = '\0';
    }
    if (l <= 1) return true;
    static const char *const kTrivial[] = {
        "hi", "hey", "hello", "halo", "hai", "yo", "ping", "test", "tes",
        "cek", "ok", "oke", "okay", "gas", "gass", "yuk", "who are you",
        "what model are you", "yes", "no", "iya", "ya", "lanjut", "continue",
        "siap", "mantap", "nice", "thanks", "thx", "makasih", "sip", NULL
    };
    for (int i = 0; kTrivial[i]; i++) {
        if (pi_strcasecmp(t, kTrivial[i]) == 0) return true;
    }
    return false;
}

static bool write_session_info_line(PiSession *s, bool is_auto) {
    if (!s->persistent || !s->path) return true;
    char *eid = pi_rand_id();
    char *iso_utc = pi_iso_timestamp_utc();
    StrBuf line;
    sb_init(&line);
    sb_puts(&line, "{\"type\":\"session_info\",\"id\":");
    json_write_escaped(&line, eid);
    sb_puts(&line, ",\"parentId\":");
    if (s->last_entry_id) json_write_escaped(&line, s->last_entry_id);
    else sb_puts(&line, "null");
    sb_puts(&line, ",\"timestamp\":");
    json_write_escaped(&line, iso_utc);
    sb_puts(&line, ",\"name\":");
    json_write_escaped(&line, s->name ? s->name : "");
    if (is_auto) sb_puts(&line, ",\"auto\":true");
    sb_putc(&line, '}');
    bool ok = append_jsonl_line(s->path, line.data);
    sb_free(&line);
    free(iso_utc);
    free(s->last_entry_id);
    s->last_entry_id = eid;
    return ok;
}

bool pi_session_set_name(PiSession *s, const char *name) {
    if (!s) return false;
    if (s->name != name) {
        char *copy = (name && name[0]) ? pi_strdup(name) : NULL;
        free(s->name);
        s->name = copy;
    }
    s->name_is_manual = (s->name != NULL);
    return write_session_info_line(s, false);
}

bool pi_session_set_auto_name(PiSession *s, const char *name) {
    if (!s || !name || !name[0]) return false;
    if (s->name_is_manual) return true;
    if (s->name && strcmp(s->name, name) == 0) return true;
    char *copy = pi_strdup(name);
    free(s->name);
    s->name = copy;
    s->name_is_manual = false;
    return write_session_info_line(s, true);
}

bool pi_session_rewind(PiSession *s, size_t keep_msg_count) {
    if (!s) return false;
    if (keep_msg_count > s->msg_count) keep_msg_count = s->msg_count;
    for (size_t i = keep_msg_count; i < s->msg_count; i++) {
        pi_msg_free(&s->messages[i]);
    }
    s->msg_count = keep_msg_count;
    if (!s->persistent || !s->path) return true;
    char *eid = pi_rand_id();
    char *iso_utc = pi_iso_timestamp_utc();
    StrBuf line;
    sb_init(&line);
    sb_puts(&line, "{\"type\":\"branch\",\"id\":");
    json_write_escaped(&line, eid);
    sb_puts(&line, ",\"parentId\":");
    if (s->last_entry_id) json_write_escaped(&line, s->last_entry_id);
    else sb_puts(&line, "null");
    sb_puts(&line, ",\"timestamp\":");
    json_write_escaped(&line, iso_utc);
    sb_printf(&line, ",\"keep\":%zu}", keep_msg_count);
    bool ok = append_jsonl_line(s->path, line.data);
    sb_free(&line);
    free(iso_utc);
    free(s->last_entry_id);
    s->last_entry_id = eid;
    return ok;
}

bool pi_session_fork(PiSession *s, const char *model_id, char *err_buf, size_t err_cap) {
    if (!s) return false;
    char *old_id = s->session_id ? pi_strdup(s->session_id) : NULL;
    free(s->session_id);
    s->session_id = pi_rand_id();
    free(s->last_entry_id);
    s->last_entry_id = NULL;
    if (!s->persistent) {
        free(old_id);
        return true;
    }
    if (!pi_session_create(s, model_id)) {
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "failed to create forked session file");
        free(old_id);
        return false;
    }
    if (s->name && s->name[0]) {
        pi_session_set_name(s, s->name);
    }
    for (size_t i = 0; i < s->msg_count; i++) {
        if (!write_msg_jsonl_line(s, &s->messages[i], NULL)) {
            if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "failed writing forked session messages");
            free(old_id);
            return false;
        }
    }
    (void)old_id;
    free(old_id);
    return true;
}

static bool move_msg_into_session(PiSession *s, PiMessage *src) {
    if (s->msg_count == s->msg_cap) {
        size_t ncap = s->msg_cap ? s->msg_cap * 2 : 16;
        PiMessage *nm = (PiMessage *)realloc(s->messages, ncap * sizeof(PiMessage));
        if (!nm) return false;
        s->messages = nm;
        s->msg_cap = ncap;
    }
    s->messages[s->msg_count++] = *src;
    memset(src, 0, sizeof(*src));
    return true;
}

static PiRole parse_role(const char *r) {
    if (r && strcmp(r, "assistant") == 0) return PI_ROLE_ASSISTANT;
    if (r && (strcmp(r, "tool") == 0 || strcmp(r, "toolResult") == 0)) return PI_ROLE_TOOL;
    return PI_ROLE_USER;
}

static void add_v3_content_blocks(PiMessage *m, JsonVal *content) {
    if (!content) return;
    if (content->type == JSON_STR) {
        pi_msg_add_text(m, content->str_val);
        return;
    }
    size_t cl = json_arr_len(content);
    for (size_t i = 0; i < cl; i++) {
        JsonVal *b = json_arr_get(content, i);
        const char *bt = json_get_str(b, "type", "");
        if (strcmp(bt, "text") == 0) {
            pi_msg_add_text(m, json_get_str(b, "text", ""));
        } else if (strcmp(bt, "thinking") == 0) {
            const char *t = json_get_str(b, "thinking", NULL);
            if (!t) t = json_get_str(b, "text", "");
            pi_msg_add_thinking(m, t);
        } else if (strcmp(bt, "toolCall") == 0 || strcmp(bt, "tool_call") == 0) {
            JsonVal *args_v = json_obj_get(b, "arguments");
            if (!args_v) args_v = json_obj_get(b, "args");
            char *args_str = NULL;
            if (args_v && args_v->type == JSON_STR) {
                args_str = pi_strdup(args_v->str_val);
            } else if (args_v) {
                StrBuf asb;
                sb_init(&asb);
                json_stringify(args_v, &asb);
                args_str = sb_take(&asb);
            }
            pi_msg_add_tool_call(m,
                json_get_str(b, "id", ""),
                json_get_str(b, "name", ""),
                args_str ? args_str : "{}");
            const char *ts = json_get_str(b, "thoughtSignature", NULL);
            if (!ts) ts = json_get_str(b, "thought_sig", NULL);
            if (ts && ts[0] && m->block_count > 0) {
                m->blocks[m->block_count - 1].thought_sig = pi_strdup(ts);
            }
            free(args_str);
        } else if (strcmp(bt, "image") == 0) {
            const char *mime = json_get_str(b, "mimeType", "image/png");
            const char *data = json_get_str(b, "data", "");
            pi_msg_add_image(m, mime, data, "image");
        } else if (strcmp(bt, "toolResult") == 0 || strcmp(bt, "tool_result") == 0) {
            pi_msg_add_tool_result(m,
                json_get_str(b, "id", ""),
                json_get_str(b, "name", ""),
                json_get_str(b, "text", ""),
                json_get_bool(b, "is_error", json_get_bool(b, "isError", false)));
        }
    }
}

static void add_usage_from_obj(PiSession *s, JsonVal *u) {
    if (!u) return;
    s->total_usage.input_tokens += (int64_t)json_get_num(u, "input", 0);
    s->total_usage.output_tokens += (int64_t)json_get_num(u, "output", 0);
    int64_t cr = (int64_t)json_get_num(u, "cacheRead", json_get_num(u, "cache_read", 0));
    int64_t cw = (int64_t)json_get_num(u, "cacheWrite", json_get_num(u, "cache_write", 0));
    s->total_usage.cache_read_tokens += cr;
    s->total_usage.cache_write_tokens += cw;
    JsonVal *cost = json_obj_get(u, "cost");
    if (cost && cost->type == JSON_OBJ) {
        s->total_usage.cost_usd += json_get_num(cost, "total", 0.0);
    } else {
        s->total_usage.cost_usd += json_get_num(u, "cost", 0.0);
    }
}

bool pi_session_load(PiSession *s, const char *path) {
    if (!s || !path) return false;
    size_t len = 0;
    char *raw = pi_read_file(path, &len);
    if (!raw) return false;

    PiSession tmp;
    pi_session_init(&tmp, s->cwd, s->persistent);
    free(tmp.session_id);
    tmp.session_id = s->session_id ? pi_strdup(s->session_id) : NULL;
    free(tmp.name);
    tmp.name = NULL;
    size_t valid_records = 0;

    char *p = raw;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        char *trimmed = pi_trim_inplace(p);
        if (trimmed[0] == '{') {
            char err[128];
            JsonVal *obj = json_parse(trimmed, err, sizeof(err));
            if (obj) {
                const char *type = json_get_str(obj, "type", "");
                const char *id = json_get_str(obj, "id", NULL);
                if (id) {
                    free(tmp.last_entry_id);
                    tmp.last_entry_id = pi_strdup(id);
                }
                if (strcmp(type, "header") == 0 || strcmp(type, "session") == 0) {
                    valid_records++;
                    if (id) {
                        free(tmp.session_id);
                        tmp.session_id = pi_strdup(id);
                    }
                    const char *nm = json_get_str(obj, "name", NULL);
                    if (nm && nm[0]) {
                        free(tmp.name);
                        tmp.name = pi_strdup(nm);
                    }
                } else if (strcmp(type, "session_info") == 0) {
                    valid_records++;
                    const char *nm = json_get_str(obj, "name", NULL);
                    free(tmp.name);
                    tmp.name = (nm && nm[0]) ? pi_strdup(nm) : NULL;
                    tmp.name_is_manual = (tmp.name != NULL) && !json_get_bool(obj, "auto", false);
                } else if (strcmp(type, "custom") == 0) {
                    valid_records++;
                    const char *ct = json_get_str(obj, "customType", "");
                    JsonVal *data = json_obj_get(obj, "data");
                    if (strcmp(ct, "pin") == 0 && data) {
                        const char *pt = json_get_str(data, "text", "");
                        if (pt[0]) (void)pin_add_mem(&tmp, pt);
                    } else if (strcmp(ct, "task_checkpoint") == 0 && data) {
                        checkpoint_clear(&tmp.checkpoint);
                        const char *lc = json_get_str(data, "launch_cwd", "");
                        if (lc[0]) pi_session_checkpoint_set_launch_cwd(&tmp, lc);
                        const char *wt = json_get_str(data, "worktree", "");
                        const char *br = json_get_str(data, "branch", "");
                        const char *hd = json_get_str(data, "active_head", "");
                        if (wt[0] || br[0]) pi_session_checkpoint_set_workspace(&tmp, wt, br[0] ? br : NULL);
                        if (hd[0]) pi_session_checkpoint_set_head(&tmp, hd);
                        const char *bc = json_get_str(data, "last_build_cwd", "");
                        const char *as = json_get_str(data, "artifact_status", "");
                        if (bc[0] || as[0]) pi_session_checkpoint_set_build_cwd(&tmp, bc, as);
                        JsonVal *files = json_obj_get(data, "files");
                        size_t fn = json_arr_len(files);
                        for (size_t k = 0; k < fn && k < 8; k++) {
                            JsonVal *it = json_arr_get(files, k);
                            if (it && it->type == JSON_STR && it->str_val && it->str_val[0]) {
                                pi_session_checkpoint_record_file(&tmp, it->str_val);
                            }
                        }
                        const char *tc = json_get_str(data, "last_test_cmd", "");
                        const char *tcwd = json_get_str(data, "last_test_cwd", "");
                        if (tc[0] || tcwd[0]) {
                            const char *ts = json_get_str(data, "last_test_status", "fail");
                            const char *tsum = json_get_str(data, "last_test_summary", "");
                            const char *tlog = json_get_str(data, "last_test_log", "");
                            const char *tunr = json_get_str(data, "unresolved_failure", "");
                            pi_session_checkpoint_set_test_ex(&tmp, tcwd, tc, strcmp(ts, "pass") == 0, tsum, tlog, tunr);
                            const char *tscope = json_get_str(data, "test_scope", "");
                            const char *trev = json_get_str(data, "test_git_rev", "");
                            int tec = (int)json_get_num(data, "test_exit_code", strcmp(ts, "pass") == 0 ? 0 : 1);
                            bool tstale = json_get_bool(data, "test_stale", false);
                            if (tscope[0] || trev[0] || tstale) {
                                pi_session_checkpoint_set_test_meta(&tmp, tscope, trev, tec, tstale);
                            }
                        }
                        const char *ns = json_get_str(data, "next_step", "");
                        if (ns[0]) pi_session_checkpoint_set_next_step(&tmp, ns);
                        JsonVal *jobs = json_obj_get(data, "bg_jobs");
                        size_t jn = json_arr_len(jobs);
                        for (size_t k = 0; k < jn && k < 16; k++) {
                            JsonVal *jb = json_arr_get(jobs, k);
                            const char *jid = json_get_str(jb, "id", "");
                            if (!jid[0]) continue;
                            pi_session_checkpoint_upsert_job(
                                &tmp, jid,
                                (long)json_get_num(jb, "pid", 0),
                                json_get_str(jb, "cwd", ""),
                                json_get_str(jb, "cmd", ""),
                                json_get_str(jb, "log_path", ""),
                                json_get_str(jb, "git_rev", ""),
                                (int64_t)json_get_num(jb, "started_ms", 0),
                                json_get_bool(jb, "running", false),
                                (int)json_get_num(jb, "exit_code", -1)
                            );
                        }
                    } else if (strcmp(ct, "unpin") == 0 && data) {
                        if (json_get_bool(data, "all", false)) {
                            for (size_t k = 0; k < tmp.pin_count; k++) free(tmp.pins[k]);
                            free(tmp.pins);
                            tmp.pins = NULL;
                            tmp.pin_count = 0;
                        } else {
                            long idx = (long)json_get_num(data, "index", 0);
                            if (idx > 0) (void)pin_remove_mem(&tmp, (size_t)idx);
                        }
                    }
                } else if (strcmp(type, "model_change") == 0 ||
                           strcmp(type, "thinking_level_change") == 0 ||
                           strcmp(type, "label") == 0) {
                    valid_records++;
                } else if (strcmp(type, "branch") == 0) {
                    valid_records++;
                    long keep = (long)json_get_num(obj, "keep", (double)tmp.msg_count);
                    if (keep >= 0 && (size_t)keep <= tmp.msg_count) {
                        for (size_t k = (size_t)keep; k < tmp.msg_count; k++) pi_msg_free(&tmp.messages[k]);
                        tmp.msg_count = (size_t)keep;
                    }
                } else if (strcmp(type, "compaction") == 0) {
                    valid_records++;
                    const char *sum = json_get_str(obj, "summary", "");
                    pi_session_clear_messages(&tmp);
                    PiMessage cm;
                    pi_msg_init(&cm, PI_ROLE_USER);
                    StrBuf sb;
                    sb_init(&sb);
                    sb_printf(&sb, "[Previous conversation summary]\n%s", sum);
                    pi_msg_add_text(&cm, sb.data);
                    sb_free(&sb);
                    if (!move_msg_into_session(&tmp, &cm)) pi_msg_free(&cm);
                    tmp.compactions++;
                } else if (strcmp(type, "message") == 0) {
                    JsonVal *blocks = json_obj_get(obj, "blocks");
                    JsonVal *msg_obj = json_obj_get(obj, "message");
                    if (blocks) {
                        valid_records++;
                        /* pi-c native v1 JSONL */
                        PiMessage m;
                        pi_msg_init(&m, parse_role(json_get_str(obj, "role", "user")));
                        size_t bl = json_arr_len(blocks);
                        for (size_t i = 0; i < bl; i++) {
                            JsonVal *b = json_arr_get(blocks, i);
                            const char *bt = json_get_str(b, "type", "");
                            if (strcmp(bt, "text") == 0) pi_msg_add_text(&m, json_get_str(b, "text", ""));
                            else if (strcmp(bt, "thinking") == 0) pi_msg_add_thinking(&m, json_get_str(b, "text", ""));
                            else if (strcmp(bt, "tool_call") == 0) {
                                pi_msg_add_tool_call(&m,
                                    json_get_str(b, "id", ""), json_get_str(b, "name", ""), json_get_str(b, "args", "{}"));
                                const char *ts = json_get_str(b, "thought_sig", NULL);
                                if (ts && ts[0] && m.block_count > 0) {
                                    m.blocks[m.block_count - 1].thought_sig = pi_strdup(ts);
                                }
                            }
                            else if (strcmp(bt, "tool_result") == 0) pi_msg_add_tool_result(&m,
                                json_get_str(b, "id", ""), json_get_str(b, "name", ""), json_get_str(b, "text", ""),
                                json_get_bool(b, "is_error", false));
                        }
                        if (!move_msg_into_session(&tmp, &m)) pi_msg_free(&m);
                        add_usage_from_obj(&tmp, json_obj_get(obj, "usage"));
                    } else if (msg_obj && msg_obj->type == JSON_OBJ) {
                        valid_records++;
                        /* Upstream Pi v3 JSONL */
                        const char *role_str = json_get_str(msg_obj, "role", "user");
                        PiMessage m;
                        pi_msg_init(&m, parse_role(role_str));
                        JsonVal *content = json_obj_get(msg_obj, "content");
                        if (strcmp(role_str, "toolResult") == 0) {
                            StrBuf txt;
                            sb_init(&txt);
                            if (content && content->type == JSON_STR) {
                                sb_puts(&txt, content->str_val);
                            } else {
                                size_t cl = json_arr_len(content);
                                for (size_t i = 0; i < cl; i++) {
                                    JsonVal *cb = json_arr_get(content, i);
                                    if (strcmp(json_get_str(cb, "type", ""), "text") == 0) {
                                        if (txt.len > 0) sb_putc(&txt, '\n');
                                        sb_puts(&txt, json_get_str(cb, "text", ""));
                                    }
                                }
                            }
                            pi_msg_add_tool_result(&m,
                                json_get_str(msg_obj, "toolCallId", ""),
                                json_get_str(msg_obj, "toolName", ""),
                                txt.data ? txt.data : "",
                                json_get_bool(msg_obj, "isError", false));
                            sb_free(&txt);
                        } else {
                            add_v3_content_blocks(&m, content);
                        }
                        if (!move_msg_into_session(&tmp, &m)) pi_msg_free(&m);
                        add_usage_from_obj(&tmp, json_obj_get(msg_obj, "usage"));
                    }
                }
                json_free(obj);
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    free(raw);

    /* Reject files containing zero valid session records so arbitrary files are never adopted/corrupted. */
    if (valid_records == 0) {
        pi_session_free(&tmp);
        return false;
    }

    pi_session_free(s);
    *s = tmp;
    s->path = pi_strdup(path);
    return true;
}

static int cmp_desc_str(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sb, sa);
}

char *pi_session_make_title(const char *prompt) {
    if (!prompt) return NULL;
    const char *p = prompt;
    char first_attach[96] = {0};
    StrBuf clean;
    sb_init(&clean);

    while (*p) {
        /* Skip whitespace */
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
            if (clean.len > 0 && clean.data[clean.len - 1] != ' ') sb_putc(&clean, ' ');
            p++;
        }
        if (!*p) break;

        /* Skip expanded <file path="...">...</file> blocks */
        if (pi_starts_with(p, "<file path=\"")) {
            const char *end = strstr(p, "</file>");
            if (end) { p = end + 7; continue; }
        }
        /* Skip [attached ...] metadata lines */
        if (pi_starts_with(p, "[attached ")) {
            const char *nl = strchr(p, '\n');
            p = nl ? nl + 1 : p + strlen(p);
            continue;
        }
        /* Skip leading @path / @"path" tokens (keep first basename as fallback) */
        if (clean.len == 0 && *p == '@') {
            const char *s = p + 1;
            const char *start = s;
            const char *end = s;
            if (*s == '"' || *s == '\'') {
                char q = *s++;
                start = s;
                while (*s && *s != q) {
                    if (q == '"' && *s == '\\' && s[1]) s++;
                    s++;
                }
                end = s;
                if (*s == q) s++;
            } else {
                while (*s && *s != ' ' && *s != '\n' && *s != '\t' && *s != '\r') s++;
                end = s;
            }
            if (!first_attach[0] && end > start) {
                char *ref = pi_strndup(start, (size_t)(end - start));
                if (ref) {
                    const char *base = strrchr(ref, '/');
                    base = base ? base + 1 : ref;
                    snprintf(first_attach, sizeof(first_attach), "%s", base);
                    free(ref);
                }
            }
            p = s;
            continue;
        }

        /* Stop collecting once we have plenty of text for a 1-line title */
        if (clean.len >= 96) break;
        sb_putc(&clean, *p++);
    }

    while (clean.len > 0 && clean.data[clean.len - 1] == ' ') {
        clean.data[--clean.len] = '\0';
    }
    if (clean.len == 0) {
        if (first_attach[0]) {
            sb_printf(&clean, "Discuss %s", first_attach);
        } else {
            sb_free(&clean);
            return NULL;
        }
    }

    const size_t kMax = 60;
    if (clean.len > kMax) {
        size_t cut = kMax;
        while (cut > 0 && ((unsigned char)clean.data[cut] & 0xC0) == 0x80) cut--;
        size_t sp = cut;
        while (sp > 20 && clean.data[sp] != ' ') sp--;
        if (clean.data[sp] == ' ') cut = sp;
        clean.len = cut;
        clean.data[cut] = '\0';
        while (clean.len > 0 && clean.data[clean.len - 1] == ' ') clean.data[--clean.len] = '\0';
        sb_puts(&clean, "...");
    }
    return sb_take(&clean);
}

void pi_session_free_meta(PiSessionMeta *m) {
    if (!m) return;
    free(m->path);
    free(m->session_id);
    free(m->name);
    free(m->first_prompt);
    memset(m, 0, sizeof(*m));
}

static char *extract_first_user_text_from_json(JsonVal *obj) {
    if (!obj) return NULL;
    JsonVal *msg_obj = json_obj_get(obj, "message");
    if (msg_obj) {
        const char *role = json_get_str(msg_obj, "role", "");
        if (strcmp(role, "user") != 0) return NULL;
        JsonVal *content = json_obj_get(msg_obj, "content");
        if (content && content->type == JSON_STR && content->str_val) {
            return pi_session_make_title(content->str_val);
        }
        size_t n = json_arr_len(content);
        for (size_t i = 0; i < n; i++) {
            JsonVal *blk = json_arr_get(content, i);
            if (strcmp(json_get_str(blk, "type", ""), "text") == 0) {
                const char *txt = json_get_str(blk, "text", "");
                char *t = pi_session_make_title(txt);
                if (t && t[0]) return t;
                free(t);
            }
        }
        return NULL;
    }
    const char *role = json_get_str(obj, "role", "");
    if (strcmp(role, "user") != 0) return NULL;
    JsonVal *blocks = json_obj_get(obj, "blocks");
    size_t n = json_arr_len(blocks);
    for (size_t i = 0; i < n; i++) {
        JsonVal *blk = json_arr_get(blocks, i);
        if (strcmp(json_get_str(blk, "type", ""), "text") == 0) {
            const char *txt = json_get_str(blk, "text", "");
            char *t = pi_session_make_title(txt);
            if (t && t[0]) return t;
            free(t);
        }
    }
    return NULL;
}

static void record_edited_basename(char files[3][64], size_t *count, const char *path) {
    if (!path || !path[0] || *count >= 3) return;
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    if (!base[0]) return;
    for (size_t i = 0; i < *count; i++) {
        if (strcmp(files[i], base) == 0) return;
    }
    snprintf(files[(*count)++], 64, "%s", base);
}

static void extract_edited_files_from_json(JsonVal *obj, char files[3][64], size_t *count) {
    if (!obj || *count >= 3) return;
    JsonVal *msg_obj = json_obj_get(obj, "message");
    JsonVal *arr = msg_obj ? json_obj_get(msg_obj, "content") : json_obj_get(obj, "blocks");
    if (!msg_obj) {
        if (strcmp(json_get_str(obj, "role", ""), "assistant") != 0) return;
    } else {
        if (strcmp(json_get_str(msg_obj, "role", ""), "assistant") != 0) return;
    }
    size_t n = json_arr_len(arr);
    for (size_t i = 0; i < n && *count < 3; i++) {
        JsonVal *blk = json_arr_get(arr, i);
        const char *bt = json_get_str(blk, "type", "");
        if (strcmp(bt, "toolCall") != 0 && strcmp(bt, "tool_call") != 0) continue;
        const char *nm = json_get_str(blk, "name", "");
        if (strcmp(nm, "write") != 0 && strcmp(nm, "edit") != 0) continue;
        JsonVal *args = json_obj_get(blk, "arguments");
        if (args && args->type == JSON_OBJ) {
            record_edited_basename(files, count, json_get_str(args, "path", NULL));
        } else {
            const char *astr = json_get_str(blk, "args", NULL);
            if (astr && astr[0]) {
                char jerr[64];
                JsonVal *pa = json_parse(astr, jerr, sizeof(jerr));
                if (pa) {
                    record_edited_basename(files, count, json_get_str(pa, "path", NULL));
                    json_free(pa);
                }
            }
        }
    }
}

bool pi_session_read_meta(const char *path, PiSessionMeta *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!path || !path[0]) return false;
    out->path = pi_strdup(path);

    struct stat st;
    if (stat(path, &st) == 0) out->mtime_sec = (int64_t)st.st_mtime;

    FILE *fp = fopen(path, "r");
    if (!fp) return false;

    char *manual_name = NULL;
    char *auto_name = NULL;
    char *best_prompt = NULL;
    char edited_files[3][64];
    size_t edited_count = 0;
    memset(edited_files, 0, sizeof(edited_files));

    char *line = NULL;
    size_t cap = 0;
    ssize_t nread;
    size_t valid = 0;
    while ((nread = getline(&line, &cap, fp)) > 0) {
        (void)nread;
        char *t = pi_trim_inplace(line);
        if (!t[0]) continue;
        char jerr[64];
        JsonVal *obj = json_parse(t, jerr, sizeof(jerr));
        if (!obj) continue;
        valid++;
        const char *type = json_get_str(obj, "type", "");
        if (strcmp(type, "session") == 0 || strcmp(type, "header") == 0) {
            const char *sid = json_get_str(obj, "id", "");
            if (sid[0]) {
                free(out->session_id);
                out->session_id = pi_strdup(sid);
            }
        } else if (strcmp(type, "session_info") == 0) {
            const char *nm = json_get_str(obj, "name", "");
            if (nm[0]) {
                if (json_get_bool(obj, "auto", false)) {
                    free(auto_name);
                    auto_name = pi_strdup(nm);
                } else {
                    free(manual_name);
                    manual_name = pi_strdup(nm);
                }
            }
        } else if (strcmp(type, "message") == 0) {
            out->msg_count++;
            char *ut = extract_first_user_text_from_json(obj);
            if (ut) {
                if (!out->first_prompt) {
                    out->first_prompt = pi_strdup(ut);
                }
                if (!best_prompt && !pi_session_is_trivial_prompt(ut)) {
                    best_prompt = pi_strdup(ut);
                }
                free(ut);
            } else {
                extract_edited_files_from_json(obj, edited_files, &edited_count);
            }
        }
        json_free(obj);
    }
    free(line);
    fclose(fp);

    if (!out->session_id || !out->session_id[0]) {
        const char *base = strrchr(path, '/');
        base = base ? base + 1 : path;
        const char *dash = strrchr(base, '-');
        const char *src = dash ? dash + 1 : base;
        size_t slen = strlen(src);
        if (slen > 6 && strcmp(src + slen - 6, ".jsonl") == 0) slen -= 6;
        free(out->session_id);
        out->session_id = pi_strndup(src, slen);
    }

    if (manual_name && manual_name[0]) {
        out->name = manual_name;
        manual_name = NULL;
    } else if (auto_name && auto_name[0] && !pi_session_is_trivial_prompt(auto_name)) {
        out->name = auto_name;
        auto_name = NULL;
    } else if (best_prompt && best_prompt[0]) {
        if (edited_count > 0) {
            StrBuf sb;
            sb_init(&sb);
            sb_puts(&sb, best_prompt);
            StrBuf files_sb;
            sb_init(&files_sb);
            for (size_t i = 0; i < edited_count; i++) {
                if (!pi_icontains(best_prompt, edited_files[i])) {
                    if (files_sb.len > 0) sb_puts(&files_sb, ", ");
                    sb_puts(&files_sb, edited_files[i]);
                }
            }
            if (files_sb.len > 0 && sb.len + files_sb.len + 3 <= 76) {
                sb_printf(&sb, " [%s]", files_sb.data);
            }
            sb_free(&files_sb);
            out->name = sb_take(&sb);
        } else {
            out->name = best_prompt;
            best_prompt = NULL;
        }
    } else if (out->first_prompt && out->first_prompt[0]) {
        out->name = pi_strdup(out->first_prompt);
    } else {
        out->name = pi_strdup("Untitled session");
    }
    free(manual_name);
    free(auto_name);
    free(best_prompt);
    return valid > 0;
}

char **pi_session_list(const char *cwd, size_t *out_count) {
    if (out_count) *out_count = 0;
    char *dir = session_dir_for_cwd(cwd);
    DIR *d = opendir(dir);
    if (!d) { free(dir); return NULL; }
    char **list = NULL;
    size_t count = 0, cap = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (!pi_ends_with(ent->d_name, ".jsonl")) continue;
        if (count == cap) {
            size_t ncap = cap ? cap * 2 : 16;
            char **nl = (char **)realloc(list, ncap * sizeof(char *));
            if (!nl) break;
            list = nl;
            cap = ncap;
        }
        list[count++] = pi_path_join(dir, ent->d_name);
    }
    closedir(d);
    free(dir);
    if (count > 1) qsort(list, count, sizeof(char *), cmp_desc_str);
    if (out_count) *out_count = count;
    return list;
}

void pi_session_free_list(char **list, size_t count) {
    if (!list) return;
    for (size_t i = 0; i < count; i++) free(list[i]);
    free(list);
}

char *pi_session_find_latest(const char *cwd) {
    size_t count = 0;
    char **list = pi_session_list(cwd, &count);
    char *latest = (count > 0) ? pi_strdup(list[0]) : NULL;
    pi_session_free_list(list, count);
    return latest;
}

char *pi_session_resolve_path(const char *cwd, const char *spec) {
    if (!spec || !spec[0]) return NULL;
    if (pi_file_exists(spec) && !pi_is_dir(spec)) return pi_strdup(spec);
    size_t count = 0;
    char **list = pi_session_list(cwd, &count);
    char *found = NULL;

    /* Pass 1: exact filename, exact stem (without .jsonl), or suffix -<spec>.jsonl */
    StrBuf suf;
    sb_init(&suf);
    sb_printf(&suf, "-%s.jsonl", spec);
    StrBuf stem_target;
    sb_init(&stem_target);
    sb_printf(&stem_target, "%s.jsonl", spec);

    for (size_t i = 0; i < count; i++) {
        const char *base = strrchr(list[i], '/');
        base = base ? base + 1 : list[i];
        if (strcmp(base, spec) == 0 ||
            strcmp(base, stem_target.data) == 0 ||
            pi_ends_with(base, suf.data)) {
            found = pi_strdup(list[i]);
            break;
        }
    }
    sb_free(&suf);
    sb_free(&stem_target);

    /* Pass 2: substring match only for sufficiently specific IDs (>= 4 chars) */
    if (!found && strlen(spec) >= 4) {
        for (size_t i = 0; i < count; i++) {
            const char *base = strrchr(list[i], '/');
            base = base ? base + 1 : list[i];
            if (pi_icontains(base, spec)) {
                found = pi_strdup(list[i]);
                break;
            }
        }
    }
    /* Pass 3: match human-readable session name or first prompt (>= 3 chars) */
    if (!found && strlen(spec) >= 3) {
        for (size_t i = 0; i < count; i++) {
            PiSessionMeta meta;
            if (!pi_session_read_meta(list[i], &meta)) {
                pi_session_free_meta(&meta);
                continue;
            }
            bool match = (meta.name && pi_icontains(meta.name, spec)) ||
                         (meta.first_prompt && pi_icontains(meta.first_prompt, spec));
            pi_session_free_meta(&meta);
            if (match) {
                found = pi_strdup(list[i]);
                break;
            }
        }
    }
    pi_session_free_list(list, count);
    return found;
}

static void html_escape(StrBuf *sb, const char *s) {
    if (!s) return;
    for (; *s; s++) {
        switch (*s) {
            case '&': sb_puts(sb, "&amp;"); break;
            case '<': sb_puts(sb, "&lt;"); break;
            case '>': sb_puts(sb, "&gt;"); break;
            case '"': sb_puts(sb, "&quot;"); break;
            default: sb_putc(sb, *s); break;
        }
    }
}

bool pi_session_export_html(const char *in_jsonl_path, const char *out_html_path, char *err_buf, size_t err_cap) {
    PiSession s;
    pi_session_init(&s, ".", false);
    if (!pi_session_load(&s, in_jsonl_path)) {
        pi_session_free(&s);
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "cannot read session '%s'", in_jsonl_path);
        return false;
    }

    StrBuf h;
    sb_init(&h);
    sb_puts(&h, "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\">");
    sb_puts(&h, "<title>pi-c session transcript</title><style>");
    sb_puts(&h, "body{font-family:ui-monospace,SFMono-Regular,Menlo,monospace;max-width:860px;margin:2rem auto;padding:0 1rem;background:#111;color:#eee;}");
    sb_puts(&h, ".msg{border:1px solid #333;border-radius:8px;padding:12px 16px;margin:12px 0;background:#191919;}");
    sb_puts(&h, ".user{border-left:4px solid #6cf;}.assistant{border-left:4px solid #f87;}.tool{border-left:4px solid #7d7;font-size:0.9em;}");
    sb_puts(&h, ".role{font-size:0.75em;text-transform:uppercase;color:#999;margin-bottom:6px;}");
    sb_puts(&h, "pre{white-space:pre-wrap;margin:6px 0;}");
    sb_puts(&h, ".think{color:#888;font-style:italic;}");
    sb_puts(&h, "</style></head><body><h1>pi-c session</h1>");
    sb_printf(&h, "<p>Messages: %zu &middot; Cost: $%.4f</p>", s.msg_count, s.total_usage.cost_usd);

    for (size_t i = 0; i < s.msg_count; i++) {
        const PiMessage *m = &s.messages[i];
        const char *rn = pi_role_name(m->role);
        sb_printf(&h, "<div class=\"msg %s\"><div class=\"role\">%s</div>", rn, rn);
        for (size_t j = 0; j < m->block_count; j++) {
            const PiContentBlock *b = &m->blocks[j];
            if (b->type == PI_BLOCK_THINKING) {
                sb_puts(&h, "<pre class=\"think\">");
                html_escape(&h, b->text);
                sb_puts(&h, "</pre>");
            } else if (b->type == PI_BLOCK_TEXT) {
                sb_puts(&h, "<pre>");
                html_escape(&h, b->text);
                sb_puts(&h, "</pre>");
            } else if (b->type == PI_BLOCK_TOOL_CALL) {
                sb_puts(&h, "<pre><strong>tool_call: ");
                html_escape(&h, b->name);
                sb_puts(&h, "</strong> ");
                html_escape(&h, b->args_json);
                sb_puts(&h, "</pre>");
            } else if (b->type == PI_BLOCK_TOOL_RESULT) {
                sb_puts(&h, "<pre><strong>tool_result: ");
                html_escape(&h, b->name);
                sb_puts(&h, "</strong>\n");
                html_escape(&h, b->text);
                sb_puts(&h, "</pre>");
            }
        }
        sb_puts(&h, "</div>");
    }
    sb_puts(&h, "</body></html>\n");
    pi_session_free(&s);

    bool ok = pi_write_file(out_html_path, h.data, h.len);
    sb_free(&h);
    if (!ok && err_buf && err_cap > 0) snprintf(err_buf, err_cap, "cannot write '%s'", out_html_path);
    return ok;
}

bool pi_session_export_md(const char *in_jsonl_path, const char *out_md_path, char *err_buf, size_t err_cap) {
    PiSession s;
    pi_session_init(&s, ".", false);
    if (!pi_session_load(&s, in_jsonl_path)) {
        pi_session_free(&s);
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "cannot read session '%s'", in_jsonl_path);
        return false;
    }

    StrBuf m;
    sb_init(&m);
    sb_printf(&m, "# %s\n\n", (s.name && s.name[0]) ? s.name : "pi-c session");
    sb_printf(&m, "- Session ID: `%s`\n- Messages: %zu\n- Cost: `$%.4f`\n\n",
        s.session_id ? s.session_id : "-", s.msg_count, s.total_usage.cost_usd);

    for (size_t i = 0; i < s.msg_count; i++) {
        const PiMessage *msg = &s.messages[i];
        const char *hdr = (msg->role == PI_ROLE_USER) ? "User"
                        : (msg->role == PI_ROLE_ASSISTANT) ? "Assistant" : "Tool";
        sb_printf(&m, "## %s\n\n", hdr);
        for (size_t j = 0; j < msg->block_count; j++) {
            const PiContentBlock *b = &msg->blocks[j];
            if (b->type == PI_BLOCK_THINKING) {
                sb_puts(&m, "<details><summary>Thinking</summary>\n\n");
                sb_puts(&m, b->text ? b->text : "");
                sb_puts(&m, "\n\n</details>\n\n");
            } else if (b->type == PI_BLOCK_TEXT) {
                sb_puts(&m, b->text ? b->text : "");
                sb_puts(&m, "\n\n");
            } else if (b->type == PI_BLOCK_TOOL_CALL) {
                sb_printf(&m, "**tool_call `%s`**\n```json\n%s\n```\n\n",
                    b->name ? b->name : "", b->args_json ? b->args_json : "{}");
            } else if (b->type == PI_BLOCK_TOOL_RESULT) {
                sb_printf(&m, "**tool_result `%s`%s**\n```\n%s\n```\n\n",
                    b->name ? b->name : "", b->is_error ? " (error)" : "", b->text ? b->text : "");
            } else if (b->type == PI_BLOCK_IMAGE) {
                sb_printf(&m, "*[image: %s (%s)]*\n\n", b->name ? b->name : "image", b->mime_type ? b->mime_type : "");
            }
        }
    }
    pi_session_free(&s);

    bool ok = pi_write_file(out_md_path, m.data, m.len);
    sb_free(&m);
    if (!ok && err_buf && err_cap > 0) snprintf(err_buf, err_cap, "cannot write '%s'", out_md_path);
    return ok;
}
