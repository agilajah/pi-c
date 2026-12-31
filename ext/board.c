/* Peer-to-peer message board and atomic task claiming.
 *
 * Storage backend is either a local directory (<board_dir>/board.jsonl plus
 * <board_dir>/claims/<task_id>.json) or a remote Noosfera Relay when
 * PI_BOARD_RELAY_URL is set.
 *
 * Local writes are serialized with flock(2) on <board_dir>/board.lock so that
 * concurrent peers always observe strictly monotonic sequence numbers and no
 * torn JSONL lines.
 */
#include "pi_ext.h"
#include "../src/http.h"
#include "../src/json.h"
#include "../src/str.h"
#include "../src/tools.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define BOARD_VERSION "1.0.0"
#define BOARD_DEFAULT_LIMIT 50
#define BOARD_MAX_LIMIT 500
#define BOARD_DEFAULT_LEASE_SEC 300
#define BOARD_MIN_LEASE_SEC 5
#define BOARD_MAX_LEASE_SEC 86400
#define BOARD_MAX_TASK_ID 128
#define BOARD_MAX_TEXT (256 * 1024)

/* ------------------------------------------------------------------ */
/* Small helpers                                                      */
/* ------------------------------------------------------------------ */

static bool board_is_ident_char(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
}

static bool board_valid_task_id(const char *id) {
    if (!id || !id[0]) return false;
    size_t len = strlen(id);
    if (len > BOARD_MAX_TASK_ID) return false;
    if (strcmp(id, ".") == 0 || strcmp(id, "..") == 0) return false;
    for (size_t i = 0; i < len; i++) {
        if (!board_is_ident_char((unsigned char)id[i])) return false;
    }
    return true;
}

static const char *board_env(const char *name) {
    const char *v = getenv(name);
    return (v && v[0]) ? v : NULL;
}

static const char *board_worker_name(void) {
    const char *w = board_env("PI_SWARM_WORKER");
    return w ? w : "peer";
}

static int64_t board_epoch_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return (int64_t)time(NULL) * 1000;
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

static char *board_err_json(const char *msg, bool *is_error) {
    if (is_error) *is_error = true;
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, "{\"ok\":false,\"error\":");
    json_write_escaped(&sb, msg ? msg : "board error");
    sb_putc(&sb, '}');
    return sb_take(&sb);
}

/* mkdir -p with explicit 0700 permissions on every created component. */
static bool board_mkdir_p(const char *path) {
    if (!path || !path[0]) return false;
    char *tmp = pi_strdup(path);
    if (!tmp) return false;
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';

    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
            free(tmp);
            return false;
        }
        *p = '/';
    }
    bool ok = (mkdir(tmp, 0700) == 0 || errno == EEXIST);
    free(tmp);
    return ok;
}

static bool board_mkdir_dirs(const char *dir) {
    if (!board_mkdir_p(dir)) return false;
    char *claims = pi_path_join(dir, "claims");
    if (!claims) return false;
    bool ok = board_mkdir_p(claims);
    free(claims);
    return ok;
}

/* Resolve the local board directory:
 *   args.board_dir -> PI_BOARD_DIR -> dirname(PI_SWARM_BOARD) -> <cwd>/.pi/board */
static char *board_resolve_dir(const char *arg_dir, const char *cwd) {
    const char *base_cwd = (cwd && cwd[0]) ? cwd : ".";
    if (arg_dir && arg_dir[0]) {
        if (arg_dir[0] == '/') return pi_strdup(arg_dir);
        if (arg_dir[0] == '~' && (arg_dir[1] == '/' || arg_dir[1] == '\0')) {
            char *home = pi_home_dir();
            if (!home) return pi_strdup(arg_dir);
            if (arg_dir[1] == '\0') return home;
            char *joined = pi_path_join(home, arg_dir + 2);
            free(home);
            return joined;
        }
        return pi_path_join(base_cwd, arg_dir);
    }

    const char *env_dir = board_env("PI_BOARD_DIR");
    if (env_dir) return pi_path_resolve(cwd && cwd[0] ? cwd : ".", env_dir);

    const char *env_board = board_env("PI_SWARM_BOARD");
    if (env_board) {
        const char *slash = strrchr(env_board, '/');
        if (slash && slash != env_board) {
            char *parent = pi_strndup(env_board, (size_t)(slash - env_board));
            if (parent) return parent;
        } else if (slash == env_board) {
            return pi_strdup("/");
        }
        /* Bare filename: fall through to the cwd-based default. */
    }

    char *pi_dir = pi_path_join(base_cwd, ".pi");
    if (!pi_dir) return NULL;
    char *dir = pi_path_join(pi_dir, "board");
    free(pi_dir);
    return dir;
}

static const char *board_relay_url(void) {
    return board_env("PI_BOARD_RELAY_URL");
}

static const char *board_relay_token(void) {
    const char *t = board_env("PI_BOARD_RELAY_TOKEN");
    if (t) return t;
    t = board_env("NOOSFERA_BOARD_TOKEN");
    if (t) return t;
    t = board_env("E2B_API_KEY");
    if (t) return t;
    return board_env("NOOSFERA_VAULT_TOKEN");
}

/* Strip trailing slashes from the relay base URL. */
static char *board_relay_base(const char *raw) {
    if (!raw) return NULL;
    char *base = pi_strdup(raw);
    if (!base) return NULL;
    size_t len = strlen(base);
    while (len > 0 && base[len - 1] == '/') base[--len] = '\0';
    return base;
}

