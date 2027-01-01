#include "pi_ext.h"
#include "../include/pi_version.h"
#include "../src/json.h"
#include "../src/str.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define LSP_MAX_SERVERS 4
#define LSP_MAX_DOCS 64
#define LSP_MAX_MSG_BYTES (16U * 1024U * 1024U)
#define LSP_MAX_RX_BYTES  (16U * 1024U * 1024U + 65536U)

typedef struct LspDoc {
    char uri[640];
    int version;
    uint64_t hash;
    size_t size;
    char *diags_text;
    bool has_diags;
} LspDoc;

typedef struct LspServer {
    bool active;
    bool initialized;
    char lang[32];
    char cmd[256];
    char root[PATH_MAX];
    pid_t pid;
    int to_fd;
    int from_fd;
    int err_fd;
    char last_stderr[1024];
    int next_id;
    StrBuf rx;
    LspDoc docs[LSP_MAX_DOCS];
    int doc_count;
} LspServer;

static LspServer g_servers[LSP_MAX_SERVERS];
static const PiExtContext *g_lsp_ctx = NULL;
static char g_lsp_cwd[512] = "";
static char g_last_init_err[1024] = "";
static bool g_lsp_atexit = false;

static void lsp_drain_stderr(LspServer *s) {
    if (!s || s->err_fd < 0) return;
    char buf[512];
    ssize_t n;
    const size_t cap = sizeof(s->last_stderr) - 1;
    while ((n = read(s->err_fd, buf, sizeof(buf))) > 0) {
        size_t cur = strlen(s->last_stderr);
        size_t add = (size_t)n;
        if (add > sizeof(buf)) add = sizeof(buf);
        if (cur + add > cap) {
            size_t keep = cap - add;
            memmove(s->last_stderr, s->last_stderr + (cur - keep), keep);
            memcpy(s->last_stderr + keep, buf, add);
            s->last_stderr[cap] = '\0';
        } else {
            memcpy(s->last_stderr + cur, buf, add);
            s->last_stderr[cur + add] = '\0';
        }
    }
}

static void lsp_tail_lines(const char *src, int max_lines, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!src || !src[0] || max_lines <= 0) return;
    char copy[1024];
    snprintf(copy, sizeof(copy), "%s", src);
    const char *lines[32];
    int lc = 0;
    char *p = copy;
    while (*p && lc < 32) {
        while (*p == '\r' || *p == '\n') p++;
        if (!*p) break;
        char *start = p;
        while (*p && *p != '\r' && *p != '\n') p++;
        char *end = p;
        if (*p) *p++ = '\0';
        while (start < end && isspace((unsigned char)*start)) start++;
        while (end > start && isspace((unsigned char)end[-1])) *--end = '\0';
        if (*start) lines[lc++] = start;
    }
    if (lc == 0) return;
    int first = lc > max_lines ? lc - max_lines : 0;
    size_t pos = 0;
    for (int i = first; i < lc && pos + 4 < cap; i++) {
        if (pos > 0) {
            int w = snprintf(out + pos, cap - pos, " | ");
            if (w > 0) pos += (size_t)w;
        }
        int w = snprintf(out + pos, cap - pos, "%s", lines[i]);
        if (w > 0) pos += (size_t)w;
        if (pos >= cap - 1) break;
    }
    out[cap - 1] = '\0';
}

static bool lsp_dir_has(const char *dir, const char *entry) {
    char *p = pi_path_join(dir, entry);
    if (!p) return false;
    struct stat st;
    bool ok = (stat(p, &st) == 0);
    free(p);
    return ok;
}

static bool lsp_cargo_is_workspace(const char *dir) {
    char *p = pi_path_join(dir, "Cargo.toml");
    if (!p) return false;
    char *raw = pi_read_file(p, NULL);
    free(p);
    if (!raw) return false;
    bool has_ws = false;
    const char *s = raw;
    while (*s) {
        while (*s == ' ' || *s == '\t' || *s == '\r') s++;
        if (strncmp(s, "[workspace]", 11) == 0) {
            char next = s[11];
            if (next == '\0' || next == '\n' || next == '\r' || next == ' ' || next == '\t' || next == '#') {
                has_ws = true;
                break;
            }
        }
        while (*s && *s != '\n') s++;
        if (*s == '\n') s++;
    }
    free(raw);
    return has_ws;
}

bool pi_lsp_find_workspace_root(const char *start_path, const char *lang, char *out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = '\0';
    if (!start_path || !start_path[0]) {
        snprintf(out, cap, ".");
        return false;
    }

    char resolved[PATH_MAX];
    const char *base = realpath(start_path, resolved);
    if (!base) {
        snprintf(resolved, sizeof(resolved), "%s", start_path);
        base = resolved;
    }

    char cur[PATH_MAX];
    snprintf(cur, sizeof(cur), "%s", base);
    struct stat st;
    if (stat(cur, &st) == 0 && !S_ISDIR(st.st_mode)) {
        char *sl = strrchr(cur, '/');
        if (sl) {
            if (sl == cur) sl[1] = '\0';
            else *sl = '\0';
        } else {
            snprintf(cur, sizeof(cur), ".");
        }
    }

    char start_dir[PATH_MAX];
    snprintf(start_dir, sizeof(start_dir), "%s", cur);

    char nearest_cargo[PATH_MAX] = "";
    char outer_ws[PATH_MAX] = "";
    char best[PATH_MAX] = "";

    for (;;) {
        if (lang && strcmp(lang, "rust") == 0) {
            if (lsp_dir_has(cur, "Cargo.toml")) {
                if (!nearest_cargo[0]) snprintf(nearest_cargo, sizeof(nearest_cargo), "%s", cur);
                if (lsp_cargo_is_workspace(cur)) {
                    snprintf(outer_ws, sizeof(outer_ws), "%s", cur);
                }
            }
        } else if (lang && strcmp(lang, "ts_js") == 0) {
            if (!best[0] && (lsp_dir_has(cur, "tsconfig.json") || lsp_dir_has(cur, "jsconfig.json") || lsp_dir_has(cur, "package.json"))) {
                snprintf(best, sizeof(best), "%s", cur);
                break;
            }
        } else if (lang && strcmp(lang, "go") == 0) {
            if (!best[0] && lsp_dir_has(cur, "go.mod")) {
                snprintf(best, sizeof(best), "%s", cur);
                break;
            }
        } else if (lang && strcmp(lang, "c_cpp") == 0) {
            if (!best[0] && (lsp_dir_has(cur, "compile_commands.json") || lsp_dir_has(cur, ".git"))) {
                snprintf(best, sizeof(best), "%s", cur);
                break;
            }
        } else if (lang && strcmp(lang, "python") == 0) {
            if (!best[0] && (lsp_dir_has(cur, "pyproject.toml") || lsp_dir_has(cur, "pyrightconfig.json") || lsp_dir_has(cur, ".git"))) {
                snprintf(best, sizeof(best), "%s", cur);
                break;
            }
        } else {
            if (lsp_dir_has(cur, "Cargo.toml")) {
                if (!nearest_cargo[0]) snprintf(nearest_cargo, sizeof(nearest_cargo), "%s", cur);
                if (lsp_cargo_is_workspace(cur)) snprintf(outer_ws, sizeof(outer_ws), "%s", cur);
            } else if (!best[0] && (lsp_dir_has(cur, ".git") || lsp_dir_has(cur, "tsconfig.json") || lsp_dir_has(cur, "go.mod"))) {
                snprintf(best, sizeof(best), "%s", cur);
            }
        }

        if (strcmp(cur, "/") == 0 || strcmp(cur, ".") == 0) break;
        char *sl = strrchr(cur, '/');
        if (!sl) break;
        if (sl == cur) cur[1] = '\0';
        else *sl = '\0';
    }

    if (outer_ws[0]) snprintf(out, cap, "%s", outer_ws);
    else if (nearest_cargo[0]) snprintf(out, cap, "%s", nearest_cargo);
    else if (best[0]) snprintf(out, cap, "%s", best);
    else snprintf(out, cap, "%s", start_dir);
    return true;
}

static const char *lsp_effective_cwd(void) {
    if (g_lsp_ctx && g_lsp_ctx->cwd && g_lsp_ctx->cwd[0]) return g_lsp_ctx->cwd;
    if (g_lsp_cwd[0]) return g_lsp_cwd;
    return ".";
}

static uint64_t fnv1a_hash(const char *s, size_t n) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= (unsigned char)s[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static char *path_to_uri(const char *abs_path) {
    static const char hex[] = "0123456789ABCDEF";
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, "file://");
    for (const unsigned char *p = (const unsigned char *)(abs_path ? abs_path : ""); *p; p++) {
        unsigned char c = *p;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '/' || c == '-' || c == '_' || c == '.' || c == ':') {
            sb_putc(&sb, (char)c);
        } else {
            sb_putc(&sb, '%');
            sb_putc(&sb, hex[(c >> 4) & 0x0f]);
            sb_putc(&sb, hex[c & 0x0f]);
        }
    }
    return sb_take(&sb);
}

static int lsp_hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static char *uri_to_path(const char *uri) {
    if (!uri) return pi_strdup("");
    const char *p = pi_starts_with(uri, "file://") ? uri + 7 : uri;
    StrBuf sb;
    sb_init(&sb);
    while (*p) {
        if (*p == '%' && p[1] && p[2]) {
            int hi = lsp_hex_val(p[1]);
            int lo = lsp_hex_val(p[2]);
            if (hi >= 0 && lo >= 0) {
                sb_putc(&sb, (char)((hi << 4) | lo));
                p += 3;
                continue;
            }
        }
        sb_putc(&sb, *p++);
    }
    return sb_take(&sb);
}

