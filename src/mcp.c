#include "mcp.h"
#include "context.h"
#include "pi_version.h"
#include "http.h"
#include "json.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

void pi_mcp_init(PiMcpManager *m) {
    memset(m, 0, sizeof(*m));
}

static void free_server(PiMcpServer *s) {
    if (s->stdin_fd >= 0) close(s->stdin_fd);
    if (s->stdout_fd >= 0) close(s->stdout_fd);
    if (s->pid > 0) {
        int st = 0;
        if (waitpid(s->pid, &st, WNOHANG) == 0) {
            kill(s->pid, SIGTERM);
            for (int i = 0; i < 15; i++) {
                if (waitpid(s->pid, &st, WNOHANG) != 0) break;
                struct pollfd p = { .fd = -1, .events = 0, .revents = 0 };
                (void)poll(&p, 0, 20);
            }
            if (waitpid(s->pid, &st, WNOHANG) == 0) {
                kill(s->pid, SIGKILL);
                (void)waitpid(s->pid, &st, 0);
            }
        }
    }
    free(s->name);
    free(s->command);
    for (size_t i = 0; i < s->arg_count; i++) free(s->args[i]);
    free(s->args);
    for (size_t i = 0; i < s->env_count; i++) {
        free(s->envs[i].key);
        free(s->envs[i].val);
    }
    free(s->envs);
    free(s->url);
    for (size_t i = 0; i < s->header_count; i++) free(s->headers[i].line);
    free(s->headers);
    free(s->session_id);
    free(s->last_error);
}

void pi_mcp_free(PiMcpManager *m) {
    if (!m) return;
    for (size_t i = 0; i < m->server_count; i++) free_server(&m->servers[i]);
    free(m->servers);
    for (size_t i = 0; i < m->tool_count; i++) {
        free(m->tools[i].full_name);
        free(m->tools[i].raw_name);
        free(m->tools[i].description);
        free(m->tools[i].input_schema);
    }
    free(m->tools);
    for (size_t i = 0; i < m->resource_count; i++) {
        free(m->resources[i].uri);
        free(m->resources[i].name);
        free(m->resources[i].description);
        free(m->resources[i].mime_type);
    }
    free(m->resources);
    for (size_t i = 0; i < m->prompt_count; i++) {
        free(m->prompts[i].full_name);
        free(m->prompts[i].raw_name);
        free(m->prompts[i].description);
    }
    free(m->prompts);
    memset(m, 0, sizeof(*m));
}

static char *expand_env_vars(const char *s) {
    if (!s) return pi_strdup("");
    StrBuf out;
    sb_init(&out);
    for (const char *p = s; *p; ) {
        if (p[0] == '$' && p[1] == '{') {
            const char *end = strchr(p + 2, '}');
            if (end && end > p + 2) {
                char *var = pi_strndup(p + 2, (size_t)(end - (p + 2)));
                const char *val = getenv(var);
                if (val) sb_puts(&out, val);
                free(var);
                p = end + 1;
                continue;
            }
        }
        sb_putc(&out, *p++);
    }
    return sb_take(&out);
}

static void add_mcp_resource(PiMcpManager *m, size_t srv_idx, const char *uri, const char *name, const char *desc, const char *mime) {
    if (!uri || !uri[0]) return;
    if (m->resource_count == m->resource_cap) {
        size_t ncap = m->resource_cap ? m->resource_cap * 2 : 16;
        PiMcpResource *nr = (PiMcpResource *)realloc(m->resources, ncap * sizeof(PiMcpResource));
        if (!nr) return;
        m->resources = nr;
        m->resource_cap = ncap;
    }
    PiMcpResource *r = &m->resources[m->resource_count++];
    r->uri = pi_strdup(uri);
    r->name = pi_strdup(name && name[0] ? name : uri);
    r->description = pi_strdup(desc ? desc : "");
    r->mime_type = pi_strdup(mime ? mime : "");
    r->server_idx = srv_idx;
}

static void add_mcp_prompt(PiMcpManager *m, size_t srv_idx, const char *raw_name, const char *desc) {
    if (!raw_name || !raw_name[0]) return;
    if (m->prompt_count == m->prompt_cap) {
        size_t ncap = m->prompt_cap ? m->prompt_cap * 2 : 16;
        PiMcpPrompt *np = (PiMcpPrompt *)realloc(m->prompts, ncap * sizeof(PiMcpPrompt));
        if (!np) return;
        m->prompts = np;
        m->prompt_cap = ncap;
    }
    StrBuf full;
    sb_init(&full);
    sb_printf(&full, "mcp:%s:%s", m->servers[srv_idx].name, raw_name);
    PiMcpPrompt *pr = &m->prompts[m->prompt_count++];
    pr->full_name = sb_take(&full);
    pr->raw_name = pi_strdup(raw_name);
    pr->description = pi_strdup(desc ? desc : "MCP prompt");
    pr->server_idx = srv_idx;
}

static void add_mcp_tool(PiMcpManager *m, size_t srv_idx, const char *raw_name, const char *desc, const char *schema) {
    if (!raw_name || !raw_name[0]) return;
    if (m->tool_count == m->tool_cap) {
        size_t ncap = m->tool_cap ? m->tool_cap * 2 : 16;
        PiMcpTool *nt = (PiMcpTool *)realloc(m->tools, ncap * sizeof(PiMcpTool));
        if (!nt) return;
        m->tools = nt;
        m->tool_cap = ncap;
    }
    StrBuf full;
    sb_init(&full);
    sb_printf(&full, "mcp__%s__%s", m->servers[srv_idx].name, raw_name);
    PiMcpTool *t = &m->tools[m->tool_count++];
    t->full_name = sb_take(&full);
    t->raw_name = pi_strdup(raw_name);
    t->description = pi_strdup(desc ? desc : "MCP tool");
    t->input_schema = pi_strdup(schema && schema[0] ? schema : "{\"type\":\"object\",\"properties\":{}}");
    t->server_idx = srv_idx;
}