/* Build a NULL-terminated header array in out_hdrs (at least 4 slots).
 * Ownership of the strings stays with the caller (they point into auth_hdr
 * or static storage). */
static void board_headers(const char *auth_hdr, const char **out_hdrs) {
    size_t n = 0;
    out_hdrs[n++] = "Content-Type: application/json";
    out_hdrs[n++] = "Accept: application/json";
    if (auth_hdr && auth_hdr[0]) out_hdrs[n++] = auth_hdr;
    out_hdrs[n] = NULL;
}

static volatile sig_atomic_t *board_abort_flag(void *userdata) {
    PiExtRuntime *rt = (PiExtRuntime *)userdata;
    if (rt && rt->ctx.abort_flag) return rt->ctx.abort_flag;
    return NULL;
}

static const char *board_cwd(void *userdata) {
    PiExtRuntime *rt = (PiExtRuntime *)userdata;
    if (rt && rt->ctx.cwd && rt->ctx.cwd[0]) return rt->ctx.cwd;
    return ".";
}

/* ------------------------------------------------------------------ */
/* Locking helpers                                                    */
/* ------------------------------------------------------------------ */

static int board_lock_open(const char *dir, bool exclusive) {
    char *lock_path = pi_path_join(dir, "board.lock");
    if (!lock_path) return -1;
    int fd = open(lock_path, O_RDWR | O_CREAT, 0600);
    free(lock_path);
    if (fd < 0) return -1;
    for (;;) {
        if (flock(fd, exclusive ? LOCK_EX : LOCK_SH) == 0) return fd;
        if (errno == EINTR) continue;
        close(fd);
        return -1;
    }
}

static void board_lock_close(int fd) {
    if (fd < 0) return;
    (void)flock(fd, LOCK_UN);
    close(fd);
}

/* Forward declarations. */
static char *board_tasks_list_json(const char *dir, bool *is_error);

/* ------------------------------------------------------------------ */
/* board.jsonl read/write                                             */
/* ------------------------------------------------------------------ */

/* Count newline-terminated (plus trailing partial) lines in a file. */
static int64_t board_count_lines(int fd) {
    if (lseek(fd, 0, SEEK_SET) < 0) return 0;
    char buf[8192];
    int64_t lines = 0;
    bool prev_nl = true;
    bool any = false;
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        any = true;
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] == '\n') lines++;
        }
        prev_nl = (buf[n - 1] == '\n');
    }
    if (any && !prev_nl) lines++;
    return lines;
}

static bool board_write_all(int fd, const char *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (w == 0) return false;
        off += (size_t)w;
    }
    return true;
}

/* Append one entry under LOCK_EX. Returns the assigned seq, or -1 on failure. */
static int64_t board_append_local(
    const char *dir,
    const char *from,
    const char *to,
    const char *kind,
    const char *task_id,
    const char *text,
    int64_t *out_ts
) {
    if (!board_mkdir_dirs(dir)) return -1;

    char *board_path = pi_path_join(dir, "board.jsonl");
    if (!board_path) return -1;

    int lfd = board_lock_open(dir, true);
    if (lfd < 0) {
        free(board_path);
        return -1;
    }

    int fd = open(board_path, O_RDWR | O_CREAT | O_APPEND, 0600);
    if (fd < 0) {
        board_lock_close(lfd);
        free(board_path);
        return -1;
    }

    int64_t seq = board_count_lines(fd) + 1;
    int64_t ts = board_epoch_ms();
    if (out_ts) *out_ts = ts;

    StrBuf line;
    sb_init(&line);
    sb_printf(&line, "{\"seq\":%lld,\"ts_ms\":%lld,\"from\":", (long long)seq, (long long)ts);
    json_write_escaped(&line, from && from[0] ? from : "peer");
    sb_puts(&line, ",\"to\":");
    json_write_escaped(&line, to && to[0] ? to : "*");
    sb_puts(&line, ",\"kind\":");
    json_write_escaped(&line, kind && kind[0] ? kind : "note");
    sb_puts(&line, ",\"task_id\":");
    json_write_escaped(&line, task_id ? task_id : "");
    sb_puts(&line, ",\"text\":");
    json_write_escaped(&line, text ? text : "");
    sb_puts(&line, "}\n");

    bool ok = board_write_all(fd, line.data, line.len);
    sb_free(&line);
    if (ok) (void)fsync(fd);
    close(fd);
    board_lock_close(lfd);
    free(board_path);
    return ok ? seq : -1;
}