static bool find_in_path(const char *bin) {
    if (!bin || !bin[0]) return false;
    if (strchr(bin, '/')) return access(bin, X_OK) == 0;
    const char *path_env = getenv("PATH");
    if (!path_env || !path_env[0]) return false;
    char *copy = pi_strdup(path_env);
    char *p = copy;
    bool found = false;
    while (*p) {
        char *colon = strchr(p, ':');
        if (colon) *colon = '\0';
        if (p[0]) {
            char *cand = pi_path_join(p, bin);
            if (access(cand, X_OK) == 0) found = true;
            free(cand);
        }
        if (found || !colon) break;
        p = colon + 1;
    }
    free(copy);
    return found;
}

static const char *file_ext(const char *path) {
    if (!path) return "";
    const char *sl = strrchr(path, '/');
    const char *base = sl ? sl + 1 : path;
    const char *dot = strrchr(base, '.');
    return dot ? dot : "";
}

static const char *ext_to_lang_id(const char *ext) {
    if (pi_strcasecmp(ext, ".c") == 0 || pi_strcasecmp(ext, ".h") == 0) return "c";
    if (pi_strcasecmp(ext, ".cpp") == 0 || pi_strcasecmp(ext, ".cc") == 0 ||
        pi_strcasecmp(ext, ".cxx") == 0 || pi_strcasecmp(ext, ".hpp") == 0) return "cpp";
    if (pi_strcasecmp(ext, ".rs") == 0) return "rust";
    if (pi_strcasecmp(ext, ".ts") == 0) return "typescript";
    if (pi_strcasecmp(ext, ".tsx") == 0) return "typescriptreact";
    if (pi_strcasecmp(ext, ".js") == 0 || pi_strcasecmp(ext, ".mjs") == 0 || pi_strcasecmp(ext, ".cjs") == 0) return "javascript";
    if (pi_strcasecmp(ext, ".jsx") == 0) return "javascriptreact";
    if (pi_strcasecmp(ext, ".go") == 0) return "go";
    if (pi_strcasecmp(ext, ".py") == 0) return "python";
    return "plaintext";
}

static bool resolve_lsp_cmd(const char *ext, const char **out_lang, char *out_cmd, size_t cmd_cap, char *err_buf, size_t err_cap) {
    const char *override = getenv("PI_LSP_CMD");
    if (override && override[0]) {
        *out_lang = "custom";
        snprintf(out_cmd, cmd_cap, "%s", override);
        return true;
    }

    if (pi_strcasecmp(ext, ".c") == 0 || pi_strcasecmp(ext, ".h") == 0 ||
        pi_strcasecmp(ext, ".cpp") == 0 || pi_strcasecmp(ext, ".cc") == 0 ||
        pi_strcasecmp(ext, ".cxx") == 0 || pi_strcasecmp(ext, ".hpp") == 0) {
        *out_lang = "c_cpp";
        if (find_in_path("clangd")) {
            snprintf(out_cmd, cmd_cap, "clangd");
            return true;
        }
        snprintf(err_buf, err_cap, "No LSP server found on PATH for '%s' (tried: clangd). Install it or set PI_LSP_CMD.", ext);
        return false;
    }
    if (pi_strcasecmp(ext, ".rs") == 0) {
        *out_lang = "rust";
        if (find_in_path("rust-analyzer")) {
            snprintf(out_cmd, cmd_cap, "rust-analyzer");
            return true;
        }
        snprintf(err_buf, err_cap, "No LSP server found on PATH for '.rs' (tried: rust-analyzer). Install it or set PI_LSP_CMD.");
        return false;
    }
    if (pi_strcasecmp(ext, ".ts") == 0 || pi_strcasecmp(ext, ".tsx") == 0 ||
        pi_strcasecmp(ext, ".js") == 0 || pi_strcasecmp(ext, ".jsx") == 0 ||
        pi_strcasecmp(ext, ".mjs") == 0 || pi_strcasecmp(ext, ".cjs") == 0) {
        *out_lang = "ts_js";
        if (find_in_path("typescript-language-server")) {
            snprintf(out_cmd, cmd_cap, "typescript-language-server --stdio");
            return true;
        }
        snprintf(err_buf, err_cap, "No LSP server found on PATH for '%s' (tried: typescript-language-server). Install it or set PI_LSP_CMD.", ext);
        return false;
    }
    if (pi_strcasecmp(ext, ".go") == 0) {
        *out_lang = "go";
        if (find_in_path("gopls")) {
            snprintf(out_cmd, cmd_cap, "gopls");
            return true;
        }
        snprintf(err_buf, err_cap, "No LSP server found on PATH for '.go' (tried: gopls). Install it or set PI_LSP_CMD.");
        return false;
    }
    if (pi_strcasecmp(ext, ".py") == 0) {
        *out_lang = "python";
        if (find_in_path("pyright-langserver")) {
            snprintf(out_cmd, cmd_cap, "pyright-langserver --stdio");
            return true;
        }
        if (find_in_path("pylsp")) {
            snprintf(out_cmd, cmd_cap, "pylsp");
            return true;
        }
        snprintf(err_buf, err_cap, "No LSP server found on PATH for '.py' (tried: pyright-langserver, pylsp). Install one or set PI_LSP_CMD.");
        return false;
    }

    snprintf(err_buf, err_cap, "No default LSP server configured for '%s'. Set PI_LSP_CMD to specify one.", ext[0] ? ext : "(no ext)");
    return false;
}

static bool lsp_write_all(int fd, const char *data, size_t len) {
    size_t off = 0;
    int64_t deadline = pi_now_ms() + 3000;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w > 0) {
            off += (size_t)w;
            continue;
        }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (pi_now_ms() >= deadline) return false;
            struct pollfd pf = { .fd = fd, .events = POLLOUT, .revents = 0 };
            (void)poll(&pf, 1, 50);
            continue;
        }
        return false;
    }
    return true;
}

static bool lsp_send_msg(LspServer *s, const char *json_body) {
    if (!s || !s->active || s->to_fd < 0) return false;
    size_t blen = strlen(json_body);
    StrBuf frame;
    sb_init(&frame);
    sb_printf(&frame, "Content-Length: %zu\r\n\r\n", blen);
    sb_putn(&frame, json_body, blen);
    bool ok = lsp_write_all(s->to_fd, frame.data, frame.len);
    sb_free(&frame);
    return ok;
}

static LspDoc *lsp_get_or_add_doc(LspServer *s, const char *uri) {
    for (int i = 0; i < s->doc_count; i++) {
        if (strcmp(s->docs[i].uri, uri) == 0) return &s->docs[i];
    }
    if (s->doc_count >= LSP_MAX_DOCS) {
        free(s->docs[0].diags_text);
        memmove(&s->docs[0], &s->docs[1], (LSP_MAX_DOCS - 1) * sizeof(LspDoc));
        s->doc_count = LSP_MAX_DOCS - 1;
    }
    LspDoc *d = &s->docs[s->doc_count++];
    memset(d, 0, sizeof(*d));
    snprintf(d->uri, sizeof(d->uri), "%s", uri);
    return d;
}

static void lsp_handle_publish_diags(LspServer *s, JsonVal *params) {
    if (!params || params->type != JSON_OBJ) return;
    const char *uri = json_get_str(params, "uri", NULL);
    if (!uri || !uri[0]) return;
    LspDoc *d = lsp_get_or_add_doc(s, uri);
    char *path = uri_to_path(uri);

    JsonVal *diags = json_obj_get(params, "diagnostics");
    StrBuf sb;
    sb_init(&sb);
    size_t n = (diags && diags->type == JSON_ARR) ? json_arr_len(diags) : 0;
    for (size_t i = 0; i < n; i++) {
        JsonVal *it = json_arr_get(diags, i);
        if (!it || it->type != JSON_OBJ) continue;
        int sev = (int)json_get_num(it, "severity", 1);
        const char *sev_s = (sev == 1) ? "error" : (sev == 2) ? "warning" : (sev == 3) ? "info" : "hint";
        const char *msg = json_get_str(it, "message", "");
        JsonVal *range = json_obj_get(it, "range");
        JsonVal *start = range ? json_obj_get(range, "start") : NULL;
        int line = start ? ((int)json_get_num(start, "line", 0) + 1) : 1;
        int col = start ? ((int)json_get_num(start, "character", 0) + 1) : 1;
        sb_printf(&sb, "%s:%d:%d [%s] %s\n", path, line, col, sev_s, msg);
    }
    free(path);
    free(d->diags_text);
    d->diags_text = sb_take(&sb);
    d->has_diags = true;
}

static bool lsp_hdr_is_cl(const char *p) {
    static const char k[] = "content-length:";
    for (int i = 0; k[i]; i++) {
        if (tolower((unsigned char)p[i]) != k[i]) return false;
    }
    return true;
}

static bool lsp_extract_message(LspServer *s, char **out_json) {
    if (!s->rx.data || s->rx.len == 0) return false;
    const char *hdr_end = strstr(s->rx.data, "\r\n\r\n");
    if (!hdr_end) return false;
    size_t hdr_len = (size_t)(hdr_end - s->rx.data);

    size_t content_len = 0;
    bool found_cl = false;
    bool bad_cl = false;
    const char *p = s->rx.data;
    while (p < hdr_end) {
        if ((size_t)(hdr_end - p) >= 15 && lsp_hdr_is_cl(p)) {
            const char *val = p + 15;
            while (val < hdr_end && (*val == ' ' || *val == '\t')) val++;
            if (val >= hdr_end || *val == '-' || !isdigit((unsigned char)*val)) {
                bad_cl = true;
            } else {
                errno = 0;
                char *ep = NULL;
                unsigned long cl = strtoul(val, &ep, 10);
                if (ep == val || errno == ERANGE || cl > LSP_MAX_MSG_BYTES) {
                    bad_cl = true;
                } else {
                    content_len = (size_t)cl;
                    found_cl = true;
                }
            }
            break;
        }
        const char *nl = (const char *)memchr(p, '\n', (size_t)(hdr_end - p));
        if (!nl) break;
        p = nl + 1;
    }
    if (!found_cl || bad_cl) {
        /* Skip malformed or oversized header block without overflowing. */
        size_t drop = hdr_len + 4;
        if (drop >= s->rx.len) {
            sb_reset(&s->rx);
        } else {
            memmove(s->rx.data, s->rx.data + drop, s->rx.len - drop + 1);
            s->rx.len -= drop;
        }
        return false;
    }

    if (hdr_len > SIZE_MAX - 4 || content_len > SIZE_MAX - (hdr_len + 4)) {
        sb_reset(&s->rx);
        return false;
    }
    size_t total = hdr_len + 4 + content_len;
    if (s->rx.len < total) return false;

    *out_json = pi_strndup(s->rx.data + hdr_len + 4, content_len);
    size_t rem = s->rx.len - total;
    if (rem > 0) memmove(s->rx.data, s->rx.data + total, rem);
    s->rx.data[rem] = '\0';
    s->rx.len = rem;
    return true;
}

