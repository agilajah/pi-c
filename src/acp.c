#include "acp.h"
#include "pi_version.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define ACP_STDERR_CAP 4096
#define ACP_HANDSHAKE_TIMEOUT_MS 20000
#define ACP_MODEL_TIMEOUT_MS 8000
#define ACP_WRITE_TIMEOUT_MS 15000
#define ACP_CANCEL_WAIT_MS 1500
#define ACP_DEFAULT_IDLE_TIMEOUT_MS 300000
#define ACP_DEFAULT_MAX_TIMEOUT_MS 1800000

static int64_t acp_env_timeout_ms(const char *name, int64_t fallback) {
    const char *v = getenv(name);
    if (!v || !v[0]) return fallback;
    char *ep = NULL;
    long ms = strtol(v, &ep, 10);
    if (ep == v || ms <= 0) return fallback;
    return (int64_t)ms;
}

void pi_acp_init(PiAcpClient *c) {
    if (!c) return;
    memset(c, 0, sizeof(*c));
    c->pid = -1;
    c->stdin_fd = -1;
    c->stdout_fd = -1;
    c->stderr_fd = -1;
    c->next_id = 1;
    sb_init(&c->rx_buf);
    sb_init(&c->stderr_tail);
}

void pi_acp_close(PiAcpClient *c) {
    if (!c) return;
    if (c->stdin_fd >= 0) { close(c->stdin_fd); c->stdin_fd = -1; }
    if (c->stdout_fd >= 0) { close(c->stdout_fd); c->stdout_fd = -1; }
    if (c->stderr_fd >= 0) { close(c->stderr_fd); c->stderr_fd = -1; }
    if (c->pid > 0) {
        int st = 0;
        if (waitpid(c->pid, &st, WNOHANG) == 0) {
            kill(c->pid, SIGTERM);
            for (int i = 0; i < 15; i++) {
                if (waitpid(c->pid, &st, WNOHANG) != 0) break;
                struct pollfd p = { .fd = -1, .events = 0, .revents = 0 };
                (void)poll(&p, 0, 20);
            }
            if (waitpid(c->pid, &st, WNOHANG) == 0) {
                kill(c->pid, SIGKILL);
                waitpid(c->pid, &st, 0);
            }
        }
        c->pid = -1;
    }
    free(c->provider); c->provider = NULL;
    free(c->cwd); c->cwd = NULL;
    free(c->mode_name); c->mode_name = NULL;
    c->auto_approve = false;
    free(c->session_id); c->session_id = NULL;
    free(c->active_model); c->active_model = NULL;
    free(c->agent_name); c->agent_name = NULL;
    free(c->agent_version); c->agent_version = NULL;
    sb_free(&c->rx_buf);
    sb_free(&c->stderr_tail);
    sb_init(&c->rx_buf);
    sb_init(&c->stderr_tail);
    c->connected = false;
    c->session_ready = false;
    c->next_id = 1;
}

bool pi_acp_is_provider(const char *provider) {
    if (!provider) return false;
    return strcmp(provider, "agy-acp") == 0 || strcmp(provider, "gemini-acp") == 0;
}

static bool is_exec_file(const char *path) {
    if (!path || !path[0]) return false;
    struct stat st;
    if (stat(path, &st) != 0) return false;
    if (S_ISDIR(st.st_mode)) return false;
    return access(path, X_OK) == 0;
}

static bool find_in_path(const char *name, char *out, size_t cap) {
    if (!name || !name[0]) return false;
    if (strchr(name, '/')) {
        if (is_exec_file(name)) {
            if (out && cap > 0) snprintf(out, cap, "%s", name);
            return true;
        }
        return false;
    }
    const char *path_env = getenv("PATH");
    if (!path_env || !path_env[0]) return false;
    const char *p = path_env;
    while (*p) {
        const char *colon = strchr(p, ':');
        size_t len = colon ? (size_t)(colon - p) : strlen(p);
        char cand[1024];
        if (len == 0) {
            snprintf(cand, sizeof(cand), "./%s", name);
        } else {
            snprintf(cand, sizeof(cand), "%.*s/%s", (int)len, p, name);
        }
        if (is_exec_file(cand)) {
            if (out && cap > 0) snprintf(out, cap, "%s", cand);
            return true;
        }
        if (!colon) break;
        p = colon + 1;
    }
    return false;
}

bool pi_acp_cli_available(const char *provider, char *resolved_path, size_t cap) {
    if (resolved_path && cap > 0) resolved_path[0] = '\0';
    if (!provider) return false;

    const char *env_name = NULL;
    const char *bin_name = NULL;
    if (strcmp(provider, "agy-acp") == 0) {
        env_name = "PI_AGY_ACP_BIN";
        bin_name = "agy";
    } else if (strcmp(provider, "gemini-acp") == 0) {
        env_name = "PI_GEMINI_ACP_BIN";
        bin_name = "gemini";
    } else {
        return false;
    }

    const char *override = getenv(env_name);
    if (override && override[0]) {
        if (find_in_path(override, resolved_path, cap)) return true;
        return false;
    }
    return find_in_path(bin_name, resolved_path, cap);
}