static char *extract_config_path(const char *cwd, bool local) {
    if (local) return pi_path_join(cwd && cwd[0] ? cwd : ".", ".pi/mcp.json");
    char *home = pi_home_dir();
    char *p = pi_path_join(home, ".pi/c-mcp.json");
    free(home);
    return p;
}

/* ---------- Stdio JSON-RPC Transport ---------- */

#define MCP_MAX_LINE_BYTES (8 * 1024 * 1024)
#define MCP_WRITE_TIMEOUT_MS 5000

static bool stdio_write_all_nonblock(int fd, const char *data, size_t len, int64_t deadline) {
    size_t sent = 0;
    while (sent < len) {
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

static bool stdio_write_line(int fd, const char *line, size_t len) {
    int64_t deadline = pi_now_ms() + MCP_WRITE_TIMEOUT_MS;
    if (len > 0 && !stdio_write_all_nonblock(fd, line, len, deadline)) return false;
    return stdio_write_all_nonblock(fd, "\n", 1, deadline);
}

static char *stdio_read_response_for_id(int fd, int want_id, int timeout_ms) {
    int64_t deadline = pi_now_ms() + timeout_ms;
    StrBuf line;
    sb_init(&line);
    char buf[4096];

    while (pi_now_ms() < deadline) {
        int remain = (int)(deadline - pi_now_ms());
        if (remain <= 0) break;
        if (remain > 100) remain = 100;
        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, remain);
        pi_fire_poll_tick();
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;
        if (pfd.revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = read(fd, buf, sizeof(buf));
            if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            if (n <= 0) break;
            for (ssize_t i = 0; i < n; i++) {
                if (buf[i] == '\n') {
                    if (line.len > 0) {
                        char err[128];
                        JsonVal *v = json_parse(line.data, err, sizeof(err));
                        if (v) {
                            JsonVal *idv = json_obj_get(v, "id");
                            if (idv && idv->type == JSON_NUM && (int)idv->num_val == want_id) {
                                json_free(v);
                                return sb_take(&line);
                            }
                            json_free(v);
                        }
                        sb_reset(&line);
                    }
                } else if (buf[i] != '\r') {
                    if (line.len >= MCP_MAX_LINE_BYTES) {
                        sb_free(&line);
                        return NULL;
                    }
                    sb_putc(&line, buf[i]);
                }
            }
        }
    }
    sb_free(&line);
    return NULL;
}

static bool stdio_spawn(PiMcpServer *s) {
    int in_p[2], out_p[2];
    if (pipe(in_p) != 0) return false;
    if (pipe(out_p) != 0) { close(in_p[0]); close(in_p[1]); return false; }
    fcntl(in_p[0], F_SETFD, FD_CLOEXEC);
    fcntl(in_p[1], F_SETFD, FD_CLOEXEC);
    fcntl(out_p[0], F_SETFD, FD_CLOEXEC);
    fcntl(out_p[1], F_SETFD, FD_CLOEXEC);

    pid_t pid = fork();
    if (pid < 0) {
        close(in_p[0]); close(in_p[1]);
        close(out_p[0]); close(out_p[1]);
        return false;
    }
    if (pid == 0) {
        if (setsid() < 0) (void)setpgid(0, 0);
        dup2(in_p[0], STDIN_FILENO);
        dup2(out_p[1], STDOUT_FILENO);
        close(in_p[0]); close(in_p[1]);
        close(out_p[0]); close(out_p[1]);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) { dup2(devnull, STDERR_FILENO); close(devnull); }
        for (size_t i = 0; i < s->env_count; i++) {
            setenv(s->envs[i].key, s->envs[i].val, 1);
        }
        char **argv = (char **)calloc(s->arg_count + 2, sizeof(char *));
        argv[0] = s->command;
        for (size_t i = 0; i < s->arg_count; i++) argv[i + 1] = s->args[i];
        argv[s->arg_count + 1] = NULL;
        execvp(s->command, argv);
        _exit(127);
    }

    close(in_p[0]);
    close(out_p[1]);
    s->pid = pid;
    s->stdin_fd = in_p[1];
    s->stdout_fd = out_p[0];
    fcntl(s->stdin_fd, F_SETFL, O_NONBLOCK);
    fcntl(s->stdout_fd, F_SETFL, O_NONBLOCK);
    return true;
}

/* ---------- Streamable HTTP JSON-RPC Helper ---------- */

static char *extract_json_from_maybe_sse(const char *raw) {
    if (!raw) return NULL;
    const char *p = raw;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p == '{' || *p == '[') return pi_strdup(p);
    /* SSE response: grab first data: line containing JSON */
    while (*p) {
        if (pi_starts_with(p, "data:")) {
            const char *val = p + 5;
            if (*val == ' ') val++;
            const char *nl = strchr(val, '\n');
            char *line = nl ? pi_strndup(val, (size_t)(nl - val)) : pi_strdup(val);
            char *t = pi_trim_inplace(line);
            if (t[0] == '{') {
                char *out = pi_strdup(t);
                free(line);
                return out;
            }
            free(line);
        }
        const char *nl = strchr(p, '\n');
        if (!nl) break;
        p = nl + 1;
    }
    return pi_strdup(raw);
}