static void lsp_reply_server_request(LspServer *s, const char *method, JsonVal *jid, JsonVal *params) {
    if (!s || !jid) return;
    StrBuf reply;
    sb_init(&reply);
    sb_puts(&reply, "{\"jsonrpc\":\"2.0\",\"id\":");
    json_stringify(jid, &reply);
    if (method && strcmp(method, "workspace/configuration") == 0) {
        JsonVal *items = params ? json_obj_get(params, "items") : NULL;
        size_t n = (items && items->type == JSON_ARR) ? json_arr_len(items) : 0;
        sb_puts(&reply, ",\"result\":[");
        for (size_t i = 0; i < n; i++) {
            if (i > 0) sb_putc(&reply, ',');
            sb_puts(&reply, "null");
        }
        sb_puts(&reply, "]}");
    } else {
        sb_puts(&reply, ",\"result\":null}");
    }
    (void)lsp_send_msg(s, reply.data);
    sb_free(&reply);
}

static JsonVal *lsp_poll_until(LspServer *s, int want_id, const char *want_diags_uri, int timeout_ms, bool *timed_out) {
    if (timed_out) *timed_out = false;
    int64_t deadline = pi_now_ms() + timeout_ms;
    char buf[8192];

    for (;;) {
        lsp_drain_stderr(s);
        /* Process any buffered messages first. */
        char *msg_json = NULL;
        while (lsp_extract_message(s, &msg_json)) {
            char jerr[128];
            JsonVal *v = json_parse(msg_json, jerr, sizeof(jerr));
            free(msg_json);
            msg_json = NULL;
            if (!v || v->type != JSON_OBJ) {
                json_free(v);
                continue;
            }
            const char *method = json_get_str(v, "method", NULL);
            JsonVal *jid = json_obj_get(v, "id");
            if (method && strcmp(method, "textDocument/publishDiagnostics") == 0) {
                lsp_handle_publish_diags(s, json_obj_get(v, "params"));
                json_free(v);
                if (want_diags_uri) {
                    LspDoc *d = lsp_get_or_add_doc(s, want_diags_uri);
                    if (d->has_diags) return NULL;
                }
                continue;
            }
            if (method && jid && (jid->type == JSON_NUM || jid->type == JSON_STR)) {
                /* Server-to-client request (e.g. client/registerCapability, workspace/configuration). */
                lsp_reply_server_request(s, method, jid, json_obj_get(v, "params"));
                json_free(v);
                continue;
            }
            if (want_id > 0 && jid && jid->type == JSON_NUM && (int)jid->num_val == want_id) {
                return v;
            }
            json_free(v);
        }

        int64_t now = pi_now_ms();
        if (now >= deadline) {
            lsp_drain_stderr(s);
            if (timed_out) *timed_out = true;
            return NULL;
        }
        int wait_ms = (int)(deadline - now);
        if (wait_ms > 100) wait_ms = 100;
        struct pollfd pfds[2];
        int nfds = 0;
        pfds[nfds++] = (struct pollfd){ .fd = s->from_fd, .events = POLLIN, .revents = 0 };
        if (s->err_fd >= 0) {
            pfds[nfds++] = (struct pollfd){ .fd = s->err_fd, .events = POLLIN, .revents = 0 };
        }
        int pr = poll(pfds, (nfds_t)nfds, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return NULL;
        }
        if (pr > 0) {
            if (nfds > 1 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
                lsp_drain_stderr(s);
            }
            if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
                ssize_t n;
                bool got_any = false;
                while ((n = read(s->from_fd, buf, sizeof(buf))) > 0) {
                    if (s->rx.len + (size_t)n > LSP_MAX_RX_BYTES) {
                        sb_reset(&s->rx);
                        return NULL;
                    }
                    sb_putn(&s->rx, buf, (size_t)n);
                    got_any = true;
                }
                if (!got_any && n == 0) {
                    lsp_drain_stderr(s);
                    return NULL; /* EOF */
                }
                if (n == 0) {
                    continue;
                }
            }
        }
    }
}

static void lsp_stop_server(LspServer *s) {
    if (!s || !s->active) return;
    if (s->initialized && s->to_fd >= 0) {
        char body[128];
        snprintf(body, sizeof(body), "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"shutdown\",\"params\":null}", ++s->next_id);
        (void)lsp_send_msg(s, body);
        (void)lsp_send_msg(s, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\",\"params\":null}");
    }
    if (s->to_fd >= 0) { close(s->to_fd); s->to_fd = -1; }
    if (s->from_fd >= 0) { close(s->from_fd); s->from_fd = -1; }
    if (s->err_fd >= 0) { close(s->err_fd); s->err_fd = -1; }
    if (s->pid > 0) {
        int st = 0;
        int64_t end_ms = pi_now_ms() + 300;
        while (pi_now_ms() < end_ms) {
            if (waitpid(s->pid, &st, WNOHANG) != 0) { s->pid = -1; break; }
            struct pollfd pf = { .fd = -1, .events = 0, .revents = 0 };
            (void)poll(&pf, 0, 20);
        }
        if (s->pid > 0) {
            (void)kill(s->pid, SIGTERM);
            int64_t kill_end = pi_now_ms() + 500;
            while (pi_now_ms() < kill_end) {
                if (waitpid(s->pid, &st, WNOHANG) != 0) { s->pid = -1; break; }
                struct pollfd pf = { .fd = -1, .events = 0, .revents = 0 };
                (void)poll(&pf, 0, 20);
            }
            if (s->pid > 0) {
                (void)kill(s->pid, SIGKILL);
                (void)waitpid(s->pid, &st, 0);
                s->pid = -1;
            }
        }
    }
    for (int i = 0; i < s->doc_count; i++) free(s->docs[i].diags_text);
    s->doc_count = 0;
    sb_free(&s->rx);
    memset(s, 0, sizeof(*s));
    s->to_fd = -1;
    s->from_fd = -1;
    s->err_fd = -1;
}

static void lsp_stop_all(void) {
    for (int i = 0; i < LSP_MAX_SERVERS; i++) {
        if (g_servers[i].active) lsp_stop_server(&g_servers[i]);
    }
}