static void append_stderr_tail(PiAcpClient *c, const char *data, size_t n) {
    if (!c || !data || n == 0) return;
    sb_putn(&c->stderr_tail, data, n);
    if (c->stderr_tail.len > ACP_STDERR_CAP) {
        size_t drop = c->stderr_tail.len - ACP_STDERR_CAP;
        memmove(c->stderr_tail.data, c->stderr_tail.data + drop, ACP_STDERR_CAP);
        c->stderr_tail.len = ACP_STDERR_CAP;
        c->stderr_tail.data[ACP_STDERR_CAP] = '\0';
    }
}

static void drain_stderr_nonblock(PiAcpClient *c) {
    if (!c || c->stderr_fd < 0) return;
    char buf[2048];
    for (;;) {
        ssize_t n = read(c->stderr_fd, buf, sizeof(buf));
        if (n > 0) {
            append_stderr_tail(c, buf, (size_t)n);
        } else if (n == 0) {
            close(c->stderr_fd);
            c->stderr_fd = -1;
            break;
        } else {
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                close(c->stderr_fd);
                c->stderr_fd = -1;
            }
            break;
        }
    }
}

static bool write_all_nonblock(int fd, const char *data, size_t len, int64_t deadline, volatile sig_atomic_t *abort_flag) {
    size_t sent = 0;
    while (sent < len) {
        if (abort_flag && *abort_flag) return false;
        ssize_t n = write(fd, data + sent, len - sent);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            int64_t now = pi_now_ms();
            if (now >= deadline) return false;
            int wait_ms = (int)(deadline - now);
            if (wait_ms > 50) wait_ms = 50;
            struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
            int pr = poll(&pfd, 1, wait_ms);
            pi_fire_poll_tick();
            if (pr < 0 && errno != EINTR) return false;
            if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return false;
            continue;
        }
        return false;
    }
    return true;
}

static bool write_json_line(int fd, const char *line, size_t len, int timeout_ms, volatile sig_atomic_t *abort_flag) {
    if (fd < 0) return false;
    int64_t deadline = pi_now_ms() + (timeout_ms > 0 ? timeout_ms : ACP_WRITE_TIMEOUT_MS);
    if (len > 0 && !write_all_nonblock(fd, line, len, deadline, abort_flag)) return false;
    return write_all_nonblock(fd, "\n", 1, deadline, abort_flag);
}

static void write_id_field(StrBuf *sb, const JsonVal *idv) {
    if (!idv) {
        sb_puts(sb, "null");
        return;
    }
    if (idv->type == JSON_NUM) {
        sb_printf(sb, "%lld", (long long)idv->num_val);
    } else if (idv->type == JSON_STR && idv->str_val) {
        json_write_escaped(sb, idv->str_val);
    } else {
        sb_puts(sb, "null");
    }
}

