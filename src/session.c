#include "session.h"
#include "json.h"
#include "settings.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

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

void pi_session_free(PiSession *s) {
    if (!s) return;
    pi_session_clear_messages(s);
    free(s->path);
    free(s->session_id);
    free(s->name);
    free(s->cwd);
    free(s->last_entry_id);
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

bool pi_session_create(PiSession *s, const char *model_id) {
    if (!s->persistent) return true;
    char *dir = session_dir_for_cwd(s->cwd);
    if (!pi_mkdir_p(dir)) {
        free(dir);
        return false;
    }
    char *ts = pi_iso_timestamp();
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
    sb_puts(&line, "{\"type\":\"header\",\"version\":1,\"id\":");
    json_write_escaped(&line, s->session_id);
    sb_puts(&line, ",\"cwd\":");
    json_write_escaped(&line, s->cwd);
    sb_puts(&line, ",\"model\":");
    json_write_escaped(&line, model_id ? model_id : "");
    sb_printf(&line, ",\"created_ms\":%lld}", (long long)pi_now_ms());
    bool ok = append_jsonl_line(s->path, line.data);
    sb_free(&line);
    return ok;
}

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

    char *eid = pi_rand_id();
    StrBuf line;
    sb_init(&line);
    sb_puts(&line, "{\"type\":\"message\",\"id\":");
    json_write_escaped(&line, eid);
    sb_puts(&line, ",\"parent_id\":");
    if (s->last_entry_id) json_write_escaped(&line, s->last_entry_id);
    else sb_puts(&line, "null");
    sb_puts(&line, ",\"role\":");
    json_write_escaped(&line, pi_role_name(msg->role));
    sb_puts(&line, ",\"blocks\":[");
    for (size_t i = 0; i < msg->block_count; i++) {
        if (i > 0) sb_putc(&line, ',');
        const PiContentBlock *b = &msg->blocks[i];
        sb_putc(&line, '{');
        if (b->type == PI_BLOCK_TEXT) {
            sb_puts(&line, "\"type\":\"text\",\"text\":");
            json_write_escaped(&line, b->text);
        } else if (b->type == PI_BLOCK_THINKING) {
            sb_puts(&line, "\"type\":\"thinking\",\"text\":");
            json_write_escaped(&line, b->text);
        } else if (b->type == PI_BLOCK_TOOL_CALL) {
            sb_puts(&line, "\"type\":\"tool_call\",\"id\":");
            json_write_escaped(&line, b->id);
            sb_puts(&line, ",\"name\":");
            json_write_escaped(&line, b->name);
            sb_puts(&line, ",\"args\":");
            json_write_escaped(&line, b->args_json ? b->args_json : "{}");
            if (b->thought_sig && b->thought_sig[0]) {
                sb_puts(&line, ",\"thought_sig\":");
                json_write_escaped(&line, b->thought_sig);
            }
        } else if (b->type == PI_BLOCK_TOOL_RESULT) {
            sb_puts(&line, "\"type\":\"tool_result\",\"id\":");
            json_write_escaped(&line, b->id);
            sb_puts(&line, ",\"name\":");
            json_write_escaped(&line, b->name);
            sb_puts(&line, ",\"text\":");
            json_write_escaped(&line, b->text);
            if (b->is_error) sb_puts(&line, ",\"is_error\":true");
        } else if (b->type == PI_BLOCK_IMAGE) {
            sb_puts(&line, "\"type\":\"image\",\"mime\":");
            json_write_escaped(&line, b->mime_type ? b->mime_type : "image/png");
            sb_puts(&line, ",\"name\":");
            json_write_escaped(&line, b->name ? b->name : "");
        }
        sb_putc(&line, '}');
    }
    sb_putc(&line, ']');
    if (usage) {
        sb_printf(&line, ",\"usage\":{\"input\":%d,\"output\":%d,\"cost\":%.6f}",
            usage->input_tokens, usage->output_tokens, usage->cost_usd);
    }
    sb_putc(&line, '}');

    bool ok = append_jsonl_line(s->path, line.data);
    sb_free(&line);
    free(s->last_entry_id);
    s->last_entry_id = eid;
    return ok;
}