static LspServer *lsp_ensure_server(const char *ext, const char *target_or_cwd, char *err_buf, size_t err_cap) {
    if (!g_lsp_atexit) {
        g_lsp_atexit = true;
        atexit(lsp_stop_all);
    }

    const char *lang = NULL;
    char cmd[256] = {0};
    if (!resolve_lsp_cmd(ext, &lang, cmd, sizeof(cmd), err_buf, err_cap)) return NULL;

    char root[PATH_MAX];
    (void)pi_lsp_find_workspace_root(target_or_cwd, lang, root, sizeof(root));

    for (int i = 0; i < LSP_MAX_SERVERS; i++) {
        if (g_servers[i].active &&
            strcmp(g_servers[i].cmd, cmd) == 0 &&
            strcmp(g_servers[i].root, root) == 0) {
            return &g_servers[i];
        }
    }

    int slot = -1;
    for (int i = 0; i < LSP_MAX_SERVERS; i++) {
        if (!g_servers[i].active) { slot = i; break; }
    }
    if (slot < 0) {
        lsp_stop_server(&g_servers[0]);
        slot = 0;
    }

    /* Split cmd into argv respecting single/double quotes (no shell). */
    char cmd_copy[256];
    snprintf(cmd_copy, sizeof(cmd_copy), "%s", cmd);
    char *argv[17];
    int argc = 0;
    char *p = cmd_copy;
    while (*p && argc < 16) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        char *dst = p;
        char *start = dst;
        while (*p && !isspace((unsigned char)*p)) {
            if (*p == '\'' || *p == '"') {
                char q = *p++;
                while (*p && *p != q) {
                    if (q == '"' && *p == '\\' && (p[1] == '"' || p[1] == '\\')) p++;
                    *dst++ = *p++;
                }
                if (*p == q) p++;
            } else if (*p == '\\' && p[1]) {
                p++;
                *dst++ = *p++;
            } else {
                *dst++ = *p++;
            }
        }
        if (*p) p++;
        *dst = '\0';
        argv[argc++] = start;
    }
    argv[argc] = NULL;
    if (argc == 0) {
        snprintf(err_buf, err_cap, "Empty LSP command.");
        return NULL;
    }

    int in_p[2], out_p[2], err_p[2];
    if (pipe(in_p) != 0) {
        snprintf(err_buf, err_cap, "pipe() failed.");
        return NULL;
    }
    if (pipe(out_p) != 0) {
        close(in_p[0]); close(in_p[1]);
        snprintf(err_buf, err_cap, "pipe() failed.");
        return NULL;
    }
    if (pipe(err_p) != 0) {
        close(in_p[0]); close(in_p[1]);
        close(out_p[0]); close(out_p[1]);
        snprintf(err_buf, err_cap, "pipe() failed.");
        return NULL;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(in_p[0]); close(in_p[1]);
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        snprintf(err_buf, err_cap, "fork() failed.");
        return NULL;
    }

    if (pid == 0) {
        if (setsid() < 0) (void)setpgid(0, 0);
        if (root[0] && chdir(root) != 0) _exit(126);
        dup2(in_p[0], STDIN_FILENO);
        dup2(out_p[1], STDOUT_FILENO);
        dup2(err_p[1], STDERR_FILENO);
        close(in_p[0]); close(in_p[1]);
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        execvp(argv[0], argv);
        _exit(127);
    }

    close(in_p[0]);
    close(out_p[1]);
    close(err_p[1]);
    fcntl(in_p[1], F_SETFL, O_NONBLOCK);
    fcntl(out_p[0], F_SETFL, O_NONBLOCK);
    fcntl(err_p[0], F_SETFL, O_NONBLOCK);

    LspServer *s = &g_servers[slot];
    memset(s, 0, sizeof(*s));
    s->active = true;
    s->pid = pid;
    s->to_fd = in_p[1];
    s->from_fd = out_p[0];
    s->err_fd = err_p[0];
    s->next_id = 0;
    sb_init(&s->rx);
    snprintf(s->lang, sizeof(s->lang), "%s", lang);
    snprintf(s->cmd, sizeof(s->cmd), "%s", cmd);
    snprintf(s->root, sizeof(s->root), "%s", root);

    char *root_uri = path_to_uri(root);
    int init_id = ++s->next_id;
    StrBuf req;
    sb_init(&req);
    sb_printf(&req,
        "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"initialize\",\"params\":{"
        "\"processId\":%ld,"
        "\"clientInfo\":{\"name\":\"pi-c\",\"version\":\"%s\"},"
        "\"rootUri\":",
        init_id, (long)getpid(), PI_VERSION);
    json_write_escaped(&req, root_uri);
    sb_puts(&req, ",\"workspaceFolders\":[{\"uri\":");
    json_write_escaped(&req, root_uri);
    sb_puts(&req,
        ",\"name\":\"workspace\"}],"
        "\"capabilities\":{"
        "\"workspace\":{\"workspaceFolders\":true,\"configuration\":true},"
        "\"textDocument\":{"
        "\"publishDiagnostics\":{},"
        "\"hover\":{\"contentFormat\":[\"markdown\",\"plaintext\"]},"
        "\"definition\":{},"
        "\"references\":{},"
        "\"documentSymbol\":{}"
        "}}}}");
    free(root_uri);
    bool sent = lsp_send_msg(s, req.data);
    sb_free(&req);
    if (!sent) {
        lsp_drain_stderr(s);
        char stail[512];
        lsp_tail_lines(s->last_stderr, 4, stail, sizeof(stail));
        snprintf(err_buf, err_cap, "Failed to send LSP initialize to '%s' (root=%s)%s%s",
            cmd, root, stail[0] ? ": " : ".", stail[0] ? stail : "");
        snprintf(g_last_init_err, sizeof(g_last_init_err), "%s", err_buf);
        lsp_stop_server(s);
        return NULL;
    }

    int init_timeout_ms = 10000;
    const char *env_ito = getenv("PI_LSP_INIT_TIMEOUT_MS");
    if (env_ito && env_ito[0]) {
        int v = atoi(env_ito);
        if (v >= 500 && v <= 60000) init_timeout_ms = v;
    }

    bool to = false;
    JsonVal *resp = lsp_poll_until(s, init_id, NULL, init_timeout_ms, &to);
    if (!resp) {
        /* Briefly allow trailing stderr bytes from an exiting child to arrive. */
        if (!to && s->err_fd >= 0) {
            struct pollfd epf = { .fd = s->err_fd, .events = POLLIN, .revents = 0 };
            (void)poll(&epf, 1, 50);
        }
        lsp_drain_stderr(s);
        char stail[512];
        lsp_tail_lines(s->last_stderr, 5, stail, sizeof(stail));
        snprintf(err_buf, err_cap, "LSP server '%s' %s during initialize (root=%s)%s%s",
            cmd, to ? "timed out" : "exited", root, stail[0] ? ": " : ".", stail[0] ? stail : "");
        snprintf(g_last_init_err, sizeof(g_last_init_err), "%s", err_buf);
        lsp_stop_server(s);
        return NULL;
    }
    json_free(resp);
    (void)lsp_send_msg(s, "{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    s->initialized = true;
    g_last_init_err[0] = '\0';
    return s;
}

static bool lsp_sync_doc(LspServer *s, const char *abs_path, const char *uri, char *err_buf, size_t err_cap) {
    size_t flen = 0;
    char *content = pi_read_file(abs_path, &flen);
    if (!content) {
        snprintf(err_buf, err_cap, "Cannot read file: %s", abs_path);
        return false;
    }
    uint64_t h = fnv1a_hash(content, flen);
    LspDoc *d = lsp_get_or_add_doc(s, uri);
    StrBuf msg;
    sb_init(&msg);
    if (d->version == 0) {
        d->version = 1;
        d->hash = h;
        d->size = flen;
        d->has_diags = false;
        const char *lid = ext_to_lang_id(file_ext(abs_path));
        sb_puts(&msg, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":");
        json_write_escaped(&msg, uri);
        sb_puts(&msg, ",\"languageId\":");
        json_write_escaped(&msg, lid);
        sb_printf(&msg, ",\"version\":%d,\"text\":", d->version);
        json_write_escaped(&msg, content);
        sb_puts(&msg, "}}}");
        (void)lsp_send_msg(s, msg.data);
    } else if (d->hash != h || d->size != flen) {
        d->version++;
        d->hash = h;
        d->size = flen;
        d->has_diags = false;
        sb_puts(&msg, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":");
        json_write_escaped(&msg, uri);
        sb_printf(&msg, ",\"version\":%d},\"contentChanges\":[{\"text\":", d->version);
        json_write_escaped(&msg, content);
        sb_puts(&msg, "}]}}");
        (void)lsp_send_msg(s, msg.data);
    }
    sb_free(&msg);
    free(content);
    return true;
}

static void format_location(StrBuf *out, JsonVal *loc) {
    if (!loc || loc->type != JSON_OBJ) return;
    const char *uri = json_get_str(loc, "uri", NULL);
    JsonVal *range = json_obj_get(loc, "range");
    if (!uri) {
        uri = json_get_str(loc, "targetUri", "");
        range = json_obj_get(loc, "targetSelectionRange");
        if (!range) range = json_obj_get(loc, "targetRange");
    }
    JsonVal *start = range ? json_obj_get(range, "start") : NULL;
    int line = start ? ((int)json_get_num(start, "line", 0) + 1) : 1;
    int col = start ? ((int)json_get_num(start, "character", 0) + 1) : 1;
    char *path = uri_to_path(uri);
    sb_printf(out, "%s:%d:%d\n", path, line, col);
    free(path);
}

static char *format_locations_result(JsonVal *result) {
    StrBuf out;
    sb_init(&out);
    if (!result || result->type == JSON_NULL) {
        sb_puts(&out, "(no results)");
        return sb_take(&out);
    }
    if (result->type == JSON_OBJ) {
        format_location(&out, result);
    } else if (result->type == JSON_ARR) {
        size_t n = json_arr_len(result);
        if (n == 0) {
            sb_puts(&out, "(no results)");
            return sb_take(&out);
        }
        size_t limit = n > 50 ? 50 : n;
        for (size_t i = 0; i < limit; i++) {
            format_location(&out, json_arr_get(result, i));
        }
        if (n > limit) sb_printf(&out, "... (%zu more)\n", n - limit);
    }
    return sb_take(&out);
}

static char *format_hover_result(JsonVal *result) {
    if (!result || result->type == JSON_NULL) return pi_strdup("(no hover info)");
    JsonVal *contents = json_obj_get(result, "contents");
    if (!contents) return pi_strdup("(no hover info)");
    if (contents->type == JSON_STR && contents->str_val) return pi_strdup(contents->str_val);
    if (contents->type == JSON_OBJ) {
        const char *val = json_get_str(contents, "value", "");
        return pi_strdup(val[0] ? val : "(empty hover info)");
    }
    if (contents->type == JSON_ARR) {
        StrBuf out;
        sb_init(&out);
        size_t n = json_arr_len(contents);
        for (size_t i = 0; i < n; i++) {
            JsonVal *it = json_arr_get(contents, i);
            if (it && it->type == JSON_STR && it->str_val) {
                if (out.len > 0) sb_puts(&out, "\n");
                sb_puts(&out, it->str_val);
            } else if (it && it->type == JSON_OBJ) {
                const char *val = json_get_str(it, "value", "");
                if (val[0]) {
                    if (out.len > 0) sb_puts(&out, "\n");
                    sb_puts(&out, val);
                }
            }
        }
        if (out.len == 0) { sb_free(&out); return pi_strdup("(no hover info)"); }
        return sb_take(&out);
    }
    return pi_strdup("(no hover info)");
}

static void format_symbol_tree(StrBuf *out, JsonVal *arr, int depth) {
    size_t n = json_arr_len(arr);
    for (size_t i = 0; i < n && out->len < 32768; i++) {
        JsonVal *it = json_arr_get(arr, i);
        if (!it || it->type != JSON_OBJ) continue;
        const char *name = json_get_str(it, "name", "");
        JsonVal *loc = json_obj_get(it, "location");
        JsonVal *range = loc ? json_obj_get(loc, "range") : json_obj_get(it, "selectionRange");
        if (!range) range = json_obj_get(it, "range");
        JsonVal *start = range ? json_obj_get(range, "start") : NULL;
        int line = start ? ((int)json_get_num(start, "line", 0) + 1) : 0;
        for (int d = 0; d < depth; d++) sb_puts(out, "  ");
        if (loc) {
            char *p = uri_to_path(json_get_str(loc, "uri", ""));
            sb_printf(out, "%s (%s:%d)\n", name, p, line);
            free(p);
        } else if (line > 0) {
            sb_printf(out, "%s (line %d)\n", name, line);
        } else {
            sb_printf(out, "%s\n", name);
        }
        JsonVal *children = json_obj_get(it, "children");
        if (children && children->type == JSON_ARR) {
            format_symbol_tree(out, children, depth + 1);
        }
    }
}