static bool read_next_line(PiAcpClient *c, int timeout_ms, StrBuf *line_out, bool *eof_out) {
    if (eof_out) *eof_out = false;
    if (!c || !line_out) return false;
    sb_reset(line_out);

    int64_t deadline = pi_now_ms() + timeout_ms;
    char buf[4096];

    for (;;) {
        char *nl = c->rx_buf.data ? memchr(c->rx_buf.data, '\n', c->rx_buf.len) : NULL;
        if (nl) {
            size_t linelen = (size_t)(nl - c->rx_buf.data);
            size_t trimmed = linelen;
            while (trimmed > 0 && c->rx_buf.data[trimmed - 1] == '\r') trimmed--;
            sb_putn(line_out, c->rx_buf.data, trimmed);
            size_t remain = c->rx_buf.len - (linelen + 1);
            if (remain > 0) {
                memmove(c->rx_buf.data, nl + 1, remain);
            }
            c->rx_buf.len = remain;
            if (c->rx_buf.data) c->rx_buf.data[remain] = '\0';
            return true;
        }

        int64_t now = pi_now_ms();
        if (now >= deadline) return false;
        int wait_ms = (int)(deadline - now);
        if (wait_ms > 100) wait_ms = 100;

        struct pollfd pfds[2];
        int nfds = 0;
        int out_idx = -1, err_idx = -1;
        if (c->stdout_fd >= 0) {
            out_idx = nfds;
            pfds[nfds].fd = c->stdout_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        } else {
            if (eof_out) *eof_out = true;
            return false;
        }
        if (c->stderr_fd >= 0) {
            err_idx = nfds;
            pfds[nfds].fd = c->stderr_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        int pr = poll(pfds, (nfds_t)nfds, wait_ms);
        pi_fire_poll_tick();
        if (pr < 0) {
            if (errno == EINTR) continue;
            if (eof_out) *eof_out = true;
            return false;
        }
        if (err_idx >= 0 && (pfds[err_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            drain_stderr_nonblock(c);
        }
        if (out_idx >= 0 && (pfds[out_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            bool got_eof = false;
            for (;;) {
                ssize_t n = read(c->stdout_fd, buf, sizeof(buf));
                if (n > 0) {
                    sb_putn(&c->rx_buf, buf, (size_t)n);
                } else if (n == 0) {
                    got_eof = true;
                    break;
                } else {
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    got_eof = true;
                    break;
                }
            }
            if (got_eof) {
                close(c->stdout_fd);
                c->stdout_fd = -1;
                if (c->rx_buf.len > 0) {
                    /* Yield trailing line without newline before EOF */
                    size_t trimmed = c->rx_buf.len;
                    while (trimmed > 0 && c->rx_buf.data[trimmed - 1] == '\r') trimmed--;
                    sb_putn(line_out, c->rx_buf.data, trimmed);
                    sb_reset(&c->rx_buf);
                    return true;
                }
                if (eof_out) *eof_out = true;
                return false;
            }
        }
    }
}

static bool is_mutating_acp_kind(const char *kind) {
    if (!kind) return false;
    return strcmp(kind, "edit") == 0 ||
           strcmp(kind, "delete") == 0 ||
           strcmp(kind, "execute") == 0;
}

char *pi_acp_pick_permission_option(const JsonVal *options_arr, bool allow) {
    size_t n = json_arr_len(options_arr);
    if (n == 0) return NULL;

    const char *best_id = NULL;
    if (allow) {
        for (size_t i = 0; i < n; i++) {
            const JsonVal *opt = json_arr_get(options_arr, i);
            const char *kind = json_get_str(opt, "kind", "");
            const char *oid = json_get_str(opt, "optionId", NULL);
            if (!oid || !oid[0]) continue;
            if (strcmp(kind, "allow_once") == 0 || strcmp(oid, "proceed_once") == 0 || strcmp(oid, "allow_once") == 0) {
                return pi_strdup(oid);
            }
        }
        for (size_t i = 0; i < n; i++) {
            const JsonVal *opt = json_arr_get(options_arr, i);
            const char *kind = json_get_str(opt, "kind", "");
            const char *oid = json_get_str(opt, "optionId", NULL);
            if (!oid || !oid[0]) continue;
            if (strcmp(kind, "allow_always") == 0 || strcmp(oid, "allow_always") == 0) {
                return pi_strdup(oid);
            }
        }
        for (size_t i = 0; i < n; i++) {
            const JsonVal *opt = json_arr_get(options_arr, i);
            const char *kind = json_get_str(opt, "kind", "");
            const char *oid = json_get_str(opt, "optionId", NULL);
            if (!oid || !oid[0]) continue;
            if (strstr(kind, "reject") == NULL && strcmp(oid, "cancel") != 0) {
                best_id = oid;
                break;
            }
        }
        return best_id ? pi_strdup(best_id) : NULL;
    } else {
        for (size_t i = 0; i < n; i++) {
            const JsonVal *opt = json_arr_get(options_arr, i);
            const char *kind = json_get_str(opt, "kind", "");
            const char *oid = json_get_str(opt, "optionId", NULL);
            if (!oid || !oid[0]) continue;
            if (strcmp(kind, "reject_once") == 0 || strcmp(oid, "reject_once") == 0 || strcmp(oid, "cancel") == 0) {
                return pi_strdup(oid);
            }
        }
        for (size_t i = 0; i < n; i++) {
            const JsonVal *opt = json_arr_get(options_arr, i);
            const char *kind = json_get_str(opt, "kind", "");
            const char *oid = json_get_str(opt, "optionId", NULL);
            if (!oid || !oid[0]) continue;
            if (strcmp(kind, "reject_always") == 0 || strcmp(oid, "reject_always") == 0) {
                return pi_strdup(oid);
            }
        }
        return NULL;
    }
}

static void extract_tool_content_text(const JsonVal *content, StrBuf *out) {
    if (!content || !out) return;
    if (content->type == JSON_STR && content->str_val) {
        sb_puts(out, content->str_val);
        return;
    }
    if (content->type == JSON_OBJ) {
        const char *txt = json_get_str(content, "text", NULL);
        if (txt && txt[0]) {
            sb_puts(out, txt);
            return;
        }
        const JsonVal *inner = json_obj_get(content, "content");
        if (inner) extract_tool_content_text(inner, out);
        return;
    }
    if (content->type == JSON_ARR) {
        size_t n = json_arr_len(content);
        for (size_t i = 0; i < n; i++) {
            const JsonVal *item = json_arr_get(content, i);
            if (out->len > 0) sb_putc(out, '\n');
            extract_tool_content_text(item, out);
        }
    }
}

static void serialize_json_summary(const JsonVal *v, StrBuf *out) {
    if (!v || !out) { sb_puts(out, "{}"); return; }
    if (v->type == JSON_STR && v->str_val) {
        sb_puts(out, v->str_val);
        return;
    }
    if (v->type == JSON_OBJ) {
        sb_putc(out, '{');
        for (size_t i = 0; i < v->obj_len; i++) {
            if (i > 0) sb_putc(out, ',');
            json_write_escaped(out, v->obj_pairs[i].key);
            sb_putc(out, ':');
            const JsonVal *fv = v->obj_pairs[i].val;
            if (!fv || fv->type == JSON_NULL) sb_puts(out, "null");
            else if (fv->type == JSON_BOOL) sb_puts(out, fv->bool_val ? "true" : "false");
            else if (fv->type == JSON_NUM) sb_printf(out, "%g", fv->num_val);
            else if (fv->type == JSON_STR) json_write_escaped(out, fv->str_val ? fv->str_val : "");
            else sb_puts(out, "\"...\"");
        }
        sb_putc(out, '}');
        return;
    }
    sb_puts(out, "{}");
}

void pi_acp_dispatch_update(const JsonVal *update_obj, const PiAcpCallbacks *cbs, StrBuf *text_acc) {
    if (!update_obj || update_obj->type != JSON_OBJ) return;
    const char *kind = json_get_str(update_obj, "sessionUpdate", NULL);
    if (!kind || !kind[0]) kind = json_get_str(update_obj, "type", NULL);
    if (!kind) return;

    if (strcmp(kind, "agent_message_chunk") == 0) {
        const JsonVal *content = json_obj_get(update_obj, "content");
        const char *txt = content ? json_get_str(content, "text", NULL) : NULL;
        if (!txt) txt = json_get_str(update_obj, "text", NULL);
        if (txt && txt[0]) {
            if (text_acc) sb_puts(text_acc, txt);
            if (cbs && cbs->on_text_delta) cbs->on_text_delta(txt, cbs->userdata);
        }
        return;
    }

    if (strcmp(kind, "agent_thought_chunk") == 0) {
        const JsonVal *content = json_obj_get(update_obj, "content");
        const char *txt = content ? json_get_str(content, "text", NULL) : NULL;
        if (!txt) txt = json_get_str(update_obj, "text", NULL);
        if (txt && txt[0] && cbs && cbs->on_thinking_delta) {
            cbs->on_thinking_delta(txt, cbs->userdata);
        }
        return;
    }

    if (strcmp(kind, "tool_call") == 0) {
        const char *id = json_get_str(update_obj, "toolCallId", "");
        const char *title = json_get_str(update_obj, "title", NULL);
        const char *tkind = json_get_str(update_obj, "kind", "tool");
        if (!title || !title[0]) title = json_get_str(update_obj, "name", tkind);
        const char *status = json_get_str(update_obj, "status", "in_progress");

        StrBuf args; sb_init(&args);
        const JsonVal *raw_in = json_obj_get(update_obj, "rawInput");
        if (raw_in) serialize_json_summary(raw_in, &args);
        else {
            sb_puts(&args, "{\"kind\":");
            json_write_escaped(&args, tkind ? tkind : "tool");
            sb_putc(&args, '}');
        }
        if (cbs && cbs->on_tool_start) {
            cbs->on_tool_start(id, title, args.data, cbs->userdata);
        }
        sb_free(&args);

        if (strcmp(status, "completed") == 0 || strcmp(status, "failed") == 0) {
            StrBuf res; sb_init(&res);
            extract_tool_content_text(json_obj_get(update_obj, "content"), &res);
            if (cbs && cbs->on_tool_end) {
                cbs->on_tool_end(id, title, res.len > 0 ? res.data : status, strcmp(status, "failed") == 0, 0, cbs->userdata);
            }
            sb_free(&res);
        }
        return;
    }

    if (strcmp(kind, "tool_call_update") == 0) {
        const char *id = json_get_str(update_obj, "toolCallId", "");
        const char *title = json_get_str(update_obj, "title", NULL);
        if (!title || !title[0]) title = json_get_str(update_obj, "kind", "tool");
        const char *status = json_get_str(update_obj, "status", "");
        if (strcmp(status, "completed") == 0 || strcmp(status, "failed") == 0) {
            StrBuf res; sb_init(&res);
            extract_tool_content_text(json_obj_get(update_obj, "content"), &res);
            if (cbs && cbs->on_tool_end) {
                cbs->on_tool_end(id, title, res.len > 0 ? res.data : status, strcmp(status, "failed") == 0, 0, cbs->userdata);
            }
            sb_free(&res);
        }
        return;
    }
}

static void handle_server_request(
    PiAcpClient *c,
    const JsonVal *req,
    const char *method,
    const char *mode_name,
    bool require_approve,
    const PiAcpCallbacks *cbs
) {
    const JsonVal *idv = json_obj_get(req, "id");
    const JsonVal *params = json_obj_get(req, "params");
    StrBuf reply; sb_init(&reply);

    if (strcmp(method, "session/request_permission") == 0) {
        const JsonVal *options = params ? json_obj_get(params, "options") : NULL;
        const char *tkind = params ? json_get_str(params, "kind", NULL) : NULL;
        const char *title = params ? json_get_str(params, "title", NULL) : NULL;
        if (!tkind && params) {
            const JsonVal *tc = json_obj_get(params, "toolCall");
            if (tc) {
                tkind = json_get_str(tc, "kind", NULL);
                if (!title) title = json_get_str(tc, "title", NULL);
            }
        }
        bool ro_mode = mode_name && (strcmp(mode_name, "plan") == 0 || strcmp(mode_name, "review") == 0);
        bool allow = true;
        if (ro_mode && is_mutating_acp_kind(tkind)) {
            allow = false;
        } else if (require_approve) {
            if (cbs && cbs->on_confirm) {
                StrBuf q; sb_init(&q);
                sb_printf(&q, "Allow ACP tool '%s' (%s)?",
                    (title && title[0]) ? title : "tool",
                    (tkind && tkind[0]) ? tkind : "other");
                allow = cbs->on_confirm("Tool Approval", q.data, cbs->userdata);
                sb_free(&q);
            } else {
                allow = false;
            }
        }

        char *opt_id = pi_acp_pick_permission_option(options, allow);
        sb_puts(&reply, "{\"jsonrpc\":\"2.0\",\"id\":");
        write_id_field(&reply, idv);
        if (opt_id && opt_id[0]) {
            sb_puts(&reply, ",\"result\":{\"outcome\":{\"outcome\":\"selected\",\"optionId\":");
            json_write_escaped(&reply, opt_id);
            sb_puts(&reply, "}}}");
        } else {
            sb_puts(&reply, ",\"result\":{\"outcome\":{\"outcome\":\"cancelled\"}}}");
        }
        free(opt_id);
    } else {
        sb_puts(&reply, "{\"jsonrpc\":\"2.0\",\"id\":");
        write_id_field(&reply, idv);
        sb_puts(&reply, ",\"error\":{\"code\":-32601,\"message\":\"Method not supported by pi-c ACP client\"}}");
    }

    (void)write_json_line(c->stdin_fd, reply.data, reply.len, ACP_WRITE_TIMEOUT_MS, NULL);
    sb_free(&reply);
}

static bool wait_for_rpc_response(
    PiAcpClient *c,
    int want_id,
    int timeout_ms,
    JsonVal **out_root,
    StrBuf *err_buf
) {
    if (out_root) *out_root = NULL;
    int64_t deadline = pi_now_ms() + timeout_ms;
    StrBuf line; sb_init(&line);

    while (pi_now_ms() < deadline) {
        int remain = (int)(deadline - pi_now_ms());
        if (remain <= 0) break;
        bool eof = false;
        if (!read_next_line(c, remain, &line, &eof)) {
            if (eof) {
                if (err_buf) {
                    sb_printf(err_buf, "ACP process exited unexpectedly");
                    if (c->stderr_tail.len > 0) sb_printf(err_buf, ": %s", c->stderr_tail.data);
                }
                sb_free(&line);
                return false;
            }
            break;
        }
        if (line.len == 0) continue;
        char jerr[128];
        JsonVal *v = json_parse(line.data, jerr, sizeof(jerr));
        if (!v) continue;

        const char *method = json_get_str(v, "method", NULL);
        const JsonVal *idv = json_obj_get(v, "id");
        if (method && idv) {
            handle_server_request(c, v, method, NULL, false, NULL);
            json_free(v);
            continue;
        }
        if (!method && idv && idv->type == JSON_NUM && (int)idv->num_val == want_id) {
            if (out_root) *out_root = v;
            else json_free(v);
            sb_free(&line);
            return true;
        }
        json_free(v);
    }

    sb_free(&line);
    if (err_buf) sb_printf(err_buf, "ACP request timed out waiting for id=%d", want_id);
    return false;
}

bool pi_acp_connect(
    PiAcpClient *c,
    const char *provider,
    const char *cwd,
    const char *mode_name,
    bool auto_approve,
    StrBuf *err_buf
) {
    if (!c || !provider) return false;
    const char *eff_cwd = (cwd && cwd[0]) ? cwd : ".";
    const char *eff_mode = (mode_name && mode_name[0]) ? mode_name : "default";

    /* Reuse active live session only when provider + cwd + mode + approval match */
    if (c->connected && c->session_ready && c->pid > 0 &&
        c->provider && strcmp(c->provider, provider) == 0 &&
        c->cwd && strcmp(c->cwd, eff_cwd) == 0 &&
        c->mode_name && strcmp(c->mode_name, eff_mode) == 0 &&
        c->auto_approve == auto_approve) {
        int st = 0;
        if (waitpid(c->pid, &st, WNOHANG) == 0) {
            return true;
        }
    }

    pi_acp_close(c);

    char bin_path[1024];
    if (!pi_acp_cli_available(provider, bin_path, sizeof(bin_path))) {
        if (err_buf) {
            if (strcmp(provider, "agy-acp") == 0) {
                sb_puts(err_buf, "Official Antigravity CLI ('agy') not found in PATH. Install it from https://antigravity.google");
            } else {
                sb_puts(err_buf, "Official Gemini CLI ('gemini') not found in PATH. Install @google/gemini-cli");
            }
        }
        return false;
    }

    int in_pipe[2] = { -1, -1 };
    int out_pipe[2] = { -1, -1 };
    int err_pipe[2] = { -1, -1 };
    if (pipe(in_pipe) != 0 || pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
        if (in_pipe[0] >= 0) { close(in_pipe[0]); close(in_pipe[1]); }
        if (out_pipe[0] >= 0) { close(out_pipe[0]); close(out_pipe[1]); }
        if (err_pipe[0] >= 0) { close(err_pipe[0]); close(err_pipe[1]); }
        if (err_buf) sb_puts(err_buf, "pipe() failed while spawning ACP CLI");
        return false;
    }

    char *argv[8];
    int argc = 0;
    argv[argc++] = bin_path;
    if (strcmp(provider, "agy-acp") == 0) {
        argv[argc++] = (char *)"acp";
        argv[argc++] = (char *)"--stdio";
        if (auto_approve) argv[argc++] = (char *)"--dangerously-skip-permissions";
    } else {
        argv[argc++] = (char *)"--acp";
        if (mode_name && (strcmp(mode_name, "plan") == 0 || strcmp(mode_name, "review") == 0)) {
            argv[argc++] = (char *)"--approval-mode";
            argv[argc++] = (char *)"plan";
        } else if (auto_approve) {
            argv[argc++] = (char *)"--approval-mode";
            argv[argc++] = (char *)"yolo";
        }
    }
    argv[argc] = NULL;

    pid_t pid = fork();
    if (pid < 0) {
        close(in_pipe[0]); close(in_pipe[1]);
        close(out_pipe[0]); close(out_pipe[1]);
        close(err_pipe[0]); close(err_pipe[1]);
        if (err_buf) sb_puts(err_buf, "fork() failed while spawning ACP CLI");
        return false;
    }

    if (pid == 0) {
        if (setsid() < 0) (void)setpgid(0, 0);
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(err_pipe[1], STDERR_FILENO);
        close(in_pipe[0]); close(in_pipe[1]);
        close(out_pipe[0]); close(out_pipe[1]);
        close(err_pipe[0]); close(err_pipe[1]);
        if (chdir(eff_cwd) != 0) {
            /* Keep inherited cwd if target cannot be entered */
        }
        execvp(bin_path, argv);
        _exit(127);
    }

    close(in_pipe[0]);
    close(out_pipe[1]);
    close(err_pipe[1]);

    c->pid = pid;
    c->stdin_fd = in_pipe[1];
    c->stdout_fd = out_pipe[0];
    c->stderr_fd = err_pipe[0];
    fcntl(c->stdin_fd, F_SETFL, O_NONBLOCK);
    fcntl(c->stdout_fd, F_SETFL, O_NONBLOCK);
    fcntl(c->stderr_fd, F_SETFL, O_NONBLOCK);
    c->provider = pi_strdup(provider);
    c->cwd = pi_strdup(eff_cwd);
    c->mode_name = pi_strdup(eff_mode);
    c->auto_approve = auto_approve;

    /* 1. JSON-RPC initialize */
    int init_id = c->next_id++;
    StrBuf req; sb_init(&req);
    sb_printf(&req,
        "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"initialize\",\"params\":{"
        "\"protocolVersion\":1,"
        "\"clientInfo\":{\"name\":\"pi-c\",\"version\":\"" PI_VERSION "\"},"
        "\"clientCapabilities\":{}}}",
        init_id);
    if (!write_json_line(c->stdin_fd, req.data, req.len, ACP_WRITE_TIMEOUT_MS, NULL)) {
        sb_free(&req);
        if (err_buf) sb_puts(err_buf, "failed to write ACP initialize request");
        pi_acp_close(c);
        return false;
    }
    sb_free(&req);

    JsonVal *init_resp = NULL;
    if (!wait_for_rpc_response(c, init_id, ACP_HANDSHAKE_TIMEOUT_MS, &init_resp, err_buf)) {
        pi_acp_close(c);
        return false;
    }
    const JsonVal *init_err = json_obj_get(init_resp, "error");
    if (init_err) {
        const char *msg = json_get_str(init_err, "message", "ACP initialize failed");
        if (err_buf) sb_printf(err_buf, "ACP initialize error: %s", msg);
        json_free(init_resp);
        pi_acp_close(c);
        return false;
    }
    const JsonVal *init_res = json_obj_get(init_resp, "result");
    const JsonVal *ainfo = init_res ? json_obj_get(init_res, "agentInfo") : NULL;
    if (ainfo) {
        const char *an = json_get_str(ainfo, "name", NULL);
        const char *av = json_get_str(ainfo, "version", NULL);
        if (an && an[0]) c->agent_name = pi_strdup(an);
        if (av && av[0]) c->agent_version = pi_strdup(av);
    }
    json_free(init_resp);

    /* 2. JSON-RPC session/new */
    int sess_id = c->next_id++;
    sb_init(&req);
    sb_printf(&req, "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"session/new\",\"params\":{\"cwd\":", sess_id);
    json_write_escaped(&req, eff_cwd);
    sb_puts(&req, ",\"mcpServers\":[]}}");
    if (!write_json_line(c->stdin_fd, req.data, req.len, ACP_WRITE_TIMEOUT_MS, NULL)) {
        sb_free(&req);
        if (err_buf) sb_puts(err_buf, "failed to write ACP session/new request");
        pi_acp_close(c);
        return false;
    }
    sb_free(&req);

    JsonVal *sess_resp = NULL;
    if (!wait_for_rpc_response(c, sess_id, ACP_HANDSHAKE_TIMEOUT_MS, &sess_resp, err_buf)) {
        pi_acp_close(c);
        return false;
    }
    const JsonVal *sess_err = json_obj_get(sess_resp, "error");
    if (sess_err) {
        int code = (int)json_get_num(sess_err, "code", 0);
        const char *msg = json_get_str(sess_err, "message", "ACP session/new failed");
        if (err_buf) {
            if (strcmp(provider, "agy-acp") == 0 && (code == -32000 || pi_icontains(msg, "Authentication"))) {
                sb_puts(err_buf, "Antigravity CLI (agy) requires sign-in. Run: agy acp --login (or: pi auth login agy-acp)");
            } else {
                sb_printf(err_buf, "%s", msg);
            }
        }
        json_free(sess_resp);
        pi_acp_close(c);
        return false;
    }
    const JsonVal *sess_res = json_obj_get(sess_resp, "result");
    const char *sid = sess_res ? json_get_str(sess_res, "sessionId", NULL) : NULL;
    if (!sid || !sid[0]) {
        if (err_buf) sb_puts(err_buf, "ACP session/new response missing sessionId");
        json_free(sess_resp);
        pi_acp_close(c);
        return false;
    }
    c->session_id = pi_strdup(sid);
    c->connected = true;
    c->session_ready = true;
    json_free(sess_resp);
    return true;
}

bool pi_acp_set_model(PiAcpClient *c, const char *model_id, StrBuf *err_buf) {
    (void)err_buf;
    if (!c || !c->connected || !c->session_ready || !c->session_id) return false;
    if (!model_id || !model_id[0] || strcmp(model_id, "default") == 0) return true;
    if (c->active_model && strcmp(c->active_model, model_id) == 0) return true;

    int req_id = c->next_id++;
    StrBuf req; sb_init(&req);
    sb_printf(&req, "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"session/set_model\",\"params\":{\"sessionId\":", req_id);
    json_write_escaped(&req, c->session_id);
    sb_puts(&req, ",\"modelId\":");
    json_write_escaped(&req, model_id);
    sb_puts(&req, "}}");
    if (!write_json_line(c->stdin_fd, req.data, req.len, ACP_WRITE_TIMEOUT_MS, NULL)) {
        sb_free(&req);
        return false;
    }
    sb_free(&req);

    JsonVal *resp = NULL;
    StrBuf ignore_err; sb_init(&ignore_err);
    bool got = wait_for_rpc_response(c, req_id, ACP_MODEL_TIMEOUT_MS, &resp, &ignore_err);
    sb_free(&ignore_err);
    if (!got || !resp) {
        return true; /* Treat unsupported/timeout gracefully */
    }
    const JsonVal *err = json_obj_get(resp, "error");
    if (!err) {
        free(c->active_model);
        c->active_model = pi_strdup(model_id);
    }
    json_free(resp);
    return true;
}

static void extract_usage(const JsonVal *res, PiUsage *usage_out) {
    if (!res || !usage_out) return;
    const JsonVal *u = json_obj_get(res, "usage");
    if (!u) {
        const JsonVal *meta = json_obj_get(res, "_meta");
        if (meta) {
            u = json_obj_get(meta, "usage");
            if (!u) u = json_obj_get(meta, "turnUsage");
        }
    }
    if (!u || u->type != JSON_OBJ) return;
    int64_t in_tok = (int64_t)json_get_num(u, "inputTokens", 0);
    int64_t out_tok = (int64_t)json_get_num(u, "outputTokens", 0);
    if (in_tok == 0) in_tok = (int64_t)json_get_num(u, "input_tokens", 0);
    if (out_tok == 0) out_tok = (int64_t)json_get_num(u, "output_tokens", 0);
    usage_out->input_tokens = in_tok;
    usage_out->output_tokens = out_tok;
}

bool pi_acp_prompt(
    PiAcpClient *c,
    const char *prompt_text,
    const char *mode_name,
    bool require_approve,
    const PiAcpCallbacks *cbs,
    volatile sig_atomic_t *abort_flag,
    StrBuf *final_text_out,
    PiUsage *usage_out,
    char **stop_reason_out,
    StrBuf *err_buf
) {
    if (usage_out) memset(usage_out, 0, sizeof(*usage_out));
    if (stop_reason_out) *stop_reason_out = NULL;
    if (!c || !c->connected || !c->session_ready || !c->session_id) {
        if (err_buf) sb_puts(err_buf, "ACP client is not connected");
        return false;
    }

    int req_id = c->next_id++;
    StrBuf req; sb_init(&req);
    sb_printf(&req, "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"session/prompt\",\"params\":{\"sessionId\":", req_id);
    json_write_escaped(&req, c->session_id);
    sb_puts(&req, ",\"prompt\":[{\"type\":\"text\",\"text\":");
    json_write_escaped(&req, prompt_text ? prompt_text : "");
    sb_puts(&req, "}]}}");
    if (!write_json_line(c->stdin_fd, req.data, req.len, ACP_WRITE_TIMEOUT_MS, abort_flag)) {
        sb_free(&req);
        bool aborted = (abort_flag && *abort_flag);
        pi_acp_close(c);
        if (err_buf) sb_puts(err_buf, aborted ? "aborted" : "failed to write ACP session/prompt request");
        if (!aborted && cbs && cbs->on_error) cbs->on_error("failed to write ACP session/prompt request", cbs->userdata);
        return false;
    }
    sb_free(&req);

    bool cancelled = false;
    int64_t cancel_deadline = 0;
    int64_t idle_timeout_ms = acp_env_timeout_ms("PI_ACP_IDLE_TIMEOUT_MS", ACP_DEFAULT_IDLE_TIMEOUT_MS);
    int64_t max_timeout_ms = acp_env_timeout_ms("PI_ACP_MAX_TIMEOUT_MS", ACP_DEFAULT_MAX_TIMEOUT_MS);
    int64_t start_ms = pi_now_ms();
    int64_t last_activity_ms = start_ms;
    StrBuf line; sb_init(&line);

    for (;;) {
        if (abort_flag && *abort_flag && !cancelled) {
            StrBuf cn; sb_init(&cn);
            sb_puts(&cn, "{\"jsonrpc\":\"2.0\",\"method\":\"session/cancel\",\"params\":{\"sessionId\":");
            json_write_escaped(&cn, c->session_id);
            sb_puts(&cn, "}}");
            (void)write_json_line(c->stdin_fd, cn.data, cn.len, 1000, NULL);
            sb_free(&cn);
            cancelled = true;
            cancel_deadline = pi_now_ms() + ACP_CANCEL_WAIT_MS;
        }
        int64_t now = pi_now_ms();
        if (cancelled && now >= cancel_deadline) {
            sb_free(&line);
            pi_acp_close(c);
            if (err_buf) sb_puts(err_buf, "aborted");
            return false;
        }
        if (!cancelled && now - last_activity_ms >= idle_timeout_ms) {
            sb_free(&line);
            pi_acp_close(c);
            if (err_buf) sb_printf(err_buf, "ACP prompt idle timeout after %lld ms", (long long)idle_timeout_ms);
            if (cbs && cbs->on_error) cbs->on_error(err_buf && err_buf->len > 0 ? err_buf->data : "ACP idle timeout", cbs->userdata);
            return false;
        }
        if (!cancelled && now - start_ms >= max_timeout_ms) {
            sb_free(&line);
            pi_acp_close(c);
            if (err_buf) sb_printf(err_buf, "ACP prompt exceeded max timeout of %lld ms", (long long)max_timeout_ms);
            if (cbs && cbs->on_error) cbs->on_error(err_buf && err_buf->len > 0 ? err_buf->data : "ACP max timeout", cbs->userdata);
            return false;
        }

        bool eof = false;
        if (!read_next_line(c, 100, &line, &eof)) {
            if (eof) {
                c->connected = false;
                c->session_ready = false;
                if (err_buf) {
                    sb_puts(err_buf, "ACP process closed stdout before finishing turn");
                    if (c->stderr_tail.len > 0) sb_printf(err_buf, ": %s", c->stderr_tail.data);
                }
                if (cbs && cbs->on_error) {
                    cbs->on_error(err_buf && err_buf->len > 0 ? err_buf->data : "ACP process exited", cbs->userdata);
                }
                sb_free(&line);
                return false;
            }
            continue;
        }
        last_activity_ms = pi_now_ms();
        if (line.len == 0) continue;

        char jerr[128];
        JsonVal *v = json_parse(line.data, jerr, sizeof(jerr));
        if (!v) continue;

        const char *method = json_get_str(v, "method", NULL);
        const JsonVal *idv = json_obj_get(v, "id");

        /* Case A: Server-to-client request */
        if (method && idv) {
            handle_server_request(c, v, method, mode_name, require_approve, cbs);
            last_activity_ms = pi_now_ms();
            json_free(v);
            continue;
        }

        /* Case B: Notification */
        if (method && !idv) {
            if (strcmp(method, "session/update") == 0) {
                const JsonVal *params = json_obj_get(v, "params");
                const JsonVal *upd = params ? json_obj_get(params, "update") : NULL;
                if (upd) pi_acp_dispatch_update(upd, cbs, final_text_out);
            }
            json_free(v);
            continue;
        }

        /* Case C: Response to session/prompt */
        if (!method && idv && idv->type == JSON_NUM && (int)idv->num_val == req_id) {
            const JsonVal *err = json_obj_get(v, "error");
            if (err) {
                const char *msg = json_get_str(err, "message", "ACP prompt failed");
                if (err_buf) sb_puts(err_buf, cancelled ? "aborted" : msg);
                if (!cancelled && cbs && cbs->on_error) cbs->on_error(msg, cbs->userdata);
                json_free(v);
                sb_free(&line);
                return false;
            }
            if (cancelled) {
                if (err_buf) sb_puts(err_buf, "aborted");
                json_free(v);
                sb_free(&line);
                return false;
            }
            const JsonVal *res = json_obj_get(v, "result");
            const char *stop = res ? json_get_str(res, "stopReason", "end_turn") : "end_turn";
            PiUsage usage = {0};
            extract_usage(res, &usage);
            if (usage_out) *usage_out = usage;
            if (stop_reason_out) *stop_reason_out = pi_strdup(stop ? stop : "end_turn");
            if (cbs && cbs->on_turn_end) cbs->on_turn_end(&usage, stop ? stop : "end_turn", cbs->userdata);
            json_free(v);
            sb_free(&line);
            return true;
        }

        json_free(v);
    }
}

int pi_acp_run_login(const char *provider) {
    if (!provider) return 1;
    if (strcmp(provider, "agy-acp") == 0) {
        char bin_path[1024];
        if (!pi_acp_cli_available("agy-acp", bin_path, sizeof(bin_path))) {
            fprintf(stderr, "error: Official Antigravity CLI ('agy') not found in PATH.\n"
                            "Install it from https://antigravity.google and run: agy acp --login\n");
            return 1;
        }
        printf("Launching official Antigravity CLI login (agy acp --login)...\n");
        fflush(stdout);
        pid_t pid = fork();
        if (pid < 0) {
            fprintf(stderr, "error: fork() failed\n");
            return 1;
        }
        if (pid == 0) {
            execl(bin_path, bin_path, "acp", "--login", (char *)NULL);
            _exit(127);
        }
        int st = 0;
        waitpid(pid, &st, 0);
        return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
    }
    if (strcmp(provider, "gemini-acp") == 0) {
        puts("To authenticate Gemini CLI officially (T3 Code / ACP route):\n"
             "  1. Run `gemini` once in your terminal and complete Google sign-in, OR\n"
             "  2. Export GEMINI_API_KEY from Google AI Studio.\n"
             "Then use: pi --provider gemini-acp \"your prompt\"");
        return 0;
    }
    fprintf(stderr, "error: unknown ACP provider '%s'\n", provider);
    return 1;
}