bool pi_session_append_compaction(PiSession *s, const char *summary, size_t dropped_count) {
    s->compactions++;
    if (!s->persistent || !s->path) return true;
    char *eid = pi_rand_id();
    StrBuf line;
    sb_init(&line);
    sb_puts(&line, "{\"type\":\"compaction\",\"id\":");
    json_write_escaped(&line, eid);
    sb_puts(&line, ",\"parent_id\":");
    if (s->last_entry_id) json_write_escaped(&line, s->last_entry_id);
    else sb_puts(&line, "null");
    sb_printf(&line, ",\"dropped\":%zu,\"summary\":", dropped_count);
    json_write_escaped(&line, summary ? summary : "");
    sb_putc(&line, '}');
    bool ok = append_jsonl_line(s->path, line.data);
    sb_free(&line);
    free(s->last_entry_id);
    s->last_entry_id = eid;
    return ok;
}

static bool write_msg_jsonl_line(PiSession *s, const PiMessage *msg, const PiUsage *usage) {
    char *eid = pi_rand_id();
    StrBuf line;
    sb_init(&line);
    sb_puts(&line, "{\"type\":\"message\",\"id\":");
    json_write_escaped(&line, eid);
    sb_puts(&line, ",\"parent_id\":");
    if (s->last_entry_id) json_write_escaped(&line, s->last_entry_id);
    else sb_puts(&line, "null");
    sb_puts(&line, ",\"role\":");
    json_write_escaped(&line, pi_role_name(msg->role));
    sb_puts(&line, ",\"blocks\":[");
    for (size_t i = 0; i < msg->block_count; i++) {
        if (i > 0) sb_putc(&line, ',');
        const PiContentBlock *b = &msg->blocks[i];
        sb_putc(&line, '{');
        if (b->type == PI_BLOCK_TEXT) {
            sb_puts(&line, "\"type\":\"text\",\"text\":");
            json_write_escaped(&line, b->text);
        } else if (b->type == PI_BLOCK_THINKING) {
            sb_puts(&line, "\"type\":\"thinking\",\"text\":");
            json_write_escaped(&line, b->text);
        } else if (b->type == PI_BLOCK_TOOL_CALL) {
            sb_puts(&line, "\"type\":\"tool_call\",\"id\":");
            json_write_escaped(&line, b->id);
            sb_puts(&line, ",\"name\":");
            json_write_escaped(&line, b->name);
            sb_puts(&line, ",\"args\":");
            json_write_escaped(&line, b->args_json ? b->args_json : "{}");
            if (b->thought_sig && b->thought_sig[0]) {
                sb_puts(&line, ",\"thought_sig\":");
                json_write_escaped(&line, b->thought_sig);
            }
        } else if (b->type == PI_BLOCK_TOOL_RESULT) {
            sb_puts(&line, "\"type\":\"tool_result\",\"id\":");
            json_write_escaped(&line, b->id);
            sb_puts(&line, ",\"name\":");
            json_write_escaped(&line, b->name);
            sb_puts(&line, ",\"text\":");
            json_write_escaped(&line, b->text);
            if (b->is_error) sb_puts(&line, ",\"is_error\":true");
        } else if (b->type == PI_BLOCK_IMAGE) {
            sb_puts(&line, "\"type\":\"image\",\"mime\":");
            json_write_escaped(&line, b->mime_type ? b->mime_type : "image/png");
            sb_puts(&line, ",\"name\":");
            json_write_escaped(&line, b->name ? b->name : "");
        }
        sb_putc(&line, '}');
    }
    sb_putc(&line, ']');
    if (usage) {
        sb_printf(&line, ",\"usage\":{\"input\":%d,\"output\":%d,\"cost\":%.6f}",
            usage->input_tokens, usage->output_tokens, usage->cost_usd);
    }
    sb_putc(&line, '}');

    bool ok = append_jsonl_line(s->path, line.data);
    sb_free(&line);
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
    if (!s->persistent || !s->path) return true;
    char *eid = pi_rand_id();
    StrBuf line;
    sb_init(&line);
    sb_puts(&line, "{\"type\":\"session_info\",\"id\":");
    json_write_escaped(&line, eid);
    sb_puts(&line, ",\"parent_id\":");
    if (s->last_entry_id) json_write_escaped(&line, s->last_entry_id);
    else sb_puts(&line, "null");
    sb_puts(&line, ",\"name\":");
    json_write_escaped(&line, s->name ? s->name : "");
    sb_putc(&line, '}');
    bool ok = append_jsonl_line(s->path, line.data);
    sb_free(&line);
    free(s->last_entry_id);
    s->last_entry_id = eid;
    return ok;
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
    StrBuf line;
    sb_init(&line);
    sb_puts(&line, "{\"type\":\"branch\",\"id\":");
    json_write_escaped(&line, eid);
    sb_puts(&line, ",\"parent_id\":");
    if (s->last_entry_id) json_write_escaped(&line, s->last_entry_id);
    else sb_puts(&line, "null");
    sb_printf(&line, ",\"keep\":%zu}", keep_msg_count);
    bool ok = append_jsonl_line(s->path, line.data);
    sb_free(&line);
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
            free(args_str);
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
    s->total_usage.input_tokens += (int)json_get_num(u, "input", 0);
    s->total_usage.output_tokens += (int)json_get_num(u, "output", 0);
    JsonVal *cost = json_obj_get(u, "cost");
    if (cost && cost->type == JSON_OBJ) {
        s->total_usage.cost_usd += json_get_num(cost, "total", 0.0);
    } else {
        s->total_usage.cost_usd += json_get_num(u, "cost", 0.0);
    }
}