static char *lsp_status_text(void) {
    StrBuf sb;
    sb_init(&sb);
    const char *override = getenv("PI_LSP_CMD");
    if (override && override[0]) {
        sb_printf(&sb, "PI_LSP_CMD override: %s\n", override);
    }
    sb_puts(&sb, "Detected LSP servers on PATH:\n");
    const char *bins[] = { "clangd", "rust-analyzer", "typescript-language-server", "gopls", "pyright-langserver", "pylsp", NULL };
    for (int i = 0; bins[i]; i++) {
        sb_printf(&sb, "  [%c] %s\n", find_in_path(bins[i]) ? 'x' : ' ', bins[i]);
    }
    int active = 0;
    for (int i = 0; i < LSP_MAX_SERVERS; i++) {
        if (g_servers[i].active) {
            if (active == 0) sb_puts(&sb, "Active servers:\n");
            sb_printf(&sb, "  - %s (pid=%ld, root=%s, docs=%d)\n",
                      g_servers[i].cmd, (long)g_servers[i].pid, g_servers[i].root, g_servers[i].doc_count);
            active++;
        }
    }
    if (active == 0) sb_puts(&sb, "Active servers: none (lazy, starts on first call)");
    if (g_last_init_err[0]) {
        sb_printf(&sb, "\nLast init error: %s", g_last_init_err);
    }
    return sb_take(&sb);
}

static char *lsp_execute(const char *args_json, void *userdata, bool *is_error) {
    (void)userdata;
    if (is_error) *is_error = false;
    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) {
        if (is_error) *is_error = true;
        return pi_strdup(jerr);
    }

    const char *action = json_get_str(args, "action", "status");
    const char *path_arg = json_get_str(args, "path", NULL);
    const char *query_arg = json_get_str(args, "query", NULL);
    int line = (int)json_get_num(args, "line", 1);
    int character = (int)json_get_num(args, "character", 1);
    int timeout_ms = (int)json_get_num(args, "timeout_ms", 1500);
    if (line < 1) line = 1;
    if (character < 1) character = 1;
    if (timeout_ms < 100) timeout_ms = 100;
    if (timeout_ms > 10000) timeout_ms = 10000;

    char *act = pi_strdup(action);
    char *rel_path = path_arg ? pi_strdup(path_arg) : NULL;
    char *query = query_arg ? pi_strdup(query_arg) : NULL;
    json_free(args);

    if (strcmp(act, "status") == 0) {
        free(act); free(rel_path); free(query);
        return lsp_status_text();
    }

    const char *cwd = lsp_effective_cwd();
    char *abs_path = (rel_path && rel_path[0]) ? pi_path_resolve(cwd, rel_path) : NULL;
    const char *ext = abs_path ? file_ext(abs_path) : ".c";

    char err_buf[512] = {0};
    LspServer *s = lsp_ensure_server(ext, abs_path ? abs_path : cwd, err_buf, sizeof(err_buf));
    if (!s) {
        free(act); free(rel_path); free(query); free(abs_path);
        if (is_error) *is_error = true;
        return pi_strdup(err_buf[0] ? err_buf : "failed to start LSP server");
    }

    char *uri = abs_path ? path_to_uri(abs_path) : NULL;
    if (abs_path && uri && strcmp(act, "symbols") != 0) {
        if (!lsp_sync_doc(s, abs_path, uri, err_buf, sizeof(err_buf))) {
            free(act); free(rel_path); free(query); free(abs_path); free(uri);
            if (is_error) *is_error = true;
            return pi_strdup(err_buf);
        }
    } else if (abs_path && uri && strcmp(act, "symbols") == 0) {
        if (!lsp_sync_doc(s, abs_path, uri, err_buf, sizeof(err_buf))) {
            free(act); free(rel_path); free(query); free(abs_path); free(uri);
            if (is_error) *is_error = true;
            return pi_strdup(err_buf);
        }
    }

    if (strcmp(act, "diagnostics") == 0) {
        if (!uri) {
            free(act); free(rel_path); free(query); free(abs_path);
            if (is_error) *is_error = true;
            return pi_strdup("lsp diagnostics requires 'path'.");
        }
        bool to = false;
        (void)lsp_poll_until(s, -1, uri, timeout_ms, &to);
        LspDoc *d = lsp_get_or_add_doc(s, uri);
        char *res = (d->has_diags && d->diags_text && d->diags_text[0])
            ? pi_strdup(d->diags_text)
            : pi_strdup("No diagnostics.");
        free(act); free(rel_path); free(query); free(abs_path); free(uri);
        return res;
    }

    int req_id = ++s->next_id;
    StrBuf req;
    sb_init(&req);

    if (strcmp(act, "definition") == 0 || strcmp(act, "references") == 0 || strcmp(act, "hover") == 0) {
        if (!uri) {
            sb_free(&req);
            free(act); free(rel_path); free(query); free(abs_path);
            if (is_error) *is_error = true;
            return pi_strdup("lsp action requires 'path'.");
        }
        const char *method = (strcmp(act, "definition") == 0) ? "textDocument/definition"
                           : (strcmp(act, "references") == 0) ? "textDocument/references"
                           : "textDocument/hover";
        sb_printf(&req, "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"%s\",\"params\":{\"textDocument\":{\"uri\":", req_id, method);
        json_write_escaped(&req, uri);
        sb_printf(&req, "},\"position\":{\"line\":%d,\"character\":%d}", line - 1, character - 1);
        if (strcmp(act, "references") == 0) {
            sb_puts(&req, ",\"context\":{\"includeDeclaration\":true}");
        }
        sb_puts(&req, "}}");
    } else if (strcmp(act, "symbols") == 0) {
        if (uri) {
            sb_printf(&req, "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"textDocument/documentSymbol\",\"params\":{\"textDocument\":{\"uri\":", req_id);
            json_write_escaped(&req, uri);
            sb_puts(&req, "}}}");
        } else {
            sb_printf(&req, "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"workspace/symbol\",\"params\":{\"query\":", req_id);
            json_write_escaped(&req, query ? query : "");
            sb_puts(&req, "}}");
        }
    } else {
        sb_free(&req);
        free(act); free(rel_path); free(query); free(abs_path); free(uri);
        if (is_error) *is_error = true;
        return pi_strdup("unknown lsp action (expected diagnostics|definition|references|hover|symbols|status)");
    }

    bool sent = lsp_send_msg(s, req.data);
    sb_free(&req);
    if (!sent) {
        free(act); free(rel_path); free(query); free(abs_path); free(uri);
        if (is_error) *is_error = true;
        return pi_strdup("Failed to send request to LSP server.");
    }

    bool to = false;
    JsonVal *resp = lsp_poll_until(s, req_id, NULL, timeout_ms, &to);
    free(abs_path);
    free(uri);
    free(rel_path);
    free(query);

    if (!resp) {
        free(act);
        if (is_error) *is_error = true;
        return pi_strdup(to ? "LSP request timed out." : "LSP server closed connection.");
    }

    JsonVal *err_obj = json_obj_get(resp, "error");
    if (err_obj && err_obj->type == JSON_OBJ) {
        const char *em = json_get_str(err_obj, "message", "LSP error");
        char *ret = pi_strdup(em);
        json_free(resp);
        free(act);
        if (is_error) *is_error = true;
        return ret;
    }

    JsonVal *result = json_obj_get(resp, "result");
    char *out_str = NULL;
    if (strcmp(act, "definition") == 0 || strcmp(act, "references") == 0) {
        out_str = format_locations_result(result);
    } else if (strcmp(act, "hover") == 0) {
        out_str = format_hover_result(result);
    } else if (strcmp(act, "symbols") == 0) {
        if (!result || result->type != JSON_ARR || json_arr_len(result) == 0) {
            out_str = pi_strdup("(no symbols)");
        } else {
            StrBuf sb;
            sb_init(&sb);
            format_symbol_tree(&sb, result, 0);
            out_str = sb_take(&sb);
        }
    }
    json_free(resp);
    free(act);
    return out_str ? out_str : pi_strdup("(empty response)");
}

static void lsp_on_session_start(PiExtContext *ctx, void *userdata) {
    (void)userdata;
    g_lsp_ctx = ctx;
    if (ctx && ctx->cwd && ctx->cwd[0]) {
        g_lsp_cwd[0] = '\0';
    }
}

static void lsp_on_session_shutdown(PiExtContext *ctx, void *userdata) {
    (void)ctx; (void)userdata;
    lsp_stop_all();
}

static int lsp_cmd(const char *args, void *userdata) {
    (void)userdata;
    if (args && strcmp(args, "stop") == 0) {
        lsp_stop_all();
        printf("Stopped all LSP servers.\n");
        return 0;
    }
    char *st = lsp_status_text();
    printf("%s\n", st);
    free(st);
    return 0;
}