static char *board_read_local_json(
    const char *dir,
    int64_t since_seq,
    int limit,
    const char *kind_filter,
    const char *to_filter,
    bool include_tasks,
    int64_t *out_last_seq
) {
    if (limit <= 0) limit = BOARD_DEFAULT_LIMIT;
    if (limit > BOARD_MAX_LIMIT) limit = BOARD_MAX_LIMIT;

    StrBuf entries;
    sb_init(&entries);
    sb_putc(&entries, '[');

    int64_t last_seq = 0;
    bool has_to_filter = (to_filter && to_filter[0] && strcmp(to_filter, "*") != 0 && strcmp(to_filter, "all") != 0);
    bool has_kind_filter = (kind_filter && kind_filter[0]);

    char *board_path = pi_path_join(dir, "board.jsonl");
    int lfd = board_lock_open(dir, false);
    size_t flen = 0;
    char *raw = board_path ? pi_read_file(board_path, &flen) : NULL;
    if (lfd >= 0) board_lock_close(lfd);
    free(board_path);

    if (raw) {
        char **matches = NULL;
        size_t mcount = 0, mcap = 0;

        char *p = raw;
        while (*p) {
            char *nl = strchr(p, '\n');
            if (nl) *nl = '\0';
            char *line = pi_trim_inplace(p);
            if (line[0] == '{') {
                char jerr[128];
                JsonVal *v = json_parse(line, jerr, sizeof(jerr));
                if (v && v->type == JSON_OBJ) {
                    int64_t seq = (int64_t)json_get_num(v, "seq", 0);
                    if (seq > last_seq) last_seq = seq;
                    const char *e_to = json_get_str(v, "to", "*");
                    const char *e_from = json_get_str(v, "from", "");
                    const char *e_kind = json_get_str(v, "kind", "");
                    bool keep = (seq > since_seq);
                    if (keep && has_kind_filter) keep = (strcmp(e_kind, kind_filter) == 0);
                    if (keep && has_to_filter) {
                        keep = (strcmp(e_to, "*") == 0 || strcmp(e_to, "all") == 0 ||
                                strcmp(e_to, to_filter) == 0 || strcmp(e_from, to_filter) == 0);
                    }
                    if (keep) {
                        if (mcount == mcap) {
                            size_t nc = mcap ? mcap * 2 : 32;
                            char **nm = (char **)realloc(matches, nc * sizeof(char *));
                            if (nm) {
                                matches = nm;
                                mcap = nc;
                            }
                        }
                        if (mcount < mcap) matches[mcount++] = pi_strdup(line);
                    }
                    json_free(v);
                } else if (v) {
                    json_free(v);
                }
            }
            if (!nl) break;
            p = nl + 1;
        }

        size_t start = (mcount > (size_t)limit) ? (mcount - (size_t)limit) : 0;
        for (size_t i = start; i < mcount; i++) {
            if (i > start) sb_putc(&entries, ',');
            sb_puts(&entries, matches[i]);
        }
        for (size_t i = 0; i < mcount; i++) free(matches[i]);
        free(matches);
        free(raw);
    }
    sb_putc(&entries, ']');

    if (out_last_seq) *out_last_seq = last_seq;

    StrBuf out;
    sb_init(&out);
    sb_puts(&out, "{\"ok\":true,\"entries\":");
    sb_putn(&out, entries.data ? entries.data : "[]", entries.len);
    sb_printf(&out, ",\"last_seq\":%lld", (long long)last_seq);
    if (include_tasks) {
        bool terr = false;
        char *tasks = board_tasks_list_json(dir, &terr);
        sb_puts(&out, ",\"tasks\":");
        sb_puts(&out, tasks ? tasks : "[]");
        free(tasks);
    }
    sb_putc(&out, '}');
    sb_free(&entries);
    return sb_take(&out);
}

/* ------------------------------------------------------------------ */
/* Claims                                                             */
/* ------------------------------------------------------------------ */

static char *board_claim_path(const char *dir, const char *task_id) {
    char *claims = pi_path_join(dir, "claims");
    if (!claims) return NULL;
    char *name = pi_strdup(task_id);
    if (!name) {
        free(claims);
        return NULL;
    }
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, name);
    sb_puts(&sb, ".json");
    free(name);
    char *path = pi_path_join(claims, sb.data ? sb.data : "");
    sb_free(&sb);
    free(claims);
    return path;
}

typedef struct BoardClaim {
    bool valid;
    char *task_id;
    char *owner;
    char *status;
    int64_t claimed_at;
    int64_t expires_at;
    int64_t completed_at;
    char *result;
} BoardClaim;

static void board_claim_free(BoardClaim *c) {
    if (!c) return;
    free(c->task_id);
    free(c->owner);
    free(c->status);
    free(c->result);
    memset(c, 0, sizeof(*c));
}

static bool board_claim_read(const char *path, BoardClaim *out) {
    memset(out, 0, sizeof(*out));
    size_t len = 0;
    char *raw = pi_read_file(path, &len);
    if (!raw) return false;
    char jerr[128];
    JsonVal *v = json_parse(raw, jerr, sizeof(jerr));
    free(raw);
    if (!v) return false;
    if (v->type != JSON_OBJ) {
        json_free(v);
        return false;
    }
    out->valid = true;
    out->task_id = pi_strdup(json_get_str(v, "task_id", ""));
    out->owner = pi_strdup(json_get_str(v, "owner", ""));
    out->status = pi_strdup(json_get_str(v, "status", "claimed"));
    out->claimed_at = (int64_t)json_get_num(v, "claimed_at", 0);
    out->expires_at = (int64_t)json_get_num(v, "expires_at", 0);
    out->completed_at = (int64_t)json_get_num(v, "completed_at", 0);
    const char *res = json_get_str(v, "result", NULL);
    out->result = res ? pi_strdup(res) : NULL;
    json_free(v);
    return true;
}