bool pi_session_load(PiSession *s, const char *path) {
    size_t len = 0;
    char *raw = pi_read_file(path, &len);
    if (!raw) return false;

    pi_session_clear_messages(s);
    free(s->path);
    s->path = pi_strdup(path);
    memset(&s->total_usage, 0, sizeof(s->total_usage));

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
                    free(s->last_entry_id);
                    s->last_entry_id = pi_strdup(id);
                }
                if (strcmp(type, "header") == 0 || strcmp(type, "session") == 0) {
                    if (id) {
                        free(s->session_id);
                        s->session_id = pi_strdup(id);
                    }
                    const char *nm = json_get_str(obj, "name", NULL);
                    if (nm && nm[0]) {
                        free(s->name);
                        s->name = pi_strdup(nm);
                    }
                } else if (strcmp(type, "session_info") == 0) {
                    const char *nm = json_get_str(obj, "name", NULL);
                    free(s->name);
                    s->name = (nm && nm[0]) ? pi_strdup(nm) : NULL;
                } else if (strcmp(type, "branch") == 0) {
                    long keep = (long)json_get_num(obj, "keep", (double)s->msg_count);
                    if (keep >= 0 && (size_t)keep <= s->msg_count) {
                        for (size_t k = (size_t)keep; k < s->msg_count; k++) pi_msg_free(&s->messages[k]);
                        s->msg_count = (size_t)keep;
                    }
                } else if (strcmp(type, "compaction") == 0) {
                    const char *sum = json_get_str(obj, "summary", "");
                    pi_session_clear_messages(s);
                    PiMessage cm;
                    pi_msg_init(&cm, PI_ROLE_USER);
                    StrBuf sb;
                    sb_init(&sb);
                    sb_printf(&sb, "[Previous conversation summary]\n%s", sum);
                    pi_msg_add_text(&cm, sb.data);
                    sb_free(&sb);
                    if (!move_msg_into_session(s, &cm)) pi_msg_free(&cm);
                    s->compactions++;
                } else if (strcmp(type, "message") == 0) {
                    JsonVal *blocks = json_obj_get(obj, "blocks");
                    JsonVal *msg_obj = json_obj_get(obj, "message");
                    if (blocks) {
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
                        if (!move_msg_into_session(s, &m)) pi_msg_free(&m);
                        add_usage_from_obj(s, json_obj_get(obj, "usage"));
                    } else if (msg_obj && msg_obj->type == JSON_OBJ) {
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
                        if (!move_msg_into_session(s, &m)) pi_msg_free(&m);
                        add_usage_from_obj(s, json_obj_get(msg_obj, "usage"));
                    }
                }
                json_free(obj);
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    free(raw);
    return true;
}

static int cmp_desc_str(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sb, sa);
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