static bool is_outline_symbol_line(const char *trimmed, const char *ext) {
    if (!trimmed || !trimmed[0]) return false;
    if (trimmed[0] == '/' || trimmed[0] == '*' || trimmed[0] == '#' || trimmed[0] == '}') return false;
    if (ext && (pi_strcasecmp(ext, ".py") == 0)) {
        return pi_starts_with(trimmed, "def ") || pi_starts_with(trimmed, "async def ") ||
               pi_starts_with(trimmed, "class ");
    }
    if (ext && (pi_strcasecmp(ext, ".rs") == 0)) {
        return pi_starts_with(trimmed, "fn ") || pi_starts_with(trimmed, "pub fn ") ||
               pi_starts_with(trimmed, "pub async fn ") || pi_starts_with(trimmed, "async fn ") ||
               pi_starts_with(trimmed, "pub(crate) fn ") || pi_starts_with(trimmed, "struct ") ||
               pi_starts_with(trimmed, "pub struct ") || pi_starts_with(trimmed, "enum ") ||
               pi_starts_with(trimmed, "pub enum ") || pi_starts_with(trimmed, "trait ") ||
               pi_starts_with(trimmed, "pub trait ") || pi_starts_with(trimmed, "impl ") ||
               pi_starts_with(trimmed, "impl<") || pi_starts_with(trimmed, "mod ") ||
               pi_starts_with(trimmed, "pub mod ");
    }
    if (ext && (pi_strcasecmp(ext, ".go") == 0)) {
        return pi_starts_with(trimmed, "func ") ||
               (pi_starts_with(trimmed, "type ") && (strstr(trimmed, " struct") || strstr(trimmed, " interface")));
    }
    if (ext && (pi_strcasecmp(ext, ".ts") == 0 || pi_strcasecmp(ext, ".tsx") == 0 ||
                pi_strcasecmp(ext, ".js") == 0 || pi_strcasecmp(ext, ".jsx") == 0 ||
                pi_strcasecmp(ext, ".mjs") == 0 || pi_strcasecmp(ext, ".cjs") == 0)) {
        return pi_starts_with(trimmed, "function ") || pi_starts_with(trimmed, "async function ") ||
               pi_starts_with(trimmed, "export function ") || pi_starts_with(trimmed, "export async function ") ||
               pi_starts_with(trimmed, "export default function ") || pi_starts_with(trimmed, "class ") ||
               pi_starts_with(trimmed, "export class ") || pi_starts_with(trimmed, "interface ") ||
               pi_starts_with(trimmed, "export interface ") || pi_starts_with(trimmed, "type ") ||
               pi_starts_with(trimmed, "export type ") || pi_starts_with(trimmed, "export const ");
    }
    /* C / C++ / Header / generic fallback */
    if (pi_starts_with(trimmed, "typedef struct") || pi_starts_with(trimmed, "typedef enum") ||
        pi_starts_with(trimmed, "struct ") || pi_starts_with(trimmed, "enum ") ||
        pi_starts_with(trimmed, "class ")) {
        return strchr(trimmed, '{') != NULL || strchr(trimmed, ';') == NULL;
    }
    /* Function definition heuristic: contains '(' and '{' or ends with ')' (multi-line signature), not control flow */
    if (pi_starts_with(trimmed, "if ") || pi_starts_with(trimmed, "if(") ||
        pi_starts_with(trimmed, "for ") || pi_starts_with(trimmed, "for(") ||
        pi_starts_with(trimmed, "while ") || pi_starts_with(trimmed, "while(") ||
        pi_starts_with(trimmed, "switch ") || pi_starts_with(trimmed, "switch(") ||
        pi_starts_with(trimmed, "return ") || pi_starts_with(trimmed, "else")) {
        return false;
    }
    const char *lp = strchr(trimmed, '(');
    if (!lp || lp == trimmed || strchr(trimmed, '=') != NULL) return false;
    size_t len = strlen(trimmed);
    bool has_brace = (strchr(trimmed, '{') != NULL);
    bool has_semi = (strchr(trimmed, ';') != NULL);
    if (!has_semi && (has_brace || (len > 2 && trimmed[len - 1] == ')'))) {
        /* Reject indented calls/expressions: keep top-level definitions */
        return true;
    }
    return false;
}

static char *scan_outline_fallback(const char *abs_path, const char *display_path, bool *is_error) {
    FILE *fp = fopen(abs_path, "r");
    if (!fp) {
        if (is_error) *is_error = true;
        return pi_strdup("read_outline: failed to open file.");
    }
    const char *dot = strrchr(abs_path, '.');
    StrBuf body;
    sb_init(&body);
    char line[1024];
    int lno = 0;
    int syms = 0;
    while (fgets(line, sizeof(line), fp)) {
        lno++;
        if (syms >= 200) continue;
        bool top_level = (line[0] != ' ' && line[0] != '\t');
        const char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        char *tr = pi_strdup(p);
        pi_trim_inplace(tr);
        bool keep = false;
        if (dot && (pi_strcasecmp(dot, ".py") == 0 || pi_strcasecmp(dot, ".rs") == 0 ||
                    pi_strcasecmp(dot, ".ts") == 0 || pi_strcasecmp(dot, ".tsx") == 0 ||
                    pi_strcasecmp(dot, ".js") == 0 || pi_strcasecmp(dot, ".jsx") == 0)) {
            keep = is_outline_symbol_line(tr, dot);
        } else if (top_level) {
            keep = is_outline_symbol_line(tr, dot);
        }
        if (keep) {
            if (strlen(tr) > 120) tr[120] = '\0';
            sb_printf(&body, "L%d: %s\n", lno, tr);
            syms++;
        }
        free(tr);
    }
    fclose(fp);

    StrBuf out;
    sb_init(&out);
    sb_printf(&out, "[outline: %s (%d lines, %d symbols%s)]\n",
        display_path ? display_path : abs_path, lno, syms,
        syms >= 200 ? ", truncated at 200" : "");
    if (body.len > 0) sb_putn(&out, body.data, body.len);
    else sb_puts(&out, "(no top-level symbols detected)\n");
    sb_free(&body);
    return sb_take(&out);
}

static char *read_outline_execute(const char *args_json, void *userdata, bool *is_error) {
    (void)userdata;
    if (is_error) *is_error = false;
    char jerr[128];
    JsonVal *a = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    const char *path = json_get_str(a, "path", NULL);
    if (!path || !path[0]) {
        json_free(a);
        if (is_error) *is_error = true;
        return pi_strdup("read_outline requires 'path'.");
    }
    char *path_copy = pi_strdup(path);
    json_free(a);

    const char *cwd = lsp_effective_cwd();
    char *abs_path = pi_path_resolve(cwd, path_copy);
    if (!abs_path || !pi_file_exists(abs_path) || pi_is_dir(abs_path)) {
        free(abs_path);
        free(path_copy);
        if (is_error) *is_error = true;
        return pi_strdup("read_outline: file not found.");
    }

    const char *ext = file_ext(abs_path);
    char err_buf[512] = {0};
    LspServer *s = lsp_ensure_server(ext, abs_path, err_buf, sizeof(err_buf));
    if (s) {
        char *uri = path_to_uri(abs_path);
        if (uri && lsp_sync_doc(s, abs_path, uri, err_buf, sizeof(err_buf))) {
            int req_id = ++s->next_id;
            StrBuf req;
            sb_init(&req);
            sb_printf(&req, "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"textDocument/documentSymbol\",\"params\":{\"textDocument\":{\"uri\":", req_id);
            json_write_escaped(&req, uri);
            sb_puts(&req, "}}}");
            bool sent = lsp_send_msg(s, req.data);
            sb_free(&req);
            if (sent) {
                bool to = false;
                JsonVal *resp = lsp_poll_until(s, req_id, NULL, 1200, &to);
                JsonVal *result = resp ? json_obj_get(resp, "result") : NULL;
                if (result && result->type == JSON_ARR && json_arr_len(result) > 0) {
                    StrBuf sb;
                    sb_init(&sb);
                    sb_printf(&sb, "[outline (LSP): %s]\n", path_copy);
                    format_symbol_tree(&sb, result, 0);
                    json_free(resp);
                    free(uri);
                    free(abs_path);
                    free(path_copy);
                    return sb_take(&sb);
                }
                json_free(resp);
            }
        }
        free(uri);
    }

    char *out = scan_outline_fallback(abs_path, path_copy, is_error);
    free(abs_path);
    free(path_copy);
    return out;
}

static bool lsp_ident_char(char c) {
    return isalnum((unsigned char)c) || c == '_';
}

static bool lsp_line_has_word(const char *line, const char *sym, size_t slen, int *col_0based) {
    if (!line || !sym || slen == 0) return false;
    const char *p = line;
    while ((p = strstr(p, sym)) != NULL) {
        bool left_ok = (p == line) || !lsp_ident_char(p[-1]);
        bool right_ok = !lsp_ident_char(p[slen]);
        if (left_ok && right_ok) {
            if (col_0based) *col_0based = (int)(p - line);
            return true;
        }
        p += 1;
    }
    return false;
}

static bool lsp_line_looks_like_def(const char *trimmed, const char *sym, size_t slen) {
    if (!trimmed || !sym || slen == 0) return false;
    int col = 0;
    if (!lsp_line_has_word(trimmed, sym, slen, &col)) return false;
    if (pi_starts_with(trimmed, "fn ") || pi_starts_with(trimmed, "pub fn ") ||
        pi_starts_with(trimmed, "pub(crate) fn ") || pi_starts_with(trimmed, "async fn ") ||
        pi_starts_with(trimmed, "struct ") || pi_starts_with(trimmed, "pub struct ") ||
        pi_starts_with(trimmed, "enum ") || pi_starts_with(trimmed, "pub enum ") ||
        pi_starts_with(trimmed, "trait ") || pi_starts_with(trimmed, "pub trait ") ||
        pi_starts_with(trimmed, "type ") || pi_starts_with(trimmed, "pub type ") ||
        pi_starts_with(trimmed, "function ") || pi_starts_with(trimmed, "export function ") ||
        pi_starts_with(trimmed, "async function ") || pi_starts_with(trimmed, "class ") ||
        pi_starts_with(trimmed, "export class ") || pi_starts_with(trimmed, "interface ") ||
        pi_starts_with(trimmed, "export interface ") || pi_starts_with(trimmed, "def ") ||
        pi_starts_with(trimmed, "export const ") || pi_starts_with(trimmed, "typedef ")) {
        return true;
    }
    /* C/C++ top-level function definition heuristic: `<ret> sym(...) {` or ends with `)` */
    if (strchr(trimmed, ';') == NULL && strchr(trimmed, '=') == NULL) {
        const char *after = trimmed + col + slen;
        while (*after == ' ' || *after == '\t') after++;
        if (*after == '(' && (strchr(after, '{') != NULL || trimmed[strlen(trimmed) - 1] == ')')) {
            return true;
        }
    }
    return false;
}