static bool board_claim_write(const char *path, const BoardClaim *c) {
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, "{\"task_id\":");
    json_write_escaped(&sb, c->task_id ? c->task_id : "");
    sb_puts(&sb, ",\"owner\":");
    json_write_escaped(&sb, c->owner ? c->owner : "");
    sb_puts(&sb, ",\"status\":");
    json_write_escaped(&sb, c->status ? c->status : "claimed");
    sb_printf(&sb, ",\"claimed_at\":%lld", (long long)c->claimed_at);
    sb_printf(&sb, ",\"expires_at\":%lld", (long long)c->expires_at);
    if (c->status && strcmp(c->status, "completed") == 0) {
        sb_printf(&sb, ",\"completed_at\":%lld", (long long)c->completed_at);
        sb_puts(&sb, ",\"result\":");
        json_write_escaped(&sb, c->result ? c->result : "");
    }
    sb_puts(&sb, "}\n");

    bool ok = pi_write_file_atomic(path, sb.data ? sb.data : "", sb.len, 0600);
    sb_free(&sb);
    return ok;
}

/* Attempt the atomic O_CREAT|O_EXCL claim. Returns:
 *   1  claimed
 *   0  already exists (errno == EEXIST)
 *  -1  other error */
static int board_claim_try_create(const char *path, const char *task_id, const char *owner, int64_t now, int64_t lease_sec) {
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    if (fd < 0) {
        if (errno == EEXIST) return 0;
        return -1;
    }

    BoardClaim c;
    memset(&c, 0, sizeof(c));
    c.task_id = (char *)task_id;
    c.owner = (char *)owner;
    c.status = (char *)"claimed";
    c.claimed_at = now;
    c.expires_at = now + lease_sec * 1000;

    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, "{\"task_id\":");
    json_write_escaped(&sb, task_id);
    sb_puts(&sb, ",\"owner\":");
    json_write_escaped(&sb, owner);
    sb_puts(&sb, ",\"status\":\"claimed\",\"claimed_at\":");
    sb_printf(&sb, "%lld,\"expires_at\":%lld}\n", (long long)c.claimed_at, (long long)c.expires_at);

    bool ok = board_write_all(fd, sb.data ? sb.data : "", sb.len);
    sb_free(&sb);
    if (ok) (void)fsync(fd);
    close(fd);
    if (!ok) {
        (void)unlink(path);
        return -1;
    }
    return 1;
}

static char *board_tasks_list_json(const char *dir, bool *is_error) {
    if (is_error) *is_error = false;
    StrBuf out;
    sb_init(&out);
    sb_putc(&out, '[');

    char *claims_dir = pi_path_join(dir, "claims");
    if (!claims_dir) {
        sb_putc(&out, ']');
        return sb_take(&out);
    }

    DIR *d = opendir(claims_dir);
    if (!d) {
        free(claims_dir);
        sb_putc(&out, ']');
        return sb_take(&out);
    }

    bool first = true;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const char *name = de->d_name;
        if (name[0] == '.') continue;
        size_t nlen = strlen(name);
        if (nlen < 6 || strcmp(name + nlen - 5, ".json") != 0) continue;

        char *path = pi_path_join(claims_dir, name);
        if (!path) continue;
        BoardClaim c;
        memset(&c, 0, sizeof(c));
        if (board_claim_read(path, &c) && c.valid) {
            if (!first) sb_putc(&out, ',');
            first = false;
            sb_puts(&out, "{\"task_id\":");
            json_write_escaped(&out, c.task_id ? c.task_id : "");
            sb_puts(&out, ",\"owner\":");
            json_write_escaped(&out, c.owner ? c.owner : "");
            sb_puts(&out, ",\"status\":");
            json_write_escaped(&out, c.status ? c.status : "claimed");
            sb_printf(&out, ",\"claimed_at\":%lld", (long long)c.claimed_at);
            sb_printf(&out, ",\"expires_at\":%lld", (long long)c.expires_at);
            if (c.status && strcmp(c.status, "completed") == 0) {
                sb_printf(&out, ",\"completed_at\":%lld", (long long)c.completed_at);
                sb_puts(&out, ",\"result\":");
                json_write_escaped(&out, c.result ? c.result : "");
            }
            sb_putc(&out, '}');
        }
        board_claim_free(&c);
        free(path);
    }
    closedir(d);
    free(claims_dir);

    sb_putc(&out, ']');
    return sb_take(&out);
}

/* ------------------------------------------------------------------ */
/* Remote relay helpers                                               */
/* ------------------------------------------------------------------ */