static char *mcp_rpc_call(PiMcpServer *s, const char *method, const char *params_json, bool notify_only, char **err_out) {
    int id = 0;
    StrBuf req;
    sb_init(&req);
    if (notify_only) {
        sb_puts(&req, "{\"jsonrpc\":\"2.0\",\"method\":");
        json_write_escaped(&req, method);
        if (params_json && params_json[0]) {
            sb_puts(&req, ",\"params\":");
            sb_puts(&req, params_json);
        }
        sb_putc(&req, '}');
    } else {
        id = ++s->next_rpc_id;
        sb_printf(&req, "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":", id);
        json_write_escaped(&req, method);
        sb_puts(&req, ",\"params\":");
        sb_puts(&req, params_json && params_json[0] ? params_json : "{}");
        sb_putc(&req, '}');
    }

    if (!s->is_http) {
        bool wok = stdio_write_line(s->stdin_fd, req.data, req.len);
        sb_free(&req);
        if (!wok) {
            if (err_out) *err_out = pi_strdup("failed to write to MCP stdio server");
            return NULL;
        }
        if (notify_only) return pi_strdup("{}");
        char *resp = stdio_read_response_for_id(s->stdout_fd, id, 5000);
        if (!resp && err_out) *err_out = pi_strdup("timeout waiting for MCP stdio response");
        return resp;
    } else {
        const char *hdrs[24];
        int hi = 0;
        hdrs[hi++] = "Content-Type: application/json";
        hdrs[hi++] = "Accept: application/json, text/event-stream";
        StrBuf sess_hdr;
        sb_init(&sess_hdr);
        if (s->session_id && s->session_id[0]) {
            sb_printf(&sess_hdr, "Mcp-Session-Id: %s", s->session_id);
            hdrs[hi++] = sess_hdr.data;
        }
        for (size_t i = 0; i < s->header_count && hi < 22; i++) {
            hdrs[hi++] = s->headers[i].line;
        }
        hdrs[hi] = NULL;

        StrBuf resp_buf, err_buf;
        sb_init(&resp_buf);
        sb_init(&err_buf);
        int status = 0;
        bool ok = http_post_json(s->url, hdrs, req.data, &resp_buf, NULL, &status, &err_buf);
        sb_free(&req);
        sb_free(&sess_hdr);
        if (!ok) {
            if (err_out) *err_out = sb_take(&err_buf);
            else sb_free(&err_buf);
            sb_free(&resp_buf);
            return NULL;
        }
        sb_free(&err_buf);
        if (notify_only) {
            sb_free(&resp_buf);
            return pi_strdup("{}");
        }
        char *extracted = extract_json_from_maybe_sse(resp_buf.data ? resp_buf.data : "{}");
        sb_free(&resp_buf);
        return extracted;
    }
}

static void connect_server(PiMcpManager *m, size_t idx) {
    PiMcpServer *s = &m->servers[idx];
    if (!s->is_http) {
        if (!s->command || !s->command[0]) {
            s->last_error = pi_strdup("missing command");
            return;
        }
        if (!stdio_spawn(s)) {
            s->last_error = pi_strdup("failed to spawn MCP server process");
            return;
        }
    } else if (!s->url || !s->url[0]) {
        s->last_error = pi_strdup("missing url");
        return;
    }

    char *err = NULL;
    char *init_resp = mcp_rpc_call(
        s,
        "initialize",
        "{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{},\"clientInfo\":{\"name\":\"pi-c\",\"version\":\"" PI_VERSION "\"}}",
        false,
        &err
    );
    if (!init_resp) {
        s->last_error = err ? err : pi_strdup("MCP initialize failed");
        return;
    }
    free(init_resp);

    char *notif_err = NULL;
    char *notif = mcp_rpc_call(s, "notifications/initialized", "{}", true, &notif_err);
    free(notif);
    free(notif_err);

    char *list_err = NULL;
    char *list_resp = mcp_rpc_call(s, "tools/list", "{}", false, &list_err);
    if (!list_resp) {
        s->last_error = list_err ? list_err : pi_strdup("MCP tools/list failed");
        return;
    }

    char jerr[128];
    JsonVal *root = json_parse(list_resp, jerr, sizeof(jerr));
    free(list_resp);
    if (root) {
        JsonVal *res = json_obj_get(root, "result");
        JsonVal *tools = json_obj_get(res, "tools");
        size_t n = json_arr_len(tools);
        for (size_t i = 0; i < n; i++) {
            JsonVal *t = json_arr_get(tools, i);
            const char *name = json_get_str(t, "name", NULL);
            const char *desc = json_get_str(t, "description", "MCP tool");
            JsonVal *schema = json_obj_get(t, "inputSchema");
            char *schema_str = NULL;
            if (schema) {
                StrBuf ssb;
                sb_init(&ssb);
                json_stringify(schema, &ssb);
                schema_str = sb_take(&ssb);
            }
            add_mcp_tool(m, idx, name, desc, schema_str);
            free(schema_str);
        }
        json_free(root);
    }

    /* Optional: discover MCP resources (ignore -32601 Method not found) */
    char *rerr = NULL;
    char *rresp = mcp_rpc_call(s, "resources/list", "{}", false, &rerr);
    free(rerr);
    if (rresp) {
        JsonVal *rr = json_parse(rresp, jerr, sizeof(jerr));
        free(rresp);
        if (rr) {
            if (!json_obj_get(rr, "error")) {
                JsonVal *res = json_obj_get(rr, "result");
                JsonVal *rlist = json_obj_get(res, "resources");
                size_t rn = json_arr_len(rlist);
                for (size_t i = 0; i < rn; i++) {
                    JsonVal *it = json_arr_get(rlist, i);
                    add_mcp_resource(m, idx,
                        json_get_str(it, "uri", NULL),
                        json_get_str(it, "name", NULL),
                        json_get_str(it, "description", ""),
                        json_get_str(it, "mimeType", ""));
                }
            }
            json_free(rr);
        }
    }

    /* Optional: discover MCP prompts (ignore -32601 Method not found) */
    char *perr = NULL;
    char *presp = mcp_rpc_call(s, "prompts/list", "{}", false, &perr);
    free(perr);
    if (presp) {
        JsonVal *pr = json_parse(presp, jerr, sizeof(jerr));
        free(presp);
        if (pr) {
            if (!json_obj_get(pr, "error")) {
                JsonVal *res = json_obj_get(pr, "result");
                JsonVal *plist = json_obj_get(res, "prompts");
                size_t pn = json_arr_len(plist);
                for (size_t i = 0; i < pn; i++) {
                    JsonVal *it = json_arr_get(plist, i);
                    add_mcp_prompt(m, idx,
                        json_get_str(it, "name", NULL),
                        json_get_str(it, "description", "MCP prompt"));
                }
            }
            json_free(pr);
        }
    }

    s->connected = true;
}

static void load_config_file(PiMcpManager *m, const char *path) {
    size_t len = 0;
    char *raw = pi_read_file(path, &len);
    if (!raw) return;
    char jerr[128];
    JsonVal *root = json_parse(raw, jerr, sizeof(jerr));
    free(raw);
    if (!root) return;

    JsonVal *servers = json_obj_get(root, "mcpServers");
    if (servers && servers->type == JSON_OBJ) {
        for (size_t i = 0; i < servers->obj_len; i++) {
            const char *name = servers->obj_pairs[i].key;
            JsonVal *cfg = servers->obj_pairs[i].val;
            if (!name || !name[0] || !cfg || cfg->type != JSON_OBJ) continue;

            if (m->server_count == m->server_cap) {
                size_t ncap = m->server_cap ? m->server_cap * 2 : 4;
                PiMcpServer *ns = (PiMcpServer *)realloc(m->servers, ncap * sizeof(PiMcpServer));
                if (!ns) break;
                m->servers = ns;
                m->server_cap = ncap;
            }
            PiMcpServer *s = &m->servers[m->server_count++];
            memset(s, 0, sizeof(*s));
            s->name = pi_strdup(name);
            s->stdin_fd = -1;
            s->stdout_fd = -1;
            s->pid = -1;

            const char *url = json_get_str(cfg, "url", NULL);
            if (url && url[0]) {
                s->is_http = true;
                s->url = pi_strdup(url);
                JsonVal *hdrs = json_obj_get(cfg, "headers");
                const char *auth_tok = json_get_str(cfg, "authToken", NULL);
                if (!auth_tok) auth_tok = json_get_str(cfg, "bearerToken", NULL);
                size_t extra_auth = (auth_tok && auth_tok[0]) ? 1 : 0;
                size_t h_total = ((hdrs && hdrs->type == JSON_OBJ) ? hdrs->obj_len : 0) + extra_auth;
                if (h_total > 0) {
                    s->headers = (PiMcpHeader *)calloc(h_total, sizeof(PiMcpHeader));
                    if (hdrs && hdrs->type == JSON_OBJ) {
                        for (size_t h = 0; h < hdrs->obj_len; h++) {
                            if (hdrs->obj_pairs[h].val && hdrs->obj_pairs[h].val->type == JSON_STR) {
                                char *exp_v = expand_env_vars(hdrs->obj_pairs[h].val->str_val);
                                StrBuf hl;
                                sb_init(&hl);
                                sb_printf(&hl, "%s: %s", hdrs->obj_pairs[h].key, exp_v);
                                free(exp_v);
                                s->headers[s->header_count++].line = sb_take(&hl);
                            }
                        }
                    }
                    if (extra_auth) {
                        char *exp_tok = expand_env_vars(auth_tok);
                        StrBuf hl;
                        sb_init(&hl);
                        sb_printf(&hl, "Authorization: Bearer %s", exp_tok);
                        free(exp_tok);
                        s->headers[s->header_count++].line = sb_take(&hl);
                    }
                }
            } else {
                s->is_http = false;
                const char *cmd = json_get_str(cfg, "command", NULL);
                if (cmd) s->command = pi_strdup(cmd);
                JsonVal *args = json_obj_get(cfg, "args");
                size_t al = json_arr_len(args);
                if (al > 0) {
                    s->args = (char **)calloc(al, sizeof(char *));
                    for (size_t a = 0; a < al; a++) {
                        JsonVal *av = json_arr_get(args, a);
                        if (av && av->type == JSON_STR) s->args[s->arg_count++] = pi_strdup(av->str_val);
                    }
                }
                JsonVal *env = json_obj_get(cfg, "env");
                if (env && env->type == JSON_OBJ && env->obj_len > 0) {
                    s->envs = (PiMcpEnv *)calloc(env->obj_len, sizeof(PiMcpEnv));
                    for (size_t e = 0; e < env->obj_len; e++) {
                        if (env->obj_pairs[e].val && env->obj_pairs[e].val->type == JSON_STR) {
                            s->envs[s->env_count].key = pi_strdup(env->obj_pairs[e].key);
                            s->envs[s->env_count].val = pi_strdup(env->obj_pairs[e].val->str_val);
                            s->env_count++;
                        }
                    }
                }
            }
        }
    }
    json_free(root);
}

void pi_mcp_load_and_connect(PiMcpManager *m, const char *cwd, bool disabled) {
    if (!m || disabled) return;
    char *gpath = extract_config_path(cwd, false);
    char *lpath = extract_config_path(cwd, true);
    bool have_g = pi_file_exists(gpath);
    bool have_l = pi_file_exists(lpath);
    if (!have_g && !have_l) {
        free(gpath);
        free(lpath);
        return;
    }
    if (have_g) load_config_file(m, gpath);
    if (have_l) load_config_file(m, lpath);
    free(gpath);
    free(lpath);

    for (size_t i = 0; i < m->server_count; i++) {
        connect_server(m, i);
    }
}

bool pi_mcp_has_tool(const PiMcpManager *m, const char *full_name) {
    if (!m || !full_name) return false;
    for (size_t i = 0; i < m->tool_count; i++) {
        if (strcmp(m->tools[i].full_name, full_name) == 0) return true;
    }
    return false;
}

char *pi_mcp_call_tool(PiMcpManager *m, const char *full_name, const char *args_json, bool *is_error) {
    if (is_error) *is_error = false;
    if (!m || !full_name) {
        if (is_error) *is_error = true;
        return pi_strdup("MCP manager unavailable");
    }
    const PiMcpTool *tool = NULL;
    for (size_t i = 0; i < m->tool_count; i++) {
        if (strcmp(m->tools[i].full_name, full_name) == 0) {
            tool = &m->tools[i];
            break;
        }
    }
    if (!tool) {
        if (is_error) *is_error = true;
        return pi_strdup("MCP tool not found");
    }
    PiMcpServer *s = &m->servers[tool->server_idx];
    if (!s->connected) {
        if (is_error) *is_error = true;
        return pi_strdup(s->last_error ? s->last_error : "MCP server not connected");
    }

    StrBuf params;
    sb_init(&params);
    sb_puts(&params, "{\"name\":");
    json_write_escaped(&params, tool->raw_name);
    sb_puts(&params, ",\"arguments\":");
    sb_puts(&params, (args_json && args_json[0]) ? args_json : "{}");
    sb_putc(&params, '}');

    char *err = NULL;
    char *resp = mcp_rpc_call(s, "tools/call", params.data, false, &err);
    sb_free(&params);
    if (!resp) {
        if (is_error) *is_error = true;
        return err ? err : pi_strdup("MCP tools/call failed");
    }

    char jerr[128];
    JsonVal *root = json_parse(resp, jerr, sizeof(jerr));
    free(resp);
    if (!root) {
        if (is_error) *is_error = true;
        return pi_strdup("invalid JSON response from MCP server");
    }

    JsonVal *rpc_err = json_obj_get(root, "error");
    if (rpc_err) {
        if (is_error) *is_error = true;
        char *msg = pi_strdup(json_get_str(rpc_err, "message", "MCP error"));
        json_free(root);
        return msg;
    }

    JsonVal *res = json_obj_get(root, "result");
    if (json_get_bool(res, "isError", false) && is_error) *is_error = true;

    StrBuf out;
    sb_init(&out);
    JsonVal *content = json_obj_get(res, "content");
    size_t cl = json_arr_len(content);
    for (size_t i = 0; i < cl; i++) {
        JsonVal *item = json_arr_get(content, i);
        const char *itype = json_get_str(item, "type", "");
        const char *txt = json_get_str(item, "text", NULL);
        if (txt) {
            if (out.len > 0) sb_putc(&out, '\n');
            sb_puts(&out, txt);
        } else if (strcmp(itype, "image") == 0) {
            const char *b64 = json_get_str(item, "data", NULL);
            const char *mime = json_get_str(item, "mimeType", NULL);
            if (!mime || !mime[0]) mime = json_get_str(item, "mime_type", "image/png");
            if (b64 && b64[0]) {
                char img_path[1024];
                if (pi_tool_save_image_b64(mime, b64, img_path, sizeof(img_path))) {
                    if (out.len > 0) sb_putc(&out, '\n');
                    sb_printf(&out, "[pi-image:%s:%s]", mime, img_path);
                }
            }
        } else if (strcmp(itype, "resource") == 0) {
            JsonVal *rsrc = json_obj_get(item, "resource");
            if (rsrc) {
                const char *mime = json_get_str(rsrc, "mimeType", NULL);
                if (!mime || !mime[0]) mime = json_get_str(rsrc, "mime_type", "");
                const char *blob = json_get_str(rsrc, "blob", NULL);
                if (blob && blob[0] && mime && strncmp(mime, "image/", 6) == 0) {
                    char img_path[1024];
                    if (pi_tool_save_image_b64(mime, blob, img_path, sizeof(img_path))) {
                        if (out.len > 0) sb_putc(&out, '\n');
                        sb_printf(&out, "[pi-image:%s:%s]", mime, img_path);
                    }
                }
            }
        }
    }
    if (out.len == 0 && res) {
        json_stringify(res, &out);
    }
    json_free(root);
    return sb_take(&out);
}

char *pi_mcp_list_resources_text(const PiMcpManager *m) {
    StrBuf sb;
    sb_init(&sb);
    if (!m || m->resource_count == 0) {
        sb_puts(&sb, "No MCP resources available.");
        return sb_take(&sb);
    }
    for (size_t i = 0; i < m->resource_count; i++) {
        const PiMcpResource *r = &m->resources[i];
        sb_printf(&sb, "- %s (%s)", r->uri, r->name ? r->name : "");
        if (r->mime_type && r->mime_type[0]) sb_printf(&sb, " [%s]", r->mime_type);
        if (r->description && r->description[0]) sb_printf(&sb, " — %s", r->description);
        sb_putc(&sb, '\n');
    }
    return sb_take(&sb);
}

char *pi_mcp_read_resource(PiMcpManager *m, const char *uri, bool *is_error) {
    if (is_error) *is_error = false;
    if (!m || !uri || !uri[0]) {
        if (is_error) *is_error = true;
        return pi_strdup("missing resource uri");
    }
    const PiMcpResource *res_ent = NULL;
    for (size_t i = 0; i < m->resource_count; i++) {
        if (strcmp(m->resources[i].uri, uri) == 0) {
            res_ent = &m->resources[i];
            break;
        }
    }
    if (!res_ent) {
        if (is_error) *is_error = true;
        return pi_strdup("MCP resource URI not found");
    }
    PiMcpServer *s = &m->servers[res_ent->server_idx];
    if (!s->connected) {
        if (is_error) *is_error = true;
        return pi_strdup("MCP server not connected");
    }
    StrBuf params;
    sb_init(&params);
    sb_puts(&params, "{\"uri\":");
    json_write_escaped(&params, uri);
    sb_putc(&params, '}');
    char *err = NULL;
    char *resp = mcp_rpc_call(s, "resources/read", params.data, false, &err);
    sb_free(&params);
    if (!resp) {
        if (is_error) *is_error = true;
        return err ? err : pi_strdup("MCP resources/read failed");
    }
    char jerr[128];
    JsonVal *root = json_parse(resp, jerr, sizeof(jerr));
    free(resp);
    if (!root) {
        if (is_error) *is_error = true;
        return pi_strdup("invalid JSON response from MCP server");
    }
    JsonVal *rpc_err = json_obj_get(root, "error");
    if (rpc_err) {
        if (is_error) *is_error = true;
        char *msg = pi_strdup(json_get_str(rpc_err, "message", "MCP error"));
        json_free(root);
        return msg;
    }
    StrBuf out;
    sb_init(&out);
    JsonVal *res = json_obj_get(root, "result");
    JsonVal *contents = json_obj_get(res, "contents");
    size_t cl = json_arr_len(contents);
    for (size_t i = 0; i < cl; i++) {
        JsonVal *c = json_arr_get(contents, i);
        const char *txt = json_get_str(c, "text", NULL);
        if (txt) {
            if (out.len > 0) sb_putc(&out, '\n');
            sb_puts(&out, txt);
        }
    }
    if (out.len == 0 && res) json_stringify(res, &out);
    json_free(root);
    return sb_take(&out);
}

const PiMcpPrompt *pi_mcp_find_prompt(const PiMcpManager *m, const char *full_name) {
    if (!m || !full_name) return NULL;
    for (size_t i = 0; i < m->prompt_count; i++) {
        if (strcmp(m->prompts[i].full_name, full_name) == 0) return &m->prompts[i];
    }
    return NULL;
}

char *pi_mcp_get_prompt(PiMcpManager *m, const char *full_name, const char *args_json, bool *is_error) {
    if (is_error) *is_error = false;
    const PiMcpPrompt *pr = pi_mcp_find_prompt(m, full_name);
    if (!pr) {
        if (is_error) *is_error = true;
        return pi_strdup("MCP prompt not found");
    }
    PiMcpServer *s = &m->servers[pr->server_idx];
    if (!s->connected) {
        if (is_error) *is_error = true;
        return pi_strdup("MCP server not connected");
    }
    StrBuf params;
    sb_init(&params);
    sb_puts(&params, "{\"name\":");
    json_write_escaped(&params, pr->raw_name);
    if (args_json && args_json[0]) {
        sb_puts(&params, ",\"arguments\":");
        sb_puts(&params, args_json);
    }
    sb_putc(&params, '}');
    char *err = NULL;
    char *resp = mcp_rpc_call(s, "prompts/get", params.data, false, &err);
    sb_free(&params);
    if (!resp) {
        if (is_error) *is_error = true;
        return err ? err : pi_strdup("MCP prompts/get failed");
    }
    char jerr[128];
    JsonVal *root = json_parse(resp, jerr, sizeof(jerr));
    free(resp);
    if (!root) {
        if (is_error) *is_error = true;
        return pi_strdup("invalid JSON response from MCP server");
    }
    JsonVal *rpc_err = json_obj_get(root, "error");
    if (rpc_err) {
        if (is_error) *is_error = true;
        char *msg = pi_strdup(json_get_str(rpc_err, "message", "MCP error"));
        json_free(root);
        return msg;
    }
    StrBuf out;
    sb_init(&out);
    JsonVal *res = json_obj_get(root, "result");
    JsonVal *msgs = json_obj_get(res, "messages");
    size_t ml = json_arr_len(msgs);
    for (size_t i = 0; i < ml; i++) {
        JsonVal *msg = json_arr_get(msgs, i);
        JsonVal *content = json_obj_get(msg, "content");
        const char *txt = json_get_str(content, "text", NULL);
        if (txt) {
            if (out.len > 0) sb_puts(&out, "\n\n");
            sb_puts(&out, txt);
        }
    }
    if (out.len == 0 && res) json_stringify(res, &out);
    json_free(root);
    return sb_take(&out);
}

char *pi_mcp_format_status(const PiMcpManager *m) {
    StrBuf sb;
    sb_init(&sb);
    if (!m || m->server_count == 0) {
        sb_puts(&sb, "No MCP servers configured. Add one with: pi mcp add <name> -- <cmd> [args]");
        return sb_take(&sb);
    }
    sb_printf(&sb, "MCP servers (%zu):\n", m->server_count);
    for (size_t i = 0; i < m->server_count; i++) {
        const PiMcpServer *s = &m->servers[i];
        size_t tcnt = 0, rcnt = 0, pcnt = 0;
        for (size_t k = 0; k < m->tool_count; k++) if (m->tools[k].server_idx == i) tcnt++;
        for (size_t k = 0; k < m->resource_count; k++) if (m->resources[k].server_idx == i) rcnt++;
        for (size_t k = 0; k < m->prompt_count; k++) if (m->prompts[k].server_idx == i) pcnt++;
        sb_printf(&sb, "  - %-16s [%s] %s (%zu tools, %zu resources, %zu prompts)",
            s->name, s->is_http ? "http" : "stdio",
            s->connected ? "connected" : "error", tcnt, rcnt, pcnt);
        if (!s->connected && s->last_error) sb_printf(&sb, ": %s", s->last_error);
        sb_putc(&sb, '\n');
    }
    return sb_take(&sb);
}

/* ---------- CLI: pi mcp <add|remove|list> ---------- */

static JsonVal *read_json_obj_or_empty(const char *path) {
    size_t len = 0;
    char *raw = pi_read_file(path, &len);
    if (raw) {
        char jerr[128];
        JsonVal *v = json_parse(raw, jerr, sizeof(jerr));
        free(raw);
        if (v && v->type == JSON_OBJ) return v;
        json_free(v);
    }
    char jerr[64];
    return json_parse("{\"mcpServers\":{}}", jerr, sizeof(jerr));
}

static bool write_json_file(const char *path, const JsonVal *root) {
    char *dir = pi_strdup(path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        pi_mkdir_p(dir);
    }
    free(dir);
    StrBuf sb;
    sb_init(&sb);
    json_stringify(root, &sb);
    sb_putc(&sb, '\n');
    bool ok = pi_write_file(path, sb.data, sb.len);
    sb_free(&sb);
    return ok;
}

static void print_mcp_usage(void) {
    puts(
        "Usage:\n"
        "  pi mcp list\n"
        "  pi mcp add <name> [-l] [--env K=V] [--header 'K: V'] (--url <url> | -- <command> [args...])\n"
        "  pi mcp auth <name> <bearer-token-or-${ENV}> [-l]\n"
        "  pi mcp remove <name> [-l]"
    );
}

int pi_mcp_cli(int argc, char **argv, const char *cwd) {
    const char *sub = (argc >= 3) ? argv[2] : "list";
    if (strcmp(sub, "list") == 0) {
        char *gpath = extract_config_path(cwd, false);
        char *lpath = extract_config_path(cwd, true);
        int found = 0;
        const char *paths[2] = { gpath, lpath };
        const char *labels[2] = { "global", "local" };
        for (int p = 0; p < 2; p++) {
            size_t len = 0;
            char *raw = pi_read_file(paths[p], &len);
            if (!raw) continue;
            char jerr[128];
            JsonVal *root = json_parse(raw, jerr, sizeof(jerr));
            free(raw);
            JsonVal *srvs = json_obj_get(root, "mcpServers");
            if (srvs && srvs->type == JSON_OBJ) {
                for (size_t i = 0; i < srvs->obj_len; i++) {
                    const char *name = srvs->obj_pairs[i].key;
                    JsonVal *cfg = srvs->obj_pairs[i].val;
                    const char *url = json_get_str(cfg, "url", NULL);
                    const char *cmd = json_get_str(cfg, "command", NULL);
                    printf("  %-16s [%s] %s\n", name, labels[p], url ? url : (cmd ? cmd : "(invalid)"));
                    found++;
                }
            }
            json_free(root);
        }
        if (found == 0) printf("No MCP servers configured.\n");
        free(gpath);
        free(lpath);
        return 0;
    }

    if (strcmp(sub, "auth") == 0) {
        if (argc < 5) { print_mcp_usage(); return 1; }
        const char *name = argv[3];
        const char *token = argv[4];
        bool local = false;
        for (int i = 5; i < argc; i++) if (strcmp(argv[i], "-l") == 0) local = true;
        char *path = extract_config_path(cwd, local);
        JsonVal *root = read_json_obj_or_empty(path);
        JsonVal *srvs = json_obj_get(root, "mcpServers");
        bool updated = false;
        StrBuf out; sb_init(&out);
        sb_puts(&out, "{\"mcpServers\":{");
        int wrote = 0;
        if (srvs && srvs->type == JSON_OBJ) {
            for (size_t i = 0; i < srvs->obj_len; i++) {
                const char *k = srvs->obj_pairs[i].key;
                JsonVal *v = srvs->obj_pairs[i].val;
                if (wrote++) sb_putc(&out, ',');
                json_write_escaped(&out, k);
                sb_putc(&out, ':');
                if (strcmp(k, name) == 0 && v && v->type == JSON_OBJ) {
                    sb_putc(&out, '{');
                    int fw = 0;
                    for (size_t j = 0; j < v->obj_len; j++) {
                        if (strcmp(v->obj_pairs[j].key, "authToken") == 0) continue;
                        if (fw++) sb_putc(&out, ',');
                        json_write_escaped(&out, v->obj_pairs[j].key);
                        sb_putc(&out, ':');
                        json_stringify(v->obj_pairs[j].val, &out);
                    }
                    if (fw++) sb_putc(&out, ',');
                    sb_puts(&out, "\"authToken\":");
                    json_write_escaped(&out, token);
                    sb_putc(&out, '}');
                    updated = true;
                } else {
                    json_stringify(v, &out);
                }
            }
        }
        sb_puts(&out, "}}\n");
        json_free(root);
        if (!updated) {
            sb_free(&out);
            free(path);
            fprintf(stderr, "MCP server '%s' not found\n", name);
            return 1;
        }
        bool ok = pi_write_file(path, out.data, out.len);
        sb_free(&out);
        if (ok) printf("Updated bearer auth token for MCP server '%s' in %s\n", name, path);
        free(path);
        return ok ? 0 : 1;
    }

    if (strcmp(sub, "remove") == 0) {
        if (argc < 4) { print_mcp_usage(); return 1; }
        const char *name = argv[3];
        bool local = false;
        for (int i = 4; i < argc; i++) if (strcmp(argv[i], "-l") == 0) local = true;
        char *path = extract_config_path(cwd, local);
        JsonVal *root = read_json_obj_or_empty(path);
        JsonVal *srvs = json_obj_get(root, "mcpServers");
        bool removed = false;
        if (srvs && srvs->type == JSON_OBJ) {
            for (size_t i = 0; i < srvs->obj_len; i++) {
                if (strcmp(srvs->obj_pairs[i].key, name) == 0) {
                    free(srvs->obj_pairs[i].key);
                    json_free(srvs->obj_pairs[i].val);
                    srvs->obj_len--;
                    for (size_t k = i; k < srvs->obj_len; k++) srvs->obj_pairs[k] = srvs->obj_pairs[k + 1];
                    removed = true;
                    break;
                }
            }
        }
        bool ok = write_json_file(path, root);
        json_free(root);
        free(path);
        if (!removed) {
            fprintf(stderr, "MCP server '%s' not found\n", name);
            return 1;
        }
        printf("Removed MCP server '%s'\n", name);
        return ok ? 0 : 1;
    }

    if (strcmp(sub, "add") == 0) {
        if (argc < 4) { print_mcp_usage(); return 1; }
        const char *name = argv[3];
        bool local = false;
        const char *url = NULL;
        const char *envs[16]; size_t env_n = 0;
        const char *hdrs[16]; size_t hdr_n = 0;
        int cmd_start = -1;

        for (int i = 4; i < argc; i++) {
            if (strcmp(argv[i], "-l") == 0) local = true;
            else if (strcmp(argv[i], "--url") == 0 && i + 1 < argc) url = argv[++i];
            else if (strcmp(argv[i], "--env") == 0 && i + 1 < argc && env_n < 16) envs[env_n++] = argv[++i];
            else if (strcmp(argv[i], "--header") == 0 && i + 1 < argc && hdr_n < 16) hdrs[hdr_n++] = argv[++i];
            else if (strcmp(argv[i], "--") == 0) { cmd_start = i + 1; break; }
        }

        if (!url && (cmd_start < 0 || cmd_start >= argc)) {
            print_mcp_usage();
            return 1;
        }

        /* Build new server JSON object string */
        StrBuf entry;
        sb_init(&entry);
        sb_putc(&entry, '{');
        if (url) {
            sb_puts(&entry, "\"url\":");
            json_write_escaped(&entry, url);
            if (hdr_n > 0) {
                sb_puts(&entry, ",\"headers\":{");
                int wrote = 0;
                for (size_t i = 0; i < hdr_n; i++) {
                    const char *col = strchr(hdrs[i], ':');
                    if (!col) continue;
                    char *k = pi_strndup(hdrs[i], (size_t)(col - hdrs[i]));
                    char *v = pi_strdup(col + 1);
                    char *kt = pi_trim_inplace(k);
                    char *vt = pi_trim_inplace(v);
                    if (wrote++) sb_putc(&entry, ',');
                    json_write_escaped(&entry, kt);
                    sb_putc(&entry, ':');
                    json_write_escaped(&entry, vt);
                    free(k);
                    free(v);
                }
                sb_putc(&entry, '}');
            }
        } else {
            sb_puts(&entry, "\"command\":");
            json_write_escaped(&entry, argv[cmd_start]);
            sb_puts(&entry, ",\"args\":[");
            for (int i = cmd_start + 1; i < argc; i++) {
                if (i > cmd_start + 1) sb_putc(&entry, ',');
                json_write_escaped(&entry, argv[i]);
            }
            sb_putc(&entry, ']');
            if (env_n > 0) {
                sb_puts(&entry, ",\"env\":{");
                int wrote = 0;
                for (size_t i = 0; i < env_n; i++) {
                    const char *eq = strchr(envs[i], '=');
                    if (!eq) continue;
                    char *k = pi_strndup(envs[i], (size_t)(eq - envs[i]));
                    if (wrote++) sb_putc(&entry, ',');
                    json_write_escaped(&entry, k);
                    sb_putc(&entry, ':');
                    json_write_escaped(&entry, eq + 1);
                    free(k);
                }
                sb_putc(&entry, '}');
            }
        }
        sb_putc(&entry, '}');

        char *path = extract_config_path(cwd, local);
        JsonVal *root = read_json_obj_or_empty(path);
        StrBuf out;
        sb_init(&out);
        sb_puts(&out, "{\"mcpServers\":{");
        int wrote = 0;
        JsonVal *srvs = json_obj_get(root, "mcpServers");
        if (srvs && srvs->type == JSON_OBJ) {
            for (size_t i = 0; i < srvs->obj_len; i++) {
                if (strcmp(srvs->obj_pairs[i].key, name) == 0) continue;
                if (wrote++) sb_putc(&out, ',');
                json_write_escaped(&out, srvs->obj_pairs[i].key);
                sb_putc(&out, ':');
                json_stringify(srvs->obj_pairs[i].val, &out);
            }
        }
        if (wrote++) sb_putc(&out, ',');
        json_write_escaped(&out, name);
        sb_putc(&out, ':');
        sb_puts(&out, entry.data);
        sb_puts(&out, "}}\n");
        sb_free(&entry);
        json_free(root);

        char *dir = pi_strdup(path);
        char *slash = strrchr(dir, '/');
        if (slash) { *slash = '\0'; pi_mkdir_p(dir); }
        free(dir);
        bool ok = pi_write_file(path, out.data, out.len);
        sb_free(&out);
        if (ok) printf("Added MCP server '%s' in %s\n", name, path);
        else fprintf(stderr, "Failed to write %s\n", path);
        free(path);
        return ok ? 0 : 1;
    }

    print_mcp_usage();
    return 1;
}