static bool lsp_skip_dir_name(const char *name) {
    return !name || strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
           strcmp(name, ".git") == 0 || strcmp(name, "node_modules") == 0 ||
           strcmp(name, "target") == 0 || strcmp(name, "build") == 0 ||
           strcmp(name, "dist") == 0 || strcmp(name, ".venv") == 0;
}

static bool lsp_is_code_file(const char *name) {
    const char *dot = strrchr(name, '.');
    if (!dot) return false;
    static const char *const kExts[] = {
        ".c", ".h", ".cc", ".cpp", ".hpp", ".rs", ".ts", ".tsx",
        ".js", ".jsx", ".mjs", ".cjs", ".go", ".py", NULL
    };
    for (int i = 0; kExts[i]; i++) {
        if (pi_strcasecmp(dot, kExts[i]) == 0) return true;
    }
    return false;
}

static bool find_symbol_pos_in_file(const char *abs_path, const char *symbol, int *line_1based, int *col_1based) {
    if (!abs_path || !symbol || !symbol[0]) return false;
    FILE *fp = fopen(abs_path, "r");
    if (!fp) return false;
    size_t slen = strlen(symbol);
    char line[1024];
    int lno = 0;
    int first_l = 0, first_c = 0;
    while (fgets(line, sizeof(line), fp)) {
        lno++;
        int col = 0;
        if (!lsp_line_has_word(line, symbol, slen, &col)) continue;
        if (first_l == 0) { first_l = lno; first_c = col + 1; }
        const char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        char *tr = pi_strdup(p);
        pi_trim_inplace(tr);
        bool is_def = lsp_line_looks_like_def(tr, symbol, slen);
        free(tr);
        if (is_def) {
            fclose(fp);
            if (line_1based) *line_1based = lno;
            if (col_1based) *col_1based = col + 1;
            return true;
        }
    }
    fclose(fp);
    if (first_l > 0) {
        if (line_1based) *line_1based = first_l;
        if (col_1based) *col_1based = first_c;
        return true;
    }
    return false;
}

static void scan_symbol_walk(
    const char *root,
    const char *dir,
    const char *symbol,
    size_t slen,
    bool defs_only,
    int depth,
    int *hits,
    int max_hits,
    StrBuf *out
) {
    if (*hits >= max_hits || depth > 16) return;
    DIR *dp = opendir(dir);
    if (!dp) return;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL && *hits < max_hits) {
        if (lsp_skip_dir_name(de->d_name)) continue;
        char *full = pi_path_join(dir, de->d_name);
        if (!full) continue;
        struct stat st;
        if (lstat(full, &st) != 0) { free(full); continue; }
        if (S_ISDIR(st.st_mode)) {
            scan_symbol_walk(root, full, symbol, slen, defs_only, depth + 1, hits, max_hits, out);
        } else if (S_ISREG(st.st_mode) && st.st_size <= 2 * 1024 * 1024 && lsp_is_code_file(de->d_name)) {
            FILE *fp = fopen(full, "r");
            if (fp) {
                char line[1024];
                int lno = 0;
                const char *rel = full;
                size_t rl = strlen(root);
                if (pi_starts_with(full, root) && full[rl] == '/') rel = full + rl + 1;
                while (fgets(line, sizeof(line), fp) && *hits < max_hits) {
                    lno++;
                    int col = 0;
                    if (!lsp_line_has_word(line, symbol, slen, &col)) continue;
                    const char *p = line;
                    while (*p == ' ' || *p == '\t') p++;
                    char *tr = pi_strdup(p);
                    pi_trim_inplace(tr);
                    bool keep = !defs_only || lsp_line_looks_like_def(tr, symbol, slen);
                    if (keep) {
                        if (strlen(tr) > 120) tr[120] = '\0';
                        sb_printf(out, "%s:%d:%d: %s\n", rel, lno, col + 1, tr);
                        (*hits)++;
                    }
                    free(tr);
                }
                fclose(fp);
            }
        }
        free(full);
    }
    closedir(dp);
}

static int collect_git_changed_files(const char *cwd, char files[16][512]) {
    StrBuf esc; sb_init(&esc);
    for (const char *s = cwd ? cwd : "."; *s; s++) {
        if (*s == '\'') sb_puts(&esc, "'\\''");
        else sb_putc(&esc, *s);
    }
    StrBuf cmd; sb_init(&cmd);
    sb_printf(&cmd, "git -C '%s' status --porcelain </dev/null 2>/dev/null", esc.data);
    FILE *fp = popen(cmd.data, "r");
    sb_free(&cmd);
    sb_free(&esc);
    if (!fp) return 0;
    int n = 0;
    char line[640];
    while (n < 16 && fgets(line, sizeof(line), fp)) {
        size_t l = strlen(line);
        while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = '\0';
        if (l < 4) continue;
        const char *p = line + 3;
        const char *arrow = strstr(p, " -> ");
        if (arrow) p = arrow + 4;
        if (!lsp_is_code_file(p)) continue;
        snprintf(files[n++], 512, "%s", p);
    }
    (void)pclose(fp);
    return n;
}

static void lsp_pull_diagnostics_if_empty(LspServer *s, const char *uri, int timeout_ms, StrBuf *out, const char *label) {
    LspDoc *d = lsp_get_or_add_doc(s, uri);
    if (d->has_diags && d->diags_text && d->diags_text[0]) {
        sb_printf(out, "=== %s ===\n%s\n", label, d->diags_text);
        return;
    }
    /* Try LSP 3.17 pull diagnostics */
    int req_id = ++s->next_id;
    StrBuf req; sb_init(&req);
    sb_printf(&req, "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"textDocument/diagnostic\",\"params\":{\"textDocument\":{\"uri\":", req_id);
    json_write_escaped(&req, uri);
    sb_puts(&req, "}}}");
    bool sent = lsp_send_msg(s, req.data);
    sb_free(&req);
    if (!sent) return;
    bool to = false;
    JsonVal *resp = lsp_poll_until(s, req_id, NULL, timeout_ms, &to);
    if (!resp) return;
    JsonVal *result = json_obj_get(resp, "result");
    JsonVal *items = result ? json_obj_get(result, "items") : NULL;
    size_t n = json_arr_len(items);
    if (n > 0) {
        sb_printf(out, "=== %s ===\n", label);
        for (size_t i = 0; i < n && i < 40; i++) {
            JsonVal *it = json_arr_get(items, i);
            int sev = (int)json_get_num(it, "severity", 1);
            const char *sl = sev == 1 ? "error" : (sev == 2 ? "warning" : "info");
            JsonVal *rng = json_obj_get(it, "range");
            JsonVal *st = rng ? json_obj_get(rng, "start") : NULL;
            int ln = (int)json_get_num(st, "line", 0) + 1;
            int ch = (int)json_get_num(st, "character", 0) + 1;
            const char *msg = json_get_str(it, "message", "");
            sb_printf(out, "%s:%d:%d [%s] %s\n", label, ln, ch, sl, msg);
        }
    }
    json_free(resp);
}

static char *lsp_diagnostics_execute(const char *args_json, void *userdata, bool *is_error) {
    (void)userdata;
    if (is_error) *is_error = false;
    char jerr[128];
    JsonVal *a = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    int timeout_ms = (int)json_get_num(a, "timeout_ms", 1500);
    if (timeout_ms < 100) timeout_ms = 100;
    if (timeout_ms > 10000) timeout_ms = 10000;

    char targets[16][512];
    int tcount = 0;
    const char *single = json_get_str(a, "path", NULL);
    JsonVal *arr = json_obj_get(a, "paths");
    if (single && single[0]) {
        snprintf(targets[tcount++], 512, "%s", single);
    } else if (arr && arr->type == JSON_ARR) {
        size_t n = json_arr_len(arr);
        for (size_t i = 0; i < n && tcount < 16; i++) {
            JsonVal *it = json_arr_get(arr, i);
            if (it && it->type == JSON_STR && it->str_val && it->str_val[0]) {
                snprintf(targets[tcount++], 512, "%s", it->str_val);
            }
        }
    }
    json_free(a);

    const char *cwd = lsp_effective_cwd();
    if (tcount == 0) {
        tcount = collect_git_changed_files(cwd, targets);
        if (tcount == 0) return pi_strdup("No modified code files found for diagnostics.");
    }

    StrBuf out; sb_init(&out);
    int servers_started = 0;
    char last_err[512] = {0};
    for (int i = 0; i < tcount; i++) {
        char *abs_path = pi_path_resolve(cwd, targets[i]);
        if (!abs_path || !pi_file_exists(abs_path) || pi_is_dir(abs_path)) {
            free(abs_path);
            continue;
        }
        char err_buf[512] = {0};
        LspServer *s = lsp_ensure_server(file_ext(abs_path), abs_path, err_buf, sizeof(err_buf));
        if (!s) {
            if (err_buf[0]) snprintf(last_err, sizeof(last_err), "%s", err_buf);
            free(abs_path);
            continue;
        }
        servers_started++;
        char *uri = path_to_uri(abs_path);
        if (uri && lsp_sync_doc(s, abs_path, uri, err_buf, sizeof(err_buf))) {
            bool to = false;
            (void)lsp_poll_until(s, -1, uri, timeout_ms, &to);
            lsp_pull_diagnostics_if_empty(s, uri, timeout_ms > 800 ? 800 : timeout_ms, &out, targets[i]);
        }
        free(uri);
        free(abs_path);
    }

    if (servers_started == 0) {
        sb_free(&out);
        if (last_err[0]) {
            StrBuf msg; sb_init(&msg);
            if (strstr(last_err, "timed out") != NULL) {
                sb_printf(&msg, "[auto_diagnostics] LSP server still initializing/indexing (%s); run cargo check or build tool to verify.", last_err);
            } else {
                sb_printf(&msg, "No language server available (%s). Install clangd/rust-analyzer/typescript-language-server/gopls/pyright or set PI_LSP_CMD.", last_err);
            }
            return sb_take(&msg);
        }
        return pi_strdup("No language server available for target file(s).");
    }
    if (out.len == 0) {
        sb_free(&out);
        return pi_strdup("No diagnostics.");
    }
    return sb_take(&out);
}