static char *board_relay_request(
    bool is_post,
    const char *path_suffix,
    const char *body,
    void *userdata,
    bool *is_error
) {
    const char *raw_base = board_relay_url();
    if (!raw_base) return board_err_json("relay URL not configured", is_error);

    char *base = board_relay_base(raw_base);
    if (!base) return board_err_json("out of memory", is_error);

    StrBuf url;
    sb_init(&url);
    sb_puts(&url, base);
    sb_puts(&url, path_suffix ? path_suffix : "");
    free(base);

    char *auth_hdr = NULL;
    const char *token = board_relay_token();
    if (token) {
        StrBuf ah;
        sb_init(&ah);
        sb_puts(&ah, "Authorization: Bearer ");
        sb_puts(&ah, token);
        auth_hdr = sb_take(&ah);
    }

    const char *hdrs[4];
    board_headers(auth_hdr, hdrs);

    StrBuf resp;
    sb_init(&resp);
    StrBuf err;
    sb_init(&err);
    int status = 0;

    bool ok = is_post
        ? http_post_json(url.data, hdrs, body ? body : "{}", &resp, board_abort_flag(userdata), &status, &err)
        : http_get_json(url.data, hdrs, &resp, board_abort_flag(userdata), &status, &err);

    free(auth_hdr);
    sb_free(&url);

    /* A 409 with a JSON body is a structured conflict (e.g. task already claimed),
     * not a transport failure: hand it to the caller to parse. */
    if (status == 409 && resp.len > 0 && resp.data && resp.data[0] == '{') {
        sb_free(&err);
        if (is_error) *is_error = false;
        return sb_take(&resp);
    }

    if (!ok || status < 200 || status >= 300) {
        StrBuf msg;
        sb_init(&msg);
        sb_puts(&msg, "relay request failed");
        if (status > 0) sb_printf(&msg, " (HTTP %d)", status);
        if (err.len > 0) {
            sb_puts(&msg, ": ");
            sb_putn(&msg, err.data, err.len);
        } else if (resp.len > 0) {
            sb_puts(&msg, ": ");
            sb_putn(&msg, resp.data, resp.len < 256 ? resp.len : 256);
        }
        sb_free(&err);
        sb_free(&resp);
        char *out = board_err_json(msg.data ? msg.data : "relay request failed", is_error);
        sb_free(&msg);
        return out;
    }

    sb_free(&err);
    char *out = sb_take(&resp);
    if (!out || !out[0]) {
        free(out);
        return board_err_json("relay returned an empty response", is_error);
    }
    return out;
}

/* ------------------------------------------------------------------ */
/* Tools                                                              */
/* ------------------------------------------------------------------ */

static char *tool_board_post(const char *args_json, void *userdata, bool *is_error) {
    if (is_error) *is_error = false;

    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) return board_err_json(jerr, is_error);

    const char *text = json_get_str(args, "text", NULL);
    if (!text || !text[0]) {
        json_free(args);
        return board_err_json("missing required field 'text'", is_error);
    }
    if (strlen(text) > BOARD_MAX_TEXT) {
        json_free(args);
        return board_err_json("field 'text' is too large", is_error);
    }

    const char *from = json_get_str(args, "from", NULL);
    if (!from || !from[0]) from = board_worker_name();
    const char *to = json_get_str(args, "to", NULL);
    if (!to || !to[0]) to = "*";
    const char *kind = json_get_str(args, "kind", NULL);
    if (!kind || !kind[0]) kind = "note";
    const char *task_id = json_get_str(args, "task_id", "");
    const char *arg_dir = json_get_str(args, "board_dir", NULL);

    if (board_relay_url()) {
        StrBuf body;
        sb_init(&body);
        sb_puts(&body, "{\"from\":");
        json_write_escaped(&body, from);
        sb_puts(&body, ",\"to\":");
        json_write_escaped(&body, to);
        sb_puts(&body, ",\"kind\":");
        json_write_escaped(&body, kind);
        sb_puts(&body, ",\"task_id\":");
        json_write_escaped(&body, task_id ? task_id : "");
        sb_puts(&body, ",\"text\":");
        json_write_escaped(&body, text);
        sb_putc(&body, '}');
        char *out = board_relay_request(true, "/board", body.data, userdata, is_error);
        sb_free(&body);
        json_free(args);
        return out;
    }

    char *dir = board_resolve_dir(arg_dir, board_cwd(userdata));
    if (!dir) {
        json_free(args);
        return board_err_json("out of memory", is_error);
    }

    int64_t ts = 0;
    int64_t seq = board_append_local(dir, from, to, kind, task_id, text, &ts);
    if (seq < 0) {
        free(dir);
        json_free(args);
        return board_err_json("failed to write board entry", is_error);
    }

    char *board_path = pi_path_join(dir, "board.jsonl");
    StrBuf out;
    sb_init(&out);
    sb_printf(&out, "{\"ok\":true,\"seq\":%lld,\"ts_ms\":%lld,\"board_path\":", (long long)seq, (long long)ts);
    json_write_escaped(&out, board_path ? board_path : "");
    sb_putc(&out, '}');

    free(board_path);
    free(dir);
    json_free(args);
    return sb_take(&out);
}

static char *tool_board_read(const char *args_json, void *userdata, bool *is_error) {
    if (is_error) *is_error = false;

    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) return board_err_json(jerr, is_error);

    int64_t since_seq = (int64_t)json_get_num(args, "since_seq", 0);
    if (since_seq < 0) since_seq = 0;
    int limit = (int)json_get_num(args, "limit", BOARD_DEFAULT_LIMIT);
    if (limit <= 0) limit = BOARD_DEFAULT_LIMIT;
    if (limit > BOARD_MAX_LIMIT) limit = BOARD_MAX_LIMIT;
    const char *kind_filter = json_get_str(args, "kind", NULL);
    const char *to_filter = json_get_str(args, "to", NULL);
    bool include_tasks = json_get_bool(args, "include_tasks", false);
    const char *arg_dir = json_get_str(args, "board_dir", NULL);

    if (board_relay_url()) {
        StrBuf suffix;
        sb_init(&suffix);
        sb_printf(&suffix, "/board?since_seq=%lld&limit=%d", (long long)since_seq, limit);
        if (kind_filter && kind_filter[0]) {
            sb_puts(&suffix, "&kind=");
            for (const char *p = kind_filter; *p; p++) {
                unsigned char c = (unsigned char)*p;
                if (board_is_ident_char(c)) sb_putc(&suffix, (char)c);
                else sb_printf(&suffix, "%%%02X", c);
            }
        }
        if (to_filter && to_filter[0]) {
            sb_puts(&suffix, "&to=");
            for (const char *p = to_filter; *p; p++) {
                unsigned char c = (unsigned char)*p;
                if (board_is_ident_char(c)) sb_putc(&suffix, (char)c);
                else sb_printf(&suffix, "%%%02X", c);
            }
        }
        if (include_tasks) sb_puts(&suffix, "&include_tasks=true");
        char *out = board_relay_request(false, suffix.data, NULL, userdata, is_error);
        sb_free(&suffix);
        json_free(args);
        return out;
    }

    char *dir = board_resolve_dir(arg_dir, board_cwd(userdata));
    if (!dir) {
        json_free(args);
        return board_err_json("out of memory", is_error);
    }

    int64_t last_seq = 0;
    char *out = board_read_local_json(dir, since_seq, limit, kind_filter, to_filter, include_tasks, &last_seq);
    free(dir);
    json_free(args);
    if (!out) return board_err_json("failed to read board", is_error);
    return out;
}

/* Serialize a claim into the response shape used when a claim is denied. */
static char *board_claim_conflict_json(const BoardClaim *c) {
    StrBuf out;
    sb_init(&out);
    sb_puts(&out, "{\"ok\":false,\"claimed\":false,\"error\":\"task already claimed or completed\",\"owner\":");
    json_write_escaped(&out, c->owner ? c->owner : "");
    sb_puts(&out, ",\"status\":");
    json_write_escaped(&out, c->status ? c->status : "claimed");
    sb_printf(&out, ",\"expires_at\":%lld}", (long long)c->expires_at);
    return sb_take(&out);
}