static char *lsp_nav_execute(const char *act, const char *args_json, bool *is_error) {
    if (is_error) *is_error = false;
    char jerr[128];
    JsonVal *a = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    const char *path = json_get_str(a, "path", NULL);
    const char *symbol = json_get_str(a, "symbol", NULL);
    int line = (int)json_get_num(a, "line", 0);
    int character = (int)json_get_num(a, "character", 0);
    bool inc_decl = json_get_bool(a, "include_declaration", true);
    int timeout_ms = (int)json_get_num(a, "timeout_ms", 1500);
    if (timeout_ms < 100) timeout_ms = 100;
    if (timeout_ms > 10000) timeout_ms = 10000;
    char *path_copy = (path && path[0]) ? pi_strdup(path) : NULL;
    char *sym_copy = (symbol && symbol[0]) ? pi_strdup(symbol) : NULL;
    json_free(a);

    if (!path_copy && !sym_copy) {
        if (is_error) *is_error = true;
        StrBuf em; sb_init(&em);
        sb_printf(&em, "lsp_%s requires 'symbol' or 'path' (+ line/character).", act);
        return sb_take(&em);
    }

    const char *cwd = lsp_effective_cwd();
    char *abs_path = path_copy ? pi_path_resolve(cwd, path_copy) : NULL;
    if (abs_path && sym_copy && line <= 0) {
        (void)find_symbol_pos_in_file(abs_path, sym_copy, &line, &character);
    }

    if (abs_path && pi_file_exists(abs_path) && !pi_is_dir(abs_path) && line > 0) {
        if (character <= 0) character = 1;
        char err_buf[512] = {0};
        LspServer *s = lsp_ensure_server(file_ext(abs_path), abs_path, err_buf, sizeof(err_buf));
        if (s) {
            char *uri = path_to_uri(abs_path);
            if (uri && lsp_sync_doc(s, abs_path, uri, err_buf, sizeof(err_buf))) {
                int req_id = ++s->next_id;
                const char *method = (strcmp(act, "definition") == 0) ? "textDocument/definition" : "textDocument/references";
                StrBuf req; sb_init(&req);
                sb_printf(&req, "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"%s\",\"params\":{\"textDocument\":{\"uri\":", req_id, method);
                json_write_escaped(&req, uri);
                sb_printf(&req, "},\"position\":{\"line\":%d,\"character\":%d}", line - 1, character - 1);
                if (strcmp(act, "references") == 0) {
                    sb_printf(&req, ",\"context\":{\"includeDeclaration\":%s}", inc_decl ? "true" : "false");
                }
                sb_puts(&req, "}}");
                bool sent = lsp_send_msg(s, req.data);
                sb_free(&req);
                if (sent) {
                    bool to = false;
                    JsonVal *resp = lsp_poll_until(s, req_id, NULL, timeout_ms, &to);
                    JsonVal *result = resp ? json_obj_get(resp, "result") : NULL;
                    if (result && result->type != JSON_NULL) {
                        char *formatted = format_locations_result(result);
                        json_free(resp);
                        if (formatted && formatted[0] && strcmp(formatted, "(no results)") != 0) {
                            free(uri); free(abs_path); free(path_copy); free(sym_copy);
                            return formatted;
                        }
                        free(formatted);
                    } else {
                        json_free(resp);
                    }
                }
            }
            free(uri);
        }
    }

    /* Fast project-wide symbol fallback */
    free(abs_path);
    free(path_copy);
    if (sym_copy && sym_copy[0]) {
        bool defs_only = (strcmp(act, "definition") == 0);
        int hits = 0;
        int max_hits = defs_only ? 20 : 60;
        StrBuf body; sb_init(&body);
        scan_symbol_walk(cwd, cwd, sym_copy, strlen(sym_copy), defs_only, 0, &hits, max_hits, &body);
        StrBuf out; sb_init(&out);
        if (hits == 0) {
            sb_printf(&out, "No %s found for symbol '%s'.", defs_only ? "definition" : "references", sym_copy);
        } else {
            sb_printf(&out, "[lsp_%s (local scan): %s (%d hit%s%s)]\n",
                act, sym_copy, hits, hits == 1 ? "" : "s", hits >= max_hits ? ", truncated" : "");
            sb_putn(&out, body.data, body.len);
        }
        sb_free(&body);
        free(sym_copy);
        return sb_take(&out);
    }

    if (is_error) *is_error = true;
    return pi_strdup("No LSP server returned results (pass 'symbol' to enable fast local fallback).");
}

static char *lsp_definition_execute(const char *args_json, void *userdata, bool *is_error) {
    (void)userdata;
    return lsp_nav_execute("definition", args_json, is_error);
}

static char *lsp_references_execute(const char *args_json, void *userdata, bool *is_error) {
    (void)userdata;
    return lsp_nav_execute("references", args_json, is_error);
}

PI_EXTENSION(lsp) {
    api->set_metadata(api, "lsp", "1.0.0", "Lazy LSP client tool (diagnostics, definition, references, hover, symbols) + read_outline");

    PiExtHooks hooks = { 0 };
    hooks.on_session_start = lsp_on_session_start;
    hooks.on_session_shutdown = lsp_on_session_shutdown;
    api->register_hooks(api, &hooks);

    PiExtTool tool = {
        "lsp",
        "Query a language server lazily (diagnostics, definition, references, hover, symbols, status). Supports clangd, rust-analyzer, typescript-language-server, gopls, pyright-langserver, pylsp, or PI_LSP_CMD.",
        "{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\",\"enum\":[\"diagnostics\",\"definition\",\"references\",\"hover\",\"symbols\",\"status\"]},\"path\":{\"type\":\"string\",\"description\":\"File path (relative to cwd or absolute)\"},\"line\":{\"type\":\"integer\",\"description\":\"1-based line number\"},\"character\":{\"type\":\"integer\",\"description\":\"1-based column number\"},\"query\":{\"type\":\"string\",\"description\":\"Symbol query for workspace symbols\"},\"timeout_ms\":{\"type\":\"integer\",\"description\":\"Request timeout in ms (100..10000, default 1500)\"}},\"required\":[\"action\"]}",
        lsp_execute,
        NULL,
        true
    };
    api->register_tool(api, &tool);

    PiExtTool outline_tool = {
        "read_outline",
        "Return a compact outline of functions, structs, classes, and types with 1-based line numbers (uses LSP documentSymbol when available, else fast built-in scanner). Use before reading large files.",
        "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"File path (relative to cwd or absolute)\"}},\"required\":[\"path\"]}",
        read_outline_execute,
        NULL,
        true
    };
    api->register_tool(api, &outline_tool);

    PiExtTool diag_tool = {
        "lsp_diagnostics",
        "Check compile/type errors via LSP for a file, list of files, or auto-detected git-modified files (supports push & pull diagnostics).",
        "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Optional single file path\"},\"paths\":{\"type\":\"array\",\"description\":\"Optional list of file paths\",\"items\":{\"type\":\"string\"}},\"timeout_ms\":{\"type\":\"integer\",\"description\":\"Timeout per file in ms (100..10000, default 1500)\"}}}",
        lsp_diagnostics_execute,
        NULL,
        true
    };
    api->register_tool(api, &diag_tool);

    PiExtTool def_tool = {
        "lsp_definition",
        "Jump to the definition of a symbol (accepts 'symbol' directly, or 'path' + line/character). Falls back to a fast local definition scan when no LSP server is installed.",
        "{\"type\":\"object\",\"properties\":{\"symbol\":{\"type\":\"string\",\"description\":\"Identifier name to locate\"},\"path\":{\"type\":\"string\",\"description\":\"Optional file path\"},\"line\":{\"type\":\"integer\",\"description\":\"Optional 1-based line number\"},\"character\":{\"type\":\"integer\",\"description\":\"Optional 1-based column number\"},\"timeout_ms\":{\"type\":\"integer\",\"description\":\"Timeout in ms (default 1500)\"}}}",
        lsp_definition_execute,
        NULL,
        true
    };
    api->register_tool(api, &def_tool);

    PiExtTool ref_tool = {
        "lsp_references",
        "Find all references to a symbol across the workspace (accepts 'symbol' directly, or 'path' + line/character). Falls back to a fast local identifier scan when no LSP server is installed.",
        "{\"type\":\"object\",\"properties\":{\"symbol\":{\"type\":\"string\",\"description\":\"Identifier name to find references for\"},\"path\":{\"type\":\"string\",\"description\":\"Optional file path\"},\"line\":{\"type\":\"integer\",\"description\":\"Optional 1-based line number\"},\"character\":{\"type\":\"integer\",\"description\":\"Optional 1-based column number\"},\"include_declaration\":{\"type\":\"boolean\",\"description\":\"Include declaration (default true)\"},\"timeout_ms\":{\"type\":\"integer\",\"description\":\"Timeout in ms (default 1500)\"}}}",
        lsp_references_execute,
        NULL,
        true
    };
    api->register_tool(api, &ref_tool);

    PiExtCommand cmd = { "lsp", "Show LSP status or stop servers (/lsp [status|stop])", lsp_cmd, NULL };
    api->register_command(api, &cmd);
}