static char *board_claim_local(
    const char *dir,
    const char *action,
    const char *task_id,
    const char *owner,
    int64_t lease_sec,
    const char *result,
    bool *is_error
) {
    if (strcmp(action, "list") == 0) {
        char *tasks = board_tasks_list_json(dir, is_error);
        if (!tasks) return board_err_json("failed to list tasks", is_error);
        StrBuf out;
        sb_init(&out);
        sb_puts(&out, "{\"ok\":true,\"tasks\":");
        sb_puts(&out, tasks);
        sb_putc(&out, '}');
        free(tasks);
        return sb_take(&out);
    }

    if (!board_valid_task_id(task_id)) {
        return board_err_json("invalid task_id: only [a-zA-Z0-9_.-] allowed (max 128 chars, no path separators)", is_error);
    }
    if (!board_mkdir_dirs(dir)) return board_err_json("failed to create board directories", is_error);

    char *path = board_claim_path(dir, task_id);
    if (!path) return board_err_json("out of memory", is_error);

    int64_t now = board_epoch_ms();

    if (strcmp(action, "claim") == 0) {
        int rc = board_claim_try_create(path, task_id, owner, now, lease_sec);
        if (rc == 1) {
            StrBuf out;
            sb_init(&out);
            sb_puts(&out, "{\"ok\":true,\"claimed\":true,\"task_id\":");
            json_write_escaped(&out, task_id);
            sb_puts(&out, ",\"owner\":");
            json_write_escaped(&out, owner);
            sb_puts(&out, ",\"status\":\"claimed\"");
            sb_printf(&out, ",\"claimed_at\":%lld,\"expires_at\":%lld}", (long long)now, (long long)(now + lease_sec * 1000));
            free(path);
            return sb_take(&out);
        }
        if (rc < 0) {
            free(path);
            return board_err_json("failed to create claim file", is_error);
        }

        /* EEXIST: inspect the existing claim and steal it if the lease expired. */
        BoardClaim existing;
        memset(&existing, 0, sizeof(existing));
        bool have_existing = board_claim_read(path, &existing);
        bool expired = have_existing && existing.valid &&
                       existing.status && strcmp(existing.status, "claimed") == 0 &&
                       existing.expires_at > 0 && existing.expires_at <= now;
        if (!expired) {
            if (have_existing && existing.valid) {
                char *out = board_claim_conflict_json(&existing);
                board_claim_free(&existing);
                free(path);
                return out;
            }
            board_claim_free(&existing);
            free(path);
            return board_err_json("task already claimed or completed", is_error);
        }
        board_claim_free(&existing);

        /* Take the exclusive lock, re-check expiry, then steal the lease. */
        int lfd = board_lock_open(dir, true);
        if (lfd < 0) {
            free(path);
            return board_err_json("failed to acquire board lock", is_error);
        }
        BoardClaim recheck;
        memset(&recheck, 0, sizeof(recheck));
        bool have_recheck = board_claim_read(path, &recheck);
        bool still_expired = have_recheck && recheck.valid &&
                             recheck.status && strcmp(recheck.status, "claimed") == 0 &&
                             recheck.expires_at > 0 && recheck.expires_at <= now;
        if (!still_expired) {
            char *out = NULL;
            if (have_recheck && recheck.valid) out = board_claim_conflict_json(&recheck);
            board_claim_free(&recheck);
            board_lock_close(lfd);
            free(path);
            if (out) return out;
            return board_err_json("task already claimed or completed", is_error);
        }
        board_claim_free(&recheck);

        (void)unlink(path);
        int rc2 = board_claim_try_create(path, task_id, owner, now, lease_sec);
        board_lock_close(lfd);
        free(path);
        if (rc2 == 1) {
            StrBuf out;
            sb_init(&out);
            sb_puts(&out, "{\"ok\":true,\"claimed\":true,\"task_id\":");
            json_write_escaped(&out, task_id);
            sb_puts(&out, ",\"owner\":");
            json_write_escaped(&out, owner);
            sb_puts(&out, ",\"status\":\"claimed\",\"stolen\":true");
            sb_printf(&out, ",\"claimed_at\":%lld,\"expires_at\":%lld}", (long long)now, (long long)(now + lease_sec * 1000));
            return sb_take(&out);
        }
        return board_err_json("failed to claim expired task", is_error);
    }

    if (strcmp(action, "complete") == 0 || strcmp(action, "release") == 0) {
        int lfd = board_lock_open(dir, true);
        if (lfd < 0) {
            free(path);
            return board_err_json("failed to acquire board lock", is_error);
        }
        BoardClaim c;
        memset(&c, 0, sizeof(c));
        if (!board_claim_read(path, &c) || !c.valid) {
            board_claim_free(&c);
            board_lock_close(lfd);
            free(path);
            StrBuf out;
            sb_init(&out);
            sb_puts(&out, "{\"ok\":false,\"error\":\"task not found\",\"task_id\":");
            json_write_escaped(&out, task_id);
            sb_putc(&out, '}');
            return sb_take(&out);
        }
        if (owner && owner[0] && c.owner && strcmp(c.owner, owner) != 0) {
            StrBuf out;
            sb_init(&out);
            sb_puts(&out, "{\"ok\":false,\"error\":\"owner mismatch\",\"task_id\":");
            json_write_escaped(&out, task_id);
            sb_puts(&out, ",\"owner\":");
            json_write_escaped(&out, c.owner);
            sb_putc(&out, '}');
            board_claim_free(&c);
            board_lock_close(lfd);
            free(path);
            return sb_take(&out);
        }

        if (strcmp(action, "release") == 0) {
            (void)unlink(path);
            board_claim_free(&c);
            board_lock_close(lfd);
            free(path);
            StrBuf out;
            sb_init(&out);
            sb_puts(&out, "{\"ok\":true,\"released\":true,\"task_id\":");
            json_write_escaped(&out, task_id);
            sb_putc(&out, '}');
            return sb_take(&out);
        }

        free(c.status);
        c.status = pi_strdup("completed");
        c.completed_at = now;
        free(c.result);
        c.result = pi_strdup(result ? result : "");
        bool ok = board_claim_write(path, &c);
        int64_t expires_at = c.expires_at;
        board_claim_free(&c);
        board_lock_close(lfd);
        free(path);
        if (!ok) return board_err_json("failed to write completed claim", is_error);

        StrBuf out;
        sb_init(&out);
        sb_puts(&out, "{\"ok\":true,\"completed\":true,\"task_id\":");
        json_write_escaped(&out, task_id);
        sb_puts(&out, ",\"owner\":");
        json_write_escaped(&out, owner && owner[0] ? owner : "");
        sb_puts(&out, ",\"status\":\"completed\"");
        sb_printf(&out, ",\"completed_at\":%lld,\"expires_at\":%lld}", (long long)now, (long long)expires_at);
        return sb_take(&out);
    }

    free(path);
    return board_err_json("unknown action (expected claim|complete|release|list)", is_error);
}

static char *tool_board_claim_task(const char *args_json, void *userdata, bool *is_error) {
    if (is_error) *is_error = false;

    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) return board_err_json(jerr, is_error);

    const char *action = json_get_str(args, "action", "claim");
    if (!action || !action[0]) action = "claim";
    const char *task_id = json_get_str(args, "task_id", "");
    const char *owner = json_get_str(args, "owner", NULL);
    if (!owner || !owner[0]) owner = board_worker_name();
    int lease_sec = (int)json_get_num(args, "lease_sec", BOARD_DEFAULT_LEASE_SEC);
    if (lease_sec < BOARD_MIN_LEASE_SEC) lease_sec = BOARD_MIN_LEASE_SEC;
    if (lease_sec > BOARD_MAX_LEASE_SEC) lease_sec = BOARD_MAX_LEASE_SEC;
    const char *result = json_get_str(args, "result", NULL);
    const char *arg_dir = json_get_str(args, "board_dir", NULL);

    bool known_action = strcmp(action, "claim") == 0 || strcmp(action, "complete") == 0 ||
                        strcmp(action, "release") == 0 || strcmp(action, "list") == 0;
    if (!known_action) {
        json_free(args);
        return board_err_json("unknown action (expected claim|complete|release|list)", is_error);
    }
    if (strcmp(action, "list") != 0 && !board_valid_task_id(task_id)) {
        json_free(args);
        return board_err_json("invalid task_id: only [a-zA-Z0-9_.-] allowed (max 128 chars, no path separators)", is_error);
    }

    if (board_relay_url()) {
        StrBuf body;
        sb_init(&body);
        sb_puts(&body, "{\"action\":");
        json_write_escaped(&body, action);
        sb_puts(&body, ",\"task_id\":");
        json_write_escaped(&body, task_id ? task_id : "");
        sb_puts(&body, ",\"owner\":");
        json_write_escaped(&body, owner);
        sb_printf(&body, ",\"lease_sec\":%d,\"result\":", lease_sec);
        json_write_escaped(&body, result ? result : "");
        sb_putc(&body, '}');
        char *out = board_relay_request(true, "/board/claim", body.data, userdata, is_error);
        sb_free(&body);
        json_free(args);
        return out;
    }

    char *dir = board_resolve_dir(arg_dir, board_cwd(userdata));
    if (!dir) {
        json_free(args);
        return board_err_json("out of memory", is_error);
    }

    char *out = board_claim_local(dir, action, task_id, owner, (int64_t)lease_sec, result, is_error);
    free(dir);
    json_free(args);
    return out;
}

/* ------------------------------------------------------------------ */
/* RPC wrappers                                                       */
/* ------------------------------------------------------------------ */

static char *rpc_board_post(const char *params_json, void *userdata, bool *is_error) {
    return tool_board_post(params_json, userdata, is_error);
}

static char *rpc_board_read(const char *params_json, void *userdata, bool *is_error) {
    return tool_board_read(params_json, userdata, is_error);
}

static char *rpc_board_claim_task(const char *params_json, void *userdata, bool *is_error) {
    return tool_board_claim_task(params_json, userdata, is_error);
}

/* ------------------------------------------------------------------ */
/* Extension entrypoint                                               */
/* ------------------------------------------------------------------ */

PI_EXTENSION(board) {
    api->set_metadata(api, "board", BOARD_VERSION,
        "Peer-to-peer message board and atomic task claiming (local file or Noosfera Relay)");

    void *rt_ud = api->runtime;

    PiExtTool t_post = {
        "board_post",
        "Append a message to the shared peer board. Returns the assigned sequence number.",
        "{\"type\":\"object\",\"properties\":{"
            "\"text\":{\"type\":\"string\",\"description\":\"Message content\"},"
            "\"from\":{\"type\":\"string\",\"description\":\"Sender name (default: $PI_SWARM_WORKER or 'peer')\"},"
            "\"to\":{\"type\":\"string\",\"description\":\"Recipient name or '*' (default '*')\"},"
            "\"kind\":{\"type\":\"string\",\"description\":\"Message kind (note, question, done, blocker, etc.; default 'note')\"},"
            "\"task_id\":{\"type\":\"string\",\"description\":\"Optional task id this message relates to\"},"
            "\"board_dir\":{\"type\":\"string\",\"description\":\"Optional board directory override\"}"
        "},\"required\":[\"text\"]}",
        tool_board_post, rt_ud, false
    };
    api->register_tool(api, &t_post);

    PiExtTool t_read = {
        "board_read",
        "Read entries from the shared peer board, optionally including task claim states.",
        "{\"type\":\"object\",\"properties\":{"
            "\"since_seq\":{\"type\":\"integer\",\"description\":\"Only return entries with seq > since_seq (default 0)\"},"
            "\"limit\":{\"type\":\"integer\",\"description\":\"Max entries to return (default 50, clamped 1-500)\"},"
            "\"kind\":{\"type\":\"string\",\"description\":\"Optional filter by message kind\"},"
            "\"to\":{\"type\":\"string\",\"description\":\"Optional filter matching to==filter, to=='*', or from==filter\"},"
            "\"include_tasks\":{\"type\":\"boolean\",\"description\":\"Include task claim states from the claims directory (default false)\"},"
            "\"board_dir\":{\"type\":\"string\",\"description\":\"Optional board directory override\"}"
        "}}",
        tool_board_read, rt_ud, true
    };
    api->register_tool(api, &t_read);

    PiExtTool t_claim = {
        "board_claim_task",
        "Atomically claim, complete, release, or list peer board tasks with lease-based expiry.",
        "{\"type\":\"object\",\"properties\":{"
            "\"action\":{\"type\":\"string\",\"enum\":[\"claim\",\"complete\",\"release\",\"list\"],\"description\":\"Operation to perform (default 'claim')\"},"
            "\"task_id\":{\"type\":\"string\",\"description\":\"Task identifier, only [a-zA-Z0-9_.-] allowed (required unless action is 'list')\"},"
            "\"owner\":{\"type\":\"string\",\"description\":\"Claim owner (default: $PI_SWARM_WORKER or 'peer')\"},"
            "\"lease_sec\":{\"type\":\"integer\",\"description\":\"Lease duration in seconds (default 300, clamped 5-86400)\"},"
            "\"result\":{\"type\":\"string\",\"description\":\"Optional result text recorded when completing a task\"},"
            "\"board_dir\":{\"type\":\"string\",\"description\":\"Optional board directory override\"}"
        "}}",
        tool_board_claim_task, rt_ud, false
    };
    api->register_tool(api, &t_claim);

    if (api->register_rpc_command) {
        PiExtRpcCommand r1 = { "board_post", "Append a message to the shared peer board", rpc_board_post, rt_ud };
        PiExtRpcCommand r2 = { "board_read", "Read entries from the shared peer board", rpc_board_read, rt_ud };
        PiExtRpcCommand r3 = { "board_claim_task", "Claim, complete, release, or list peer board tasks", rpc_board_claim_task, rt_ud };
        api->register_rpc_command(api, &r1);
        api->register_rpc_command(api, &r2);
        api->register_rpc_command(api, &r3);
    }
}
