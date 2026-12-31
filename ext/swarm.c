#include "pi_ext.h"
#include "../src/json.h"
#include "../src/provider.h"
#include "../src/str.h"
#include "../src/tools.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define SWARM_MAX_WORKERS 32
#define SWARM_DEFAULT_TIMEOUT_MS 300000
#define SWARM_MIN_TIMEOUT_MS 1000
#define SWARM_MAX_TIMEOUT_MS 900000
#define SWARM_OUTPUT_CAP (64 * 1024)
#define SWARM_GIT_CAP (32 * 1024)
#define SWARM_GIT_TIMEOUT_MS 15000

typedef enum SwarmWorkerStatus {
    SWARM_RUNNING = 0,
    SWARM_DONE,
    SWARM_ERROR,
    SWARM_STOPPED
} SwarmWorkerStatus;

typedef struct SwarmWorker {
    bool used;
    char name[32];
    char *role;
    char *brief;
    char *provider;
    char *model;
    char *thinking;
    char *workspace_mode;   /* "worktree" | "inherit" */
    char *worktree_path;
    char *branch;
    char *diff_summary;
    bool no_tools;
    bool worktree_cleaned;
    bool timed_out;
    bool output_truncated;
    int timeout_ms;
    pid_t pid;
    int fd;
    SwarmWorkerStatus status;
    int exit_code;
    int64_t started_ms;
    int64_t finished_ms;
    int64_t deadline_ms;
    StrBuf output;
} SwarmWorker;

typedef struct SwarmState {
    PiExtContext *ctx;
    char *swarm_id;
    char *goal;
    char *repo_root;
    char *swarm_dir;
    char *board_path;
    int64_t created_ms;
    SwarmWorker workers[SWARM_MAX_WORKERS];
    size_t worker_count;
} SwarmState;

static SwarmState g_swarm;

static const char *status_name(SwarmWorkerStatus s) {
    switch (s) {
        case SWARM_RUNNING: return "running";
        case SWARM_DONE:    return "done";
        case SWARM_ERROR:   return "error";
        case SWARM_STOPPED: return "stopped";
    }
    return "unknown";
}

static bool is_valid_worker_name(const char *name) {
    if (!name || !name[0]) return false;
    size_t len = strlen(name);
    if (len > 24) return false;
    if (strcmp(name, "all") == 0 || strcmp(name, "coordinator") == 0) return false;
    unsigned char c0 = (unsigned char)name[0];
    if (!((c0 >= 'a' && c0 <= 'z') || (c0 >= '0' && c0 <= '9'))) return false;
    for (size_t i = 1; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) {
            return false;
        }
    }
    return true;
}

static bool is_thinking_token(const char *s) {
    if (!s || !s[0]) return false;
    return strcmp(s, "off") == 0 || strcmp(s, "minimal") == 0 ||
           strcmp(s, "low") == 0 || strcmp(s, "medium") == 0 ||
           strcmp(s, "high") == 0 || strcmp(s, "xhigh") == 0;
}

static void parse_model_spec(
    const char *spec,
    const char *explicit_prov,
    const char *explicit_think,
    char **out_prov,
    char **out_model,
    char **out_think
) {
    *out_prov = NULL;
    *out_model = NULL;
    *out_think = NULL;

    if (spec && spec[0]) {
        char *copy = pi_strdup(spec);
        char *p = copy;

        /* Extract optional :thinking suffix only if it matches a valid thinking level. */
        char *colon = strrchr(p, ':');
        if (colon && is_thinking_token(colon + 1)) {
            *out_think = pi_strdup(colon + 1);
            *colon = '\0';
        }

        /* Extract optional provider/model split on the first '/' only when no
         * explicit provider is supplied and the prefix is a known provider. */
        bool has_explicit_prov = (explicit_prov && explicit_prov[0]);
        char *slash = has_explicit_prov ? NULL : strchr(p, '/');
        if (slash && slash != p && slash[1] != '\0') {
            char *maybe_prov = pi_strndup(p, (size_t)(slash - p));
            if (pi_provider_is_known(maybe_prov)) {
                *out_prov = maybe_prov;
                *out_model = pi_strdup(slash + 1);
            } else {
                free(maybe_prov);
                *out_model = pi_strdup(p);
            }
        } else if (p[0]) {
            *out_model = pi_strdup(p);
        }
        free(copy);
    }

    if (explicit_prov && explicit_prov[0]) {
        free(*out_prov);
        *out_prov = pi_strdup(explicit_prov);
    }
    if (explicit_think && explicit_think[0]) {
        free(*out_think);
        *out_think = pi_strdup(explicit_think);
    }
}

static void free_worker_fields(SwarmWorker *w) {
    free(w->role);
    free(w->brief);
    free(w->provider);
    free(w->model);
    free(w->thinking);
    free(w->workspace_mode);
    free(w->worktree_path);
    free(w->branch);
    free(w->diff_summary);
    sb_free(&w->output);
    memset(w, 0, sizeof(*w));
    w->fd = -1;
    w->pid = -1;
}

static void kill_and_reap_group(pid_t pid) {
    if (pid <= 0) return;
    if (kill(-pid, SIGKILL) != 0 && errno == ESRCH) {
        (void)kill(pid, SIGKILL);
    }
    int wst = 0;
    int64_t end_ms = pi_now_ms() + 1000;
    while (pi_now_ms() < end_ms) {
        pid_t r = waitpid(pid, &wst, WNOHANG);
        if (r == pid || r < 0) return;
        struct pollfd p;
        p.fd = -1;
        p.events = 0;
        p.revents = 0;
        (void)poll(&p, 0, 20);
    }
    (void)kill(pid, SIGKILL);
    (void)waitpid(pid, &wst, WNOHANG);
}

static void swarm_reset_state(void) {
    for (size_t i = 0; i < g_swarm.worker_count; i++) {
        SwarmWorker *w = &g_swarm.workers[i];
        if (w->status == SWARM_RUNNING && w->pid > 0) {
            kill_and_reap_group(w->pid);
        }
        if (w->fd >= 0) {
            close(w->fd);
            w->fd = -1;
        }
        free_worker_fields(w);
    }
    free(g_swarm.swarm_id);
    free(g_swarm.goal);
    free(g_swarm.repo_root);
    free(g_swarm.swarm_dir);
    free(g_swarm.board_path);
    memset(&g_swarm, 0, sizeof(g_swarm));
}

static PiExtContext *resolve_ctx(void *userdata) {
    PiExtRuntime *rt = (PiExtRuntime *)userdata;
    if (rt) return &rt->ctx;
    return g_swarm.ctx;
}

static const char *resolve_cwd(void *userdata) {
    PiExtContext *ctx = resolve_ctx(userdata);
    if (ctx && ctx->cwd && ctx->cwd[0]) return ctx->cwd;
    return ".";
}

static int swarm_depth_env(void) {
    const char *d = getenv("PI_SWARM_DEPTH");
    if (!d || !d[0]) return 0;
    int v = atoi(d);
    return v < 0 ? 0 : v;
}

static const char *swarm_worker_env(void) {
    const char *w = getenv("PI_SWARM_WORKER");
    return (w && w[0]) ? w : NULL;
}

static const char *swarm_board_env(void) {
    const char *b = getenv("PI_SWARM_BOARD");
    return (b && b[0]) ? b : NULL;
}

static const char *swarm_id_env(void) {
    const char *id = getenv("PI_SWARM_ID");
    return (id && id[0]) ? id : NULL;
}

static char *resolve_self_bin(void) {
    const char *env = getenv("PI_SELF_BIN");
    if (env && env[0]) return pi_strdup(env);
    return pi_strdup("pi-c");
}

static void append_output_capped(SwarmWorker *w, const char *buf, size_t n) {
    if (!w || !buf || n == 0) return;
    if (w->output.len + n <= SWARM_OUTPUT_CAP) {
        sb_putn(&w->output, buf, n);
        return;
    }
    w->output_truncated = true;
    if (n >= SWARM_OUTPUT_CAP) {
        sb_reset(&w->output);
        sb_putn(&w->output, buf + (n - SWARM_OUTPUT_CAP), SWARM_OUTPUT_CAP);
        return;
    }
    size_t drop = (w->output.len + n) - SWARM_OUTPUT_CAP;
    if (drop >= w->output.len) {
        sb_reset(&w->output);
    } else {
        size_t keep = w->output.len - drop;
        memmove(w->output.data, w->output.data + drop, keep);
        w->output.len = keep;
        w->output.data[keep] = '\0';
    }
    sb_putn(&w->output, buf, n);
}

static void drain_worker_fd(SwarmWorker *w) {
    if (!w || w->fd < 0) return;
    char buf[4096];
    for (;;) {
        ssize_t n = read(w->fd, buf, sizeof(buf));
        if (n > 0) {
            append_output_capped(w, buf, (size_t)n);
        } else if (n == 0) {
            break;
        } else {
            if (errno == EINTR) continue;
            break;
        }
    }
}

static int run_git_argv(const char *cwd, char *const argv[], StrBuf *out, int timeout_ms) {
    if (timeout_ms <= 0) timeout_ms = SWARM_GIT_TIMEOUT_MS;
    int pfd[2];
    if (pipe(pfd) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        (void)setpgid(0, 0);
        if (cwd && cwd[0]) {
            if (chdir(cwd) != 0) _exit(127);
        }
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
            close(devnull);
        }
        (void)dup2(pfd[1], STDOUT_FILENO);
        (void)dup2(pfd[1], STDERR_FILENO);
        close(pfd[0]);
        close(pfd[1]);
        execvp("git", argv);
        _exit(127);
    }

    (void)setpgid(pid, pid);
    close(pfd[1]);
    int fl = fcntl(pfd[0], F_GETFL, 0);
    if (fl >= 0) (void)fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);

    int64_t deadline = pi_now_ms() + timeout_ms;
    bool eof = false;
    bool timed_out = false;
    int status = -1;
    bool reaped = false;
    char buf[4096];

    while (!eof || !reaped) {
        if (!eof) {
            for (;;) {
                ssize_t n = read(pfd[0], buf, sizeof(buf));
                if (n > 0) {
                    if (out && out->len < SWARM_GIT_CAP) {
                        size_t take = (size_t)n;
                        if (out->len + take > SWARM_GIT_CAP) take = SWARM_GIT_CAP - out->len;
                        sb_putn(out, buf, take);
                    }
                } else if (n == 0) {
                    eof = true;
                    break;
                } else {
                    if (errno == EINTR) continue;
                    break;
                }
            }
        }
        if (!reaped) {
            pid_t wp = waitpid(pid, &status, WNOHANG);
            if (wp == pid) {
                reaped = true;
                continue;
            } else if (wp < 0 && errno != EINTR) {
                reaped = true;
                status = -1;
                break;
            }
        }
        if (pi_now_ms() >= deadline) {
            timed_out = true;
            kill_and_reap_group(pid);
            reaped = true;
            break;
        }
        if (!eof || !reaped) {
            struct pollfd pf;
            pf.fd = eof ? -1 : pfd[0];
            pf.events = POLLIN;
            pf.revents = 0;
            (void)poll(&pf, eof ? 0 : 1, 25);
        }
    }

    close(pfd[0]);
    if (timed_out) return -1;
    if (status < 0) return -1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -1;
}

static int run_shell_in_dir(const char *cwd, const char *cmd, StrBuf *out, int timeout_ms) {
    if (!cmd || !cmd[0]) return -1;
    if (timeout_ms <= 0) timeout_ms = 60000;
    int pfd[2];
    if (pipe(pfd) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        (void)setpgid(0, 0);
        if (cwd && cwd[0]) {
            if (chdir(cwd) != 0) _exit(127);
        }
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
            close(devnull);
        }
        (void)dup2(pfd[1], STDOUT_FILENO);
        (void)dup2(pfd[1], STDERR_FILENO);
        close(pfd[0]);
        close(pfd[1]);
        char *argv[] = { "sh", "-c", (char *)cmd, NULL };
        execvp("sh", argv);
        _exit(127);
    }

    (void)setpgid(pid, pid);
    close(pfd[1]);
    int fl = fcntl(pfd[0], F_GETFL, 0);
    if (fl >= 0) (void)fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);

    int64_t deadline = pi_now_ms() + timeout_ms;
    bool eof = false;
    bool timed_out = false;
    int status = -1;
    bool reaped = false;
    char buf[4096];

    while (!eof || !reaped) {
        if (!eof) {
            for (;;) {
                ssize_t n = read(pfd[0], buf, sizeof(buf));
                if (n > 0) {
                    if (out && out->len < SWARM_GIT_CAP) {
                        size_t take = (size_t)n;
                        if (out->len + take > SWARM_GIT_CAP) take = SWARM_GIT_CAP - out->len;
                        sb_putn(out, buf, take);
                    }
                } else if (n == 0) {
                    eof = true;
                    break;
                } else {
                    if (errno == EINTR) continue;
                    break;
                }
            }
        }
        if (!reaped) {
            pid_t wp = waitpid(pid, &status, WNOHANG);
            if (wp == pid) {
                reaped = true;
                continue;
            } else if (wp < 0 && errno != EINTR) {
                reaped = true;
                status = -1;
                break;
            }
        }
        if (pi_now_ms() >= deadline) {
            timed_out = true;
            kill_and_reap_group(pid);
            reaped = true;
            break;
        }
        if (!eof || !reaped) {
            struct pollfd pf;
            pf.fd = eof ? -1 : pfd[0];
            pf.events = POLLIN;
            pf.revents = 0;
            (void)poll(&pf, eof ? 0 : 1, 25);
        }
    }

    close(pfd[0]);
    if (timed_out) return 124;
    if (status < 0) return -1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -1;
}

static char *git_repo_root(const char *cwd) {
    StrBuf out;
    sb_init(&out);
    char *argv[] = { "git", "rev-parse", "--show-toplevel", NULL };
    int rc = run_git_argv(cwd, argv, &out, 5000);
    if (rc != 0 || !out.data || !out.data[0]) {
        sb_free(&out);
        return NULL;
    }
    char *s = sb_take(&out);
    pi_trim_inplace(s);
    if (!s[0]) {
        free(s);
        return NULL;
    }
    return s;
}

static char *git_worktree_diff_summary(const char *wt_path) {
    if (!wt_path || !pi_is_dir(wt_path)) return NULL;
    StrBuf st_out, df_out, res;
    sb_init(&st_out);
    sb_init(&df_out);
    sb_init(&res);

    char *argv_st[] = { "git", "status", "--short", NULL };
    int rc1 = run_git_argv(wt_path, argv_st, &st_out, 5000);
    char *argv_df[] = { "git", "diff", "--stat", "HEAD", NULL };
    int rc2 = run_git_argv(wt_path, argv_df, &df_out, 5000);

    if (rc1 == 0 && st_out.len > 0) {
        char *t = pi_trim_inplace(st_out.data);
        if (t[0]) {
            sb_puts(&res, t);
        }
    }
    if (rc2 == 0 && df_out.len > 0) {
        char *t = pi_trim_inplace(df_out.data);
        if (t[0]) {
            if (res.len > 0) sb_putc(&res, '\n');
            sb_puts(&res, t);
        }
    }
    sb_free(&st_out);
    sb_free(&df_out);
    if (res.len == 0) {
        sb_free(&res);
        return NULL;
    }
    return sb_take(&res);
}

static int64_t count_lines_fd(int fd) {
    if (lseek(fd, 0, SEEK_SET) < 0) return 0;
    char buf[4096];
    int64_t lines = 0;
    ssize_t n;
    bool prev_nl = true;
    bool any = false;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        any = true;
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] == '\n') {
                lines++;
                prev_nl = true;
            } else {
                prev_nl = false;
            }
        }
    }
    if (any && !prev_nl) lines++;
    return lines;
}

static int64_t board_append(const char *board_path, const char *from, const char *to, const char *kind, const char *text) {
    if (!board_path || !board_path[0]) return -1;
    int fd = open(board_path, O_RDWR | O_CREAT, 0644);
    if (fd < 0) return -1;

    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    fl.l_start = 0;
    fl.l_len = 0;
    (void)fcntl(fd, F_SETLKW, &fl);

    int64_t seq = count_lines_fd(fd) + 1;
    int64_t ts = pi_epoch_ms();

    StrBuf line;
    sb_init(&line);
    sb_printf(&line, "{\"seq\":%lld,\"ts\":%lld,\"from\":", (long long)seq, (long long)ts);
    json_write_escaped(&line, from && from[0] ? from : "coordinator");
    sb_puts(&line, ",\"to\":");
    json_write_escaped(&line, to && to[0] ? to : "*");
    sb_puts(&line, ",\"kind\":");
    json_write_escaped(&line, kind && kind[0] ? kind : "note");
    sb_puts(&line, ",\"text\":");
    json_write_escaped(&line, text ? text : "");
    sb_puts(&line, "}\n");

    (void)lseek(fd, 0, SEEK_END);
    size_t off = 0;
    while (off < line.len) {
        ssize_t w = write(fd, line.data + off, line.len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            seq = -1;
            break;
        }
        off += (size_t)w;
    }

    sb_free(&line);
    fl.l_type = F_UNLCK;
    (void)fcntl(fd, F_SETLK, &fl);
    close(fd);
    return seq;
}

static char *board_read_json(const char *board_path, int64_t since_seq, int limit, const char *to_filter) {
    if (limit <= 0) limit = 50;
    if (limit > 500) limit = 500;

    StrBuf out;
    sb_init(&out);
    sb_putc(&out, '[');

    if (!board_path || !pi_file_exists(board_path)) {
        sb_putc(&out, ']');
        return sb_take(&out);
    }

    size_t flen = 0;
    char *raw = pi_read_file(board_path, &flen);
    if (!raw) {
        sb_putc(&out, ']');
        return sb_take(&out);
    }

    /* Collect matching lines first so limit returns the most recent N. */
    char **matches = NULL;
    size_t mcount = 0;
    size_t mcap = 0;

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
                const char *to = json_get_str(v, "to", "*");
                const char *from = json_get_str(v, "from", "");
                bool match_to = true;
                if (to_filter && to_filter[0] && strcmp(to_filter, "*") != 0 && strcmp(to_filter, "all") != 0) {
                    match_to = (strcmp(to, "*") == 0 || strcmp(to, "all") == 0 ||
                                strcmp(to, to_filter) == 0 || strcmp(from, to_filter) == 0);
                }
                if (seq > since_seq && match_to) {
                    if (mcount == mcap) {
                        size_t nc = mcap ? mcap * 2 : 32;
                        char **nm = (char **)realloc(matches, nc * sizeof(char *));
                        if (nm) { matches = nm; mcap = nc; }
                    }
                    if (mcount < mcap) {
                        matches[mcount++] = pi_strdup(line);
                    }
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
        if (i > start) sb_putc(&out, ',');
        sb_puts(&out, matches[i]);
    }
    for (size_t i = 0; i < mcount; i++) free(matches[i]);
    free(matches);
    free(raw);

    sb_putc(&out, ']');
    return sb_take(&out);
}

static bool write_swarm_meta(void) {
    if (!g_swarm.swarm_dir || !g_swarm.swarm_id) return false;
    char *meta_path = pi_path_join(g_swarm.swarm_dir, "meta.json");
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, "{\"swarm_id\":");
    json_write_escaped(&sb, g_swarm.swarm_id);
    sb_puts(&sb, ",\"goal\":");
    json_write_escaped(&sb, g_swarm.goal ? g_swarm.goal : "");
    sb_puts(&sb, ",\"repo_root\":");
    json_write_escaped(&sb, g_swarm.repo_root ? g_swarm.repo_root : "");
    sb_printf(&sb, ",\"created_ms\":%lld}\n", (long long)g_swarm.created_ms);
    bool ok = pi_write_file_atomic(meta_path, sb.data, sb.len, 0644);
    sb_free(&sb);
    free(meta_path);
    return ok;
}

static bool ensure_swarm(const char *cwd, const char *goal_opt, char *err_buf, size_t err_cap) {
    if (g_swarm.board_path && g_swarm.swarm_id) {
        if (goal_opt && goal_opt[0] && (!g_swarm.goal || !g_swarm.goal[0])) {
            free(g_swarm.goal);
            g_swarm.goal = pi_strdup(goal_opt);
            (void)write_swarm_meta();
        }
        return true;
    }

    char *rid = pi_rand_id();
    char id_buf[32];
    snprintf(id_buf, sizeof(id_buf), "sw-%.10s", rid ? rid : "0000000000");
    free(rid);

    char *root = git_repo_root(cwd);
    const char *base_dir = root ? root : (cwd ? cwd : ".");

    char *dot_pi = pi_path_join(base_dir, ".pi");
    char *swarms_root = pi_path_join(dot_pi, "swarms");
    char *sdir = pi_path_join(swarms_root, id_buf);
    free(dot_pi);
    free(swarms_root);

    if (!pi_mkdir_p(sdir)) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "failed to create swarm directory: %s", sdir);
        }
        free(sdir);
        free(root);
        return false;
    }

    g_swarm.swarm_id = pi_strdup(id_buf);
    g_swarm.goal = pi_strdup(goal_opt ? goal_opt : "");
    g_swarm.repo_root = root;
    g_swarm.swarm_dir = sdir;
    g_swarm.board_path = pi_path_join(sdir, "board.jsonl");
    g_swarm.created_ms = pi_epoch_ms();
    (void)write_swarm_meta();

    if (goal_opt && goal_opt[0]) {
        (void)board_append(g_swarm.board_path, "coordinator", "*", "start", goal_opt);
    }
    return true;
}

static const char *active_board_path(const char *cwd) {
    const char *env_b = swarm_board_env();
    if (env_b) return env_b;
    if (g_swarm.board_path) return g_swarm.board_path;
    (void)cwd;
    return NULL;
}

static SwarmWorker *find_worker(const char *name) {
    if (!name || !name[0]) return NULL;
    for (size_t i = 0; i < g_swarm.worker_count; i++) {
        if (g_swarm.workers[i].used && strcmp(g_swarm.workers[i].name, name) == 0) {
            return &g_swarm.workers[i];
        }
    }
    return NULL;
}

static void finish_worker_entry(SwarmWorker *w, SwarmWorkerStatus final_status, int exit_code, bool timed_out) {
    if (w->fd >= 0) {
        drain_worker_fd(w);
        close(w->fd);
        w->fd = -1;
    }
    w->pid = -1;
    w->status = final_status;
    w->exit_code = exit_code;
    w->timed_out = timed_out;
    w->finished_ms = pi_now_ms();

    if (w->workspace_mode && strcmp(w->workspace_mode, "worktree") == 0 &&
        w->worktree_path && !w->worktree_cleaned && pi_is_dir(w->worktree_path)) {
        free(w->diff_summary);
        w->diff_summary = git_worktree_diff_summary(w->worktree_path);
    }

    if (g_swarm.board_path) {
        StrBuf msg;
        sb_init(&msg);
        if (timed_out) {
            sb_printf(&msg, "timed out after %d ms", w->timeout_ms);
        } else if (final_status == SWARM_STOPPED) {
            sb_puts(&msg, "stopped by coordinator");
        } else {
            sb_printf(&msg, "exit=%d (%lld ms)", exit_code, (long long)(w->finished_ms - w->started_ms));
            if (w->diff_summary && w->diff_summary[0]) {
                sb_puts(&msg, " | files: ");
                size_t dl = strlen(w->diff_summary);
                if (dl > 220) dl = 220;
                sb_putn(&msg, w->diff_summary, dl);
            }
            if (w->output.len > 0) {
                const char *tail = w->output.data;
                size_t tl = w->output.len;
                if (tl > 320) {
                    tail = w->output.data + (tl - 320);
                    tl = 320;
                }
                sb_puts(&msg, " | output: ");
                sb_putn(&msg, tail, tl);
            }
        }
        const char *kind = (final_status == SWARM_DONE) ? "done" :
                           (final_status == SWARM_STOPPED) ? "stop" : "error";
        (void)board_append(g_swarm.board_path, w->name, "coordinator", kind, msg.data);
        sb_free(&msg);
    }
}

static void swarm_poll_workers(void) {
    int64_t now = pi_now_ms();
    for (size_t i = 0; i < g_swarm.worker_count; i++) {
        SwarmWorker *w = &g_swarm.workers[i];
        if (!w->used || w->status != SWARM_RUNNING) continue;
        drain_worker_fd(w);
        if (w->pid <= 0) {
            finish_worker_entry(w, SWARM_ERROR, -1, false);
            continue;
        }
        int wst = 0;
        pid_t wp = waitpid(w->pid, &wst, WNOHANG);
        if (wp == w->pid) {
            int ec = -1;
            if (WIFEXITED(wst)) ec = WEXITSTATUS(wst);
            else if (WIFSIGNALED(wst)) ec = 128 + WTERMSIG(wst);
            finish_worker_entry(w, (ec == 0) ? SWARM_DONE : SWARM_ERROR, ec, false);
        } else if (wp < 0 && errno != EINTR) {
            finish_worker_entry(w, SWARM_ERROR, -1, false);
        } else if (now >= w->deadline_ms) {
            kill_and_reap_group(w->pid);
            finish_worker_entry(w, SWARM_ERROR, 124, true);
        }
    }
}

static bool launch_worker_process(SwarmWorker *w, const char *prompt_text, char *err_buf, size_t err_cap) {
    const char *run_cwd = (w->worktree_path && w->worktree_path[0]) ? w->worktree_path : ".";
    char *bin = resolve_self_bin();

    char *argv[24];
    int ac = 0;
    argv[ac++] = bin;
    argv[ac++] = "--no-session";
    argv[ac++] = "--print";
    if (w->provider && w->provider[0]) {
        argv[ac++] = "--provider";
        argv[ac++] = w->provider;
    }
    if (w->model && w->model[0]) {
        argv[ac++] = "--model";
        argv[ac++] = w->model;
    }
    if (w->thinking && w->thinking[0]) {
        argv[ac++] = "--thinking";
        argv[ac++] = w->thinking;
    }
    if (w->no_tools) {
        argv[ac++] = "--no-tools";
    }
    argv[ac++] = "--";
    argv[ac++] = (char *)prompt_text;
    argv[ac] = NULL;

    int pfd[2];
    if (pipe(pfd) != 0) {
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "pipe failed: %s", strerror(errno));
        free(bin);
        return false;
    }

    pid_t pid = fork();
    if (pid < 0) {
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "fork failed: %s", strerror(errno));
        close(pfd[0]);
        close(pfd[1]);
        free(bin);
        return false;
    }

    if (pid == 0) {
        (void)setpgid(0, 0);
        if (chdir(run_cwd) != 0) {
            fprintf(stderr, "swarm worker chdir failed: %s\n", run_cwd);
            _exit(127);
        }
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
            close(devnull);
        }
        (void)dup2(pfd[1], STDOUT_FILENO);
        (void)dup2(pfd[1], STDERR_FILENO);
        close(pfd[0]);
        close(pfd[1]);

        if (g_swarm.board_path) setenv("PI_SWARM_BOARD", g_swarm.board_path, 1);
        setenv("PI_SWARM_WORKER", w->name, 1);
        if (g_swarm.swarm_id) setenv("PI_SWARM_ID", g_swarm.swarm_id, 1);
        setenv("PI_SWARM_DEPTH", "1", 1);

        if (strchr(bin, '/')) execv(bin, argv);
        else execvp(bin, argv);
        fprintf(stderr, "swarm exec failed (%s): %s\n", bin, strerror(errno));
        _exit(127);
    }

    (void)setpgid(pid, pid);
    close(pfd[1]);
    int fl = fcntl(pfd[0], F_GETFL, 0);
    if (fl >= 0) (void)fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
    free(bin);

    w->pid = pid;
    w->fd = pfd[0];
    w->status = SWARM_RUNNING;
    w->exit_code = 0;
    w->timed_out = false;
    w->output_truncated = false;
    w->started_ms = pi_now_ms();
    w->finished_ms = 0;
    w->deadline_ms = w->started_ms + w->timeout_ms;
    sb_reset(&w->output);
    return true;
}

static char *build_worker_prompt(const SwarmWorker *w, const char *body, bool is_followup) {
    StrBuf sb;
    sb_init(&sb);
    sb_printf(&sb, "You are swarm worker '%s' in swarm '%s'.\n",
        w->name, g_swarm.swarm_id ? g_swarm.swarm_id : "default");
    if (w->role && w->role[0]) sb_printf(&sb, "Role: %s\n", w->role);
    sb_printf(&sb, "Workspace: %s (%s)\n",
        w->worktree_path ? w->worktree_path : ".",
        w->workspace_mode ? w->workspace_mode : "inherit");
    if (w->branch && w->branch[0]) sb_printf(&sb, "Branch: %s\n", w->branch);
    sb_puts(&sb, "Use swarm_read/swarm_post to coordinate on the shared board. Do not spawn nested swarms.\n\n");
    if (is_followup) sb_puts(&sb, "Follow-up message:\n");
    else sb_puts(&sb, "Assignment:\n");
    sb_puts(&sb, body ? body : "");
    return sb_take(&sb);
}

static void write_worker_json(StrBuf *sb, const SwarmWorker *w, bool include_output) {
    sb_puts(sb, "{\"name\":");
    json_write_escaped(sb, w->name);
    sb_puts(sb, ",\"status\":");
    json_write_escaped(sb, status_name(w->status));
    sb_puts(sb, ",\"role\":");
    json_write_escaped(sb, w->role ? w->role : "");
    sb_puts(sb, ",\"provider\":");
    json_write_escaped(sb, w->provider ? w->provider : "");
    sb_puts(sb, ",\"model\":");
    json_write_escaped(sb, w->model ? w->model : "");
    sb_puts(sb, ",\"thinking\":");
    json_write_escaped(sb, w->thinking ? w->thinking : "");
    sb_puts(sb, ",\"workspace\":");
    json_write_escaped(sb, w->workspace_mode ? w->workspace_mode : "inherit");
    sb_puts(sb, ",\"worktree_path\":");
    json_write_escaped(sb, w->worktree_path ? w->worktree_path : "");
    sb_puts(sb, ",\"branch\":");
    json_write_escaped(sb, w->branch ? w->branch : "");
    sb_printf(sb, ",\"worktree_cleaned\":%s", w->worktree_cleaned ? "true" : "false");
    sb_printf(sb, ",\"pid\":%lld", (long long)(w->pid > 0 ? w->pid : 0));
    sb_printf(sb, ",\"exit_code\":%d", w->exit_code);
    sb_printf(sb, ",\"timed_out\":%s", w->timed_out ? "true" : "false");
    int64_t end_t = (w->status == SWARM_RUNNING) ? pi_now_ms() : w->finished_ms;
    int64_t elapsed = (w->started_ms > 0 && end_t >= w->started_ms) ? (end_t - w->started_ms) : 0;
    sb_printf(sb, ",\"elapsed_ms\":%lld", (long long)elapsed);
    sb_puts(sb, ",\"diff_summary\":");
    json_write_escaped(sb, w->diff_summary ? w->diff_summary : "");
    if (include_output) {
        sb_puts(sb, ",\"output\":");
        json_write_escaped(sb, w->output.data ? w->output.data : "");
        sb_printf(sb, ",\"output_truncated\":%s", w->output_truncated ? "true" : "false");
    }
    sb_putc(sb, '}');
}

static char *build_status_json(bool include_output) {
    swarm_poll_workers();
    int running = 0, done = 0, err = 0, stopped = 0;
    for (size_t i = 0; i < g_swarm.worker_count; i++) {
        if (!g_swarm.workers[i].used) continue;
        switch (g_swarm.workers[i].status) {
            case SWARM_RUNNING: running++; break;
            case SWARM_DONE:    done++; break;
            case SWARM_ERROR:   err++; break;
            case SWARM_STOPPED: stopped++; break;
        }
    }

    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, "{\"swarm_id\":");
    json_write_escaped(&sb, g_swarm.swarm_id ? g_swarm.swarm_id : (swarm_id_env() ? swarm_id_env() : ""));
    sb_puts(&sb, ",\"goal\":");
    json_write_escaped(&sb, g_swarm.goal ? g_swarm.goal : "");
    sb_puts(&sb, ",\"board_path\":");
    const char *bp = active_board_path(NULL);
    json_write_escaped(&sb, bp ? bp : "");
    sb_printf(&sb, ",\"running\":%d,\"done\":%d,\"error\":%d,\"stopped\":%d,\"workers\":[",
        running, done, err, stopped);
    bool first = true;
    for (size_t i = 0; i < g_swarm.worker_count; i++) {
        if (!g_swarm.workers[i].used) continue;
        if (!first) sb_putc(&sb, ',');
        first = false;
        write_worker_json(&sb, &g_swarm.workers[i], include_output);
    }
    sb_puts(&sb, "]}");
    return sb_take(&sb);
}

static bool spawn_one_worker(
    void *userdata,
    const char *name,
    const char *role,
    const char *brief,
    const char *model_spec,
    const char *explicit_prov,
    const char *explicit_think,
    const char *workspace_req,
    bool no_tools,
    int timeout_ms,
    char *err_buf,
    size_t err_cap
) {
    PiExtContext *ctx = resolve_ctx(userdata);
    const char *cwd = resolve_cwd(userdata);

    if (!is_valid_worker_name(name)) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid worker name '%s' (use 1-24 chars [a-z0-9_-], starting with [a-z0-9]; not 'all' or 'coordinator')", name ? name : "");
        }
        return false;
    }
    if (find_worker(name)) {
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "worker '%s' already exists", name);
        return false;
    }
    if (g_swarm.worker_count >= SWARM_MAX_WORKERS) {
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "max swarm workers reached (%d)", SWARM_MAX_WORKERS);
        return false;
    }

    if (!ensure_swarm(cwd, NULL, err_buf, err_cap)) {
        return false;
    }

    if (timeout_ms <= 0) timeout_ms = SWARM_DEFAULT_TIMEOUT_MS;
    if (timeout_ms < SWARM_MIN_TIMEOUT_MS) timeout_ms = SWARM_MIN_TIMEOUT_MS;
    if (timeout_ms > SWARM_MAX_TIMEOUT_MS) timeout_ms = SWARM_MAX_TIMEOUT_MS;

    char *prov = NULL, *mod = NULL, *think = NULL;
    parse_model_spec(model_spec, explicit_prov, explicit_think, &prov, &mod, &think);
    if (!mod && ctx && ctx->model && ctx->model[0]) {
        mod = pi_strdup(ctx->model);
        if (!prov && ctx->provider && ctx->provider[0]) {
            prov = pi_strdup(ctx->provider);
        }
    }

    /* Decide workspace mode. */
    const char *ws_mode = "inherit";
    bool want_worktree = false;
    if (workspace_req && workspace_req[0]) {
        if (strcmp(workspace_req, "worktree") == 0) {
            want_worktree = true;
            ws_mode = "worktree";
        } else if (strcmp(workspace_req, "inherit") == 0) {
            want_worktree = false;
            ws_mode = "inherit";
        } else {
            if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "invalid workspace '%s' (expected 'worktree' or 'inherit')", workspace_req);
            free(prov); free(mod); free(think);
            return false;
        }
    } else if (g_swarm.repo_root && g_swarm.repo_root[0]) {
        want_worktree = true;
        ws_mode = "worktree";
    }

    char *wt_path = NULL;
    char *branch = NULL;
    if (want_worktree) {
        if (!g_swarm.repo_root || !g_swarm.repo_root[0]) {
            if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "workspace 'worktree' requires a git repository");
            free(prov); free(mod); free(think);
            return false;
        }
        char *wt_root = pi_path_join(g_swarm.swarm_dir, "worktrees");
        if (!pi_mkdir_p(wt_root)) {
            if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "failed to create worktrees dir: %s", wt_root);
            free(wt_root); free(prov); free(mod); free(think);
            return false;
        }
        wt_path = pi_path_join(wt_root, name);
        free(wt_root);

        StrBuf br;
        sb_init(&br);
        sb_printf(&br, "swarm/%s/%s", g_swarm.swarm_id, name);
        branch = sb_take(&br);

        StrBuf git_out;
        sb_init(&git_out);
        char *argv[] = { "git", "-C", g_swarm.repo_root, "worktree", "add", "-b", branch, wt_path, "HEAD", NULL };
        int rc = run_git_argv(g_swarm.repo_root, argv, &git_out, SWARM_GIT_TIMEOUT_MS);
        if (rc != 0) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "git worktree add failed: %s",
                    git_out.data && git_out.data[0] ? pi_trim_inplace(git_out.data) : "unknown error");
            }
            sb_free(&git_out);
            free(wt_path); free(branch);
            free(prov); free(mod); free(think);
            return false;
        }
        sb_free(&git_out);
    } else {
        wt_path = pi_strdup(cwd);
    }

    SwarmWorker *w = &g_swarm.workers[g_swarm.worker_count];
    memset(w, 0, sizeof(*w));
    w->fd = -1;
    w->pid = -1;
    sb_init(&w->output);
    w->used = true;
    snprintf(w->name, sizeof(w->name), "%s", name);
    w->role = pi_strdup(role ? role : "worker");
    w->brief = pi_strdup(brief ? brief : "");
    w->provider = prov;
    w->model = mod;
    w->thinking = think;
    w->workspace_mode = pi_strdup(ws_mode);
    w->worktree_path = wt_path;
    w->branch = branch;
    w->no_tools = no_tools;
    w->timeout_ms = timeout_ms;

    char *prompt_text = build_worker_prompt(w, brief, false);
    bool launched = launch_worker_process(w, prompt_text, err_buf, err_cap);
    free(prompt_text);

    if (!launched) {
        if (want_worktree && w->worktree_path && g_swarm.repo_root) {
            StrBuf gout; sb_init(&gout);
            char *argv_rm[] = { "git", "-C", g_swarm.repo_root, "worktree", "remove", "--force", w->worktree_path, NULL };
            (void)run_git_argv(g_swarm.repo_root, argv_rm, &gout, SWARM_GIT_TIMEOUT_MS);
            sb_free(&gout);
        }
        free_worker_fields(w);
        return false;
    }

    g_swarm.worker_count++;
    if (g_swarm.board_path) {
        StrBuf note;
        sb_init(&note);
        sb_printf(&note, "spawned (%s%s%s%s%s) [%s]",
            w->provider ? w->provider : "",
            (w->provider && w->model) ? "/" : "",
            w->model ? w->model : "default",
            w->thinking ? ":" : "",
            w->thinking ? w->thinking : "",
            w->workspace_mode);
        if (brief && brief[0]) {
            sb_puts(&note, ": ");
            size_t bl = strlen(brief);
            if (bl > 240) bl = 240;
            sb_putn(&note, brief, bl);
        }
        (void)board_append(g_swarm.board_path, "coordinator", w->name, "spawn", note.data);
        sb_free(&note);
    }
    return true;
}

static char *make_err_json(const char *msg, bool *is_error) {
    if (is_error) *is_error = true;
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, "{\"error\":");
    json_write_escaped(&sb, msg ? msg : "swarm error");
    sb_putc(&sb, '}');
    return sb_take(&sb);
}

static char *tool_swarm_spawn(const char *args_json, void *userdata, bool *is_error) {
    if (is_error) *is_error = false;
    if (swarm_depth_env() >= 1) {
        return make_err_json("swarm workers cannot spawn nested swarms (PI_SWARM_DEPTH >= 1)", is_error);
    }

    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) return make_err_json(jerr, is_error);

    const char *base_name = json_get_str(args, "name", "");
    const char *brief = json_get_str(args, "brief", "");
    const char *role = json_get_str(args, "role", "worker");
    const char *model_spec = json_get_str(args, "model", NULL);
    const char *explicit_prov = json_get_str(args, "provider", NULL);
    const char *explicit_think = json_get_str(args, "thinking", NULL);
    const char *workspace_req = json_get_str(args, "workspace", NULL);
    bool no_tools = json_get_bool(args, "no_tools", false);
    int timeout_ms = (int)json_get_num(args, "timeout_ms", SWARM_DEFAULT_TIMEOUT_MS);
    JsonVal *tasks = json_obj_get(args, "tasks");

    if (!base_name[0] || !brief[0]) {
        json_free(args);
        return make_err_json("swarm_spawn requires 'name' and 'brief'", is_error);
    }

    size_t spawned_idxs[SWARM_MAX_WORKERS];
    size_t spawned_n = 0;
    char err_buf[512];
    err_buf[0] = '\0';

    if (tasks && tasks->type == JSON_ARR && json_arr_len(tasks) > 0) {
        size_t tn = json_arr_len(tasks);
        for (size_t i = 0; i < tn; i++) {
            JsonVal *it = json_arr_get(tasks, i);
            const char *slice = (it && it->type == JSON_STR && it->str_val) ? it->str_val : "";
            char wname[40];
            snprintf(wname, sizeof(wname), "%s-%zu", base_name, i + 1);

            StrBuf sb_brief;
            sb_init(&sb_brief);
            sb_puts(&sb_brief, brief);
            if (slice[0]) {
                sb_puts(&sb_brief, "\n\nAssigned slice: ");
                sb_puts(&sb_brief, slice);
            }
            bool ok = spawn_one_worker(
                userdata, wname, role, sb_brief.data,
                model_spec, explicit_prov, explicit_think,
                workspace_req, no_tools, timeout_ms,
                err_buf, sizeof(err_buf)
            );
            sb_free(&sb_brief);
            if (!ok) {
                json_free(args);
                return make_err_json(err_buf, is_error);
            }
            spawned_idxs[spawned_n++] = g_swarm.worker_count - 1;
        }
    } else {
        bool ok = spawn_one_worker(
            userdata, base_name, role, brief,
            model_spec, explicit_prov, explicit_think,
            workspace_req, no_tools, timeout_ms,
            err_buf, sizeof(err_buf)
        );
        if (!ok) {
            json_free(args);
            return make_err_json(err_buf, is_error);
        }
        spawned_idxs[spawned_n++] = g_swarm.worker_count - 1;
    }

    json_free(args);

    StrBuf out;
    sb_init(&out);
    sb_puts(&out, "{\"swarm_id\":");
    json_write_escaped(&out, g_swarm.swarm_id ? g_swarm.swarm_id : "");
    sb_puts(&out, ",\"board_path\":");
    json_write_escaped(&out, g_swarm.board_path ? g_swarm.board_path : "");
    sb_puts(&out, ",\"spawned\":[");
    for (size_t i = 0; i < spawned_n; i++) {
        if (i > 0) sb_putc(&out, ',');
        write_worker_json(&out, &g_swarm.workers[spawned_idxs[i]], false);
    }
    sb_puts(&out, "]}");
    return sb_take(&out);
}

static char *tool_swarm_post(const char *args_json, void *userdata, bool *is_error) {
    if (is_error) *is_error = false;
    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) return make_err_json(jerr, is_error);

    const char *text = json_get_str(args, "text", "");
    const char *to = json_get_str(args, "to", "*");
    const char *kind = json_get_str(args, "kind", "note");
    const char *from_opt = json_get_str(args, "from", NULL);
    bool wake = json_get_bool(args, "wake", false);

    if (!text[0]) {
        json_free(args);
        return make_err_json("swarm_post requires 'text'", is_error);
    }

    const char *cwd = resolve_cwd(userdata);
    const char *bp = active_board_path(cwd);
    if (!bp) {
        char ebuf[256];
        if (!ensure_swarm(cwd, NULL, ebuf, sizeof(ebuf))) {
            json_free(args);
            return make_err_json(ebuf, is_error);
        }
        bp = g_swarm.board_path;
    }

    const char *from = (from_opt && from_opt[0]) ? from_opt :
                       (swarm_worker_env() ? swarm_worker_env() : "coordinator");
    int64_t seq = board_append(bp, from, to, kind, text);
    if (seq < 0) {
        json_free(args);
        return make_err_json("failed to write swarm board", is_error);
    }

    bool woke = false;
    if (wake && swarm_depth_env() == 0 && to && to[0] && strcmp(to, "*") != 0 && strcmp(to, "all") != 0) {
        swarm_poll_workers();
        SwarmWorker *w = find_worker(to);
        if (!w) {
            json_free(args);
            return make_err_json("wake target worker not found", is_error);
        }
        if (w->status != SWARM_RUNNING) {
            char *prompt_text = build_worker_prompt(w, text, true);
            char ebuf[256];
            if (!launch_worker_process(w, prompt_text, ebuf, sizeof(ebuf))) {
                free(prompt_text);
                json_free(args);
                return make_err_json(ebuf, is_error);
            }
            free(prompt_text);
            woke = true;
        }
    }

    json_free(args);

    StrBuf out;
    sb_init(&out);
    sb_printf(&out, "{\"seq\":%lld,\"woke\":%s,\"board_path\":", (long long)seq, woke ? "true" : "false");
    json_write_escaped(&out, bp);
    sb_putc(&out, '}');
    return sb_take(&out);
}

static char *tool_swarm_read(const char *args_json, void *userdata, bool *is_error) {
    if (is_error) *is_error = false;
    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) return make_err_json(jerr, is_error);

    int64_t since_seq = (int64_t)json_get_num(args, "since_seq", 0);
    int limit = (int)json_get_num(args, "limit", 50);
    const char *to_filter = json_get_str(args, "to", NULL);
    const char *bp = active_board_path(resolve_cwd(userdata));

    char *entries = board_read_json(bp, since_seq, limit, to_filter);
    json_free(args);

    StrBuf out;
    sb_init(&out);
    sb_puts(&out, "{\"board_path\":");
    json_write_escaped(&out, bp ? bp : "");
    sb_puts(&out, ",\"entries\":");
    sb_puts(&out, entries ? entries : "[]");
    sb_putc(&out, '}');
    free(entries);
    return sb_take(&out);
}

static bool targets_all_done_list(const char *const *names, size_t count) {
    if (!names || count == 0) {
        for (size_t i = 0; i < g_swarm.worker_count; i++) {
            if (g_swarm.workers[i].used && g_swarm.workers[i].status == SWARM_RUNNING) return false;
        }
        return true;
    }
    for (size_t i = 0; i < count; i++) {
        if (names[i] && names[i][0]) {
            SwarmWorker *w = find_worker(names[i]);
            if (w && w->status == SWARM_RUNNING) return false;
        }
    }
    return true;
}

static void wait_for_workers_list(
    const char *const *names,
    size_t count,
    int timeout_ms,
    PiExtContext *ctx,
    bool *aborted_out,
    bool *timed_out_out
) {
    if (timeout_ms < 100) timeout_ms = 100;
    if (timeout_ms > SWARM_MAX_TIMEOUT_MS) timeout_ms = SWARM_MAX_TIMEOUT_MS;

    int64_t deadline = pi_now_ms() + timeout_ms;
    bool aborted = false;
    bool timed_out = false;

    for (;;) {
        swarm_poll_workers();
        if (targets_all_done_list(names, count)) break;
        if (ctx && ctx->abort_flag && *ctx->abort_flag) {
            aborted = true;
            break;
        }
        if (pi_now_ms() >= deadline) {
            timed_out = true;
            break;
        }
        struct pollfd p;
        p.fd = -1;
        p.events = 0;
        p.revents = 0;
        (void)poll(&p, 0, 50);
        pi_fire_poll_tick();
    }
    if (aborted_out) *aborted_out = aborted;
    if (timed_out_out) *timed_out_out = timed_out;
}

static char *tool_swarm_wait(const char *args_json, void *userdata, bool *is_error) {
    if (is_error) *is_error = false;
    PiExtContext *ctx = resolve_ctx(userdata);

    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) return make_err_json(jerr, is_error);

    JsonVal *names_arr = json_obj_get(args, "names");
    int timeout_ms = (int)json_get_num(args, "timeout_ms", SWARM_DEFAULT_TIMEOUT_MS);

    const char *names_list[SWARM_MAX_WORKERS];
    size_t names_count = 0;
    if (names_arr && names_arr->type == JSON_ARR) {
        size_t nn = json_arr_len(names_arr);
        if (nn > SWARM_MAX_WORKERS) nn = SWARM_MAX_WORKERS;
        for (size_t i = 0; i < nn; i++) {
            JsonVal *it = json_arr_get(names_arr, i);
            if (it && it->type == JSON_STR && it->str_val && it->str_val[0]) {
                names_list[names_count++] = it->str_val;
            }
        }
    }

    bool aborted = false;
    bool timed_out = false;
    wait_for_workers_list(names_count > 0 ? names_list : NULL, names_count, timeout_ms, ctx, &aborted, &timed_out);

    json_free(args);

    char *status_json = build_status_json(true);
    if (!aborted && !timed_out) return status_json;

    /* Inject aborted/timed_out flags at the end of status object. */
    size_t sl = strlen(status_json);
    if (sl > 0 && status_json[sl - 1] == '}') {
        StrBuf sb;
        sb_init(&sb);
        sb_putn(&sb, status_json, sl - 1);
        sb_printf(&sb, ",\"wait_aborted\":%s,\"wait_timed_out\":%s}",
            aborted ? "true" : "false", timed_out ? "true" : "false");
        free(status_json);
        return sb_take(&sb);
    }
    return status_json;
}

static char *tool_swarm_race(const char *args_json, void *userdata, bool *is_error) {
    if (is_error) *is_error = false;
    if (swarm_depth_env() >= 1) {
        return make_err_json("swarm workers cannot spawn nested races (PI_SWARM_DEPTH >= 1)", is_error);
    }
    PiExtContext *ctx = resolve_ctx(userdata);
    const char *cwd = resolve_cwd(userdata);

    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) return make_err_json(jerr, is_error);

    const char *base_name = json_get_str(args, "name", "");
    const char *brief = json_get_str(args, "brief", "");
    const char *model_spec = json_get_str(args, "model", NULL);
    const char *explicit_prov = json_get_str(args, "provider", NULL);
    const char *explicit_think = json_get_str(args, "thinking", NULL);
    const char *verify_cmd = json_get_str(args, "verify_cmd", NULL);
    bool do_wait = json_get_bool(args, "wait", true);
    int timeout_ms = (int)json_get_num(args, "timeout_ms", SWARM_DEFAULT_TIMEOUT_MS);
    int verify_timeout_ms = (int)json_get_num(args, "verify_timeout_ms", 60000);
    if (verify_timeout_ms < 1000) verify_timeout_ms = 1000;
    if (verify_timeout_ms > 300000) verify_timeout_ms = 300000;

    if (!base_name[0] || !brief[0]) {
        json_free(args);
        return make_err_json("swarm_race requires 'name' and 'brief'", is_error);
    }
    if (strlen(base_name) > 18 || !is_valid_worker_name(base_name)) {
        json_free(args);
        return make_err_json("invalid race 'name' (use 1-18 chars [a-z0-9_-], starting with [a-z0-9])", is_error);
    }

    JsonVal *cands = json_obj_get(args, "candidates");
    const char *cand_specs[6];
    size_t n = 0;
    if (cands && cands->type == JSON_ARR && json_arr_len(cands) > 0) {
        size_t cn = json_arr_len(cands);
        if (cn < 2 || cn > 6) {
            json_free(args);
            return make_err_json("swarm_race 'candidates' must contain 2 to 6 model specs", is_error);
        }
        for (size_t i = 0; i < cn; i++) {
            JsonVal *it = json_arr_get(cands, i);
            cand_specs[n++] = (it && it->type == JSON_STR && it->str_val && it->str_val[0]) ? it->str_val : model_spec;
        }
    } else {
        int cnt = (int)json_get_num(args, "count", 3);
        if (cnt < 2 || cnt > 6) {
            json_free(args);
            return make_err_json("swarm_race 'count' must be between 2 and 6", is_error);
        }
        n = (size_t)cnt;
        for (size_t i = 0; i < n; i++) cand_specs[i] = model_spec;
    }

    char *probe_root = g_swarm.repo_root ? pi_strdup(g_swarm.repo_root) : git_repo_root(cwd);
    if (!probe_root || !probe_root[0]) {
        free(probe_root);
        json_free(args);
        return make_err_json("swarm_race requires a git repository", is_error);
    }
    free(probe_root);

    char ebuf[512];
    ebuf[0] = '\0';
    if (!ensure_swarm(cwd, brief, ebuf, sizeof(ebuf))) {
        json_free(args);
        return make_err_json(ebuf, is_error);
    }
    if (!g_swarm.repo_root || !g_swarm.repo_root[0]) {
        json_free(args);
        return make_err_json("swarm_race requires a git repository", is_error);
    }

    size_t racer_idxs[6];
    const char *racer_names[6];
    char name_bufs[6][32];
    size_t spawned = 0;
    for (size_t i = 0; i < n; i++) {
        snprintf(name_bufs[i], sizeof(name_bufs[i]), "%s-%zu", base_name, i + 1);
        StrBuf rbrief;
        sb_init(&rbrief);
        sb_printf(&rbrief,
            "%s\n\n[Best-of-N candidate %zu/%zu in isolated git worktree. Implement the best complete solution and verify before finishing.]",
            brief, i + 1, n);
        bool ok = spawn_one_worker(
            userdata, name_bufs[i], "racer", rbrief.data,
            cand_specs[i],
            cand_specs[i] ? NULL : explicit_prov,
            explicit_think,
            "worktree", false, timeout_ms,
            ebuf, sizeof(ebuf)
        );
        sb_free(&rbrief);
        if (!ok) {
            json_free(args);
            return make_err_json(ebuf, is_error);
        }
        racer_idxs[spawned] = g_swarm.worker_count - 1;
        racer_names[spawned] = g_swarm.workers[racer_idxs[spawned]].name;
        spawned++;
    }

    bool wait_aborted = false;
    bool wait_timed_out = false;
    if (do_wait) {
        wait_for_workers_list(racer_names, spawned, timeout_ms, ctx, &wait_aborted, &wait_timed_out);
    }

    bool has_verify = (verify_cmd && verify_cmd[0] != '\0');
    bool verify_ran[6] = {0};
    bool verify_ok[6] = {0};
    int verify_exit[6] = {0};
    int64_t verify_ms[6] = {0};
    char *verify_out[6] = {0};

    int winner_i = -1;
    int64_t winner_elapsed = INT64_MAX;

    if (do_wait) {
        for (size_t i = 0; i < spawned; i++) {
            SwarmWorker *w = &g_swarm.workers[racer_idxs[i]];
            if (w->workspace_mode && strcmp(w->workspace_mode, "worktree") == 0 &&
                w->worktree_path && !w->worktree_cleaned && pi_is_dir(w->worktree_path)) {
                free(w->diff_summary);
                w->diff_summary = git_worktree_diff_summary(w->worktree_path);
            }
            if (has_verify && w->status != SWARM_RUNNING &&
                w->worktree_path && !w->worktree_cleaned && pi_is_dir(w->worktree_path)) {
                StrBuf vout;
                sb_init(&vout);
                int64_t vt0 = pi_now_ms();
                int vrc = run_shell_in_dir(w->worktree_path, verify_cmd, &vout, verify_timeout_ms);
                verify_ms[i] = pi_now_ms() - vt0;
                verify_ran[i] = true;
                verify_exit[i] = vrc;
                verify_ok[i] = (vrc == 0);
                if (vout.len > 2000) {
                    verify_out[i] = pi_strndup(vout.data + (vout.len - 2000), 2000);
                } else {
                    verify_out[i] = sb_take(&vout);
                    vout.data = NULL; vout.len = 0; vout.cap = 0;
                }
                sb_free(&vout);
            }

            bool has_diff = (w->diff_summary && w->diff_summary[0] != '\0');
            if (!has_diff && g_swarm.repo_root && w->branch && w->branch[0]) {
                char rng[256];
                snprintf(rng, sizeof(rng), "HEAD..%s", w->branch);
                StrBuf cnt_out; sb_init(&cnt_out);
                char *argv_cnt[] = { "git", "-C", g_swarm.repo_root, "rev-list", "--count", rng, NULL };
                int crc = run_git_argv(g_swarm.repo_root, argv_cnt, &cnt_out, SWARM_GIT_TIMEOUT_MS);
                if (crc == 0 && cnt_out.data && atoi(pi_trim_inplace(cnt_out.data)) > 0) {
                    has_diff = true;
                    free(w->diff_summary);
                    w->diff_summary = pi_strdup("(committed changes on branch)");
                }
                sb_free(&cnt_out);
            }
            bool qualifies = (w->status == SWARM_DONE && has_diff && (!has_verify || verify_ok[i]));
            if (qualifies) {
                int64_t el = (w->finished_ms >= w->started_ms) ? (w->finished_ms - w->started_ms) : 0;
                if (el < winner_elapsed) {
                    winner_elapsed = el;
                    winner_i = (int)i;
                }
            }
        }
        if (g_swarm.board_path) {
            StrBuf sum;
            sb_init(&sum);
            sb_printf(&sum, "race '%s' finished (%zu candidates, winner=%s)",
                base_name, spawned, winner_i >= 0 ? g_swarm.workers[racer_idxs[winner_i]].name : "none");
            (void)board_append(g_swarm.board_path, "coordinator", "*", "race", sum.data);
            sb_free(&sum);
        }
    }

    StrBuf out;
    sb_init(&out);
    sb_puts(&out, "{\"swarm_id\":");
    json_write_escaped(&out, g_swarm.swarm_id ? g_swarm.swarm_id : "");
    sb_puts(&out, ",\"board_path\":");
    json_write_escaped(&out, g_swarm.board_path ? g_swarm.board_path : "");
    sb_puts(&out, ",\"verify_cmd\":");
    json_write_escaped(&out, has_verify ? verify_cmd : "");
    sb_printf(&out, ",\"wait_aborted\":%s,\"wait_timed_out\":%s,\"recommended_winner\":",
        wait_aborted ? "true" : "false", wait_timed_out ? "true" : "false");
    if (winner_i >= 0) json_write_escaped(&out, g_swarm.workers[racer_idxs[winner_i]].name);
    else sb_puts(&out, "null");
    sb_puts(&out, ",\"racers\":[");
    for (size_t i = 0; i < spawned; i++) {
        SwarmWorker *w = &g_swarm.workers[racer_idxs[i]];
        int64_t end_t = (w->status == SWARM_RUNNING) ? pi_now_ms() : w->finished_ms;
        int64_t el = (w->started_ms > 0 && end_t >= w->started_ms) ? (end_t - w->started_ms) : 0;
        if (i > 0) sb_putc(&out, ',');
        sb_puts(&out, "{\"name\":");
        json_write_escaped(&out, w->name);
        sb_puts(&out, ",\"provider\":");
        json_write_escaped(&out, w->provider ? w->provider : "");
        sb_puts(&out, ",\"model\":");
        json_write_escaped(&out, w->model ? w->model : "");
        sb_puts(&out, ",\"thinking\":");
        json_write_escaped(&out, w->thinking ? w->thinking : "");
        sb_puts(&out, ",\"branch\":");
        json_write_escaped(&out, w->branch ? w->branch : "");
        sb_puts(&out, ",\"worktree_path\":");
        json_write_escaped(&out, w->worktree_path ? w->worktree_path : "");
        sb_puts(&out, ",\"status\":");
        json_write_escaped(&out, status_name(w->status));
        sb_printf(&out, ",\"exit_code\":%d,\"elapsed_ms\":%lld,\"diff_summary\":", w->exit_code, (long long)el);
        json_write_escaped(&out, w->diff_summary ? w->diff_summary : "");
        sb_printf(&out, ",\"verify_ran\":%s,\"verify_ok\":%s,\"verify_exit\":%d,\"verify_ms\":%lld,\"verify_output\":",
            verify_ran[i] ? "true" : "false", verify_ok[i] ? "true" : "false",
            verify_exit[i], (long long)verify_ms[i]);
        json_write_escaped(&out, verify_out[i] ? verify_out[i] : "");
        sb_putc(&out, '}');
        free(verify_out[i]);
    }
    sb_puts(&out, "]}");
    json_free(args);
    return sb_take(&out);
}

static char *tool_swarm_pick(const char *args_json, void *userdata, bool *is_error) {
    (void)userdata;
    if (is_error) *is_error = false;
    if (swarm_depth_env() >= 1) {
        return make_err_json("swarm workers cannot pick race winners (PI_SWARM_DEPTH >= 1)", is_error);
    }

    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) return make_err_json(jerr, is_error);

    const char *winner_name = json_get_str(args, "winner", "");
    const char *mode = json_get_str(args, "mode", "squash");
    bool cleanup_losers = json_get_bool(args, "cleanup_losers", true);
    bool cleanup_winner = json_get_bool(args, "cleanup_winner", false);

    if (!winner_name[0]) {
        json_free(args);
        return make_err_json("swarm_pick requires 'winner'", is_error);
    }
    bool use_merge = (mode && strcmp(mode, "merge") == 0);
    if (!use_merge && mode && strcmp(mode, "squash") != 0) {
        json_free(args);
        return make_err_json("swarm_pick 'mode' must be 'squash' or 'merge'", is_error);
    }

    swarm_poll_workers();
    SwarmWorker *win = find_worker(winner_name);
    if (!win) {
        json_free(args);
        return make_err_json("winner worker not found", is_error);
    }
    if (win->status == SWARM_RUNNING) {
        json_free(args);
        return make_err_json("winner worker is still running", is_error);
    }
    if (!g_swarm.repo_root || !g_swarm.repo_root[0] ||
        !win->workspace_mode || strcmp(win->workspace_mode, "worktree") != 0 ||
        !win->branch || !win->branch[0] || !win->worktree_path || !win->worktree_path[0]) {
        json_free(args);
        return make_err_json("winner worker does not have a git worktree branch", is_error);
    }

    /* Commit dirty changes inside winner worktree if present. */
    if (!win->worktree_cleaned && pi_is_dir(win->worktree_path)) {
        StrBuf st_out;
        sb_init(&st_out);
        char *argv_st[] = { "git", "-C", win->worktree_path, "status", "--porcelain", NULL };
        int src = run_git_argv(win->worktree_path, argv_st, &st_out, SWARM_GIT_TIMEOUT_MS);
        bool dirty = (src == 0 && st_out.data && pi_trim_inplace(st_out.data)[0] != '\0');
        sb_free(&st_out);
        if (dirty) {
            StrBuf gout;
            sb_init(&gout);
            char *argv_add[] = { "git", "-C", win->worktree_path, "add", "-A", NULL };
            int arc = run_git_argv(win->worktree_path, argv_add, &gout, SWARM_GIT_TIMEOUT_MS);
            if (arc != 0) {
                char *msg = pi_strdup(gout.data && gout.data[0] ? pi_trim_inplace(gout.data) : "git add failed");
                sb_free(&gout);
                json_free(args);
                char *res = make_err_json(msg, is_error);
                free(msg);
                return res;
            }
            sb_free(&gout);
            sb_init(&gout);
            char cmsg[128];
            snprintf(cmsg, sizeof(cmsg), "swarm(%s): candidate changes", win->name);
            char *argv_ci[] = {
                "git", "-C", win->worktree_path,
                "-c", "user.name=pi-swarm",
                "-c", "user.email=swarm@pi-c.local",
                "commit", "-m", cmsg, NULL
            };
            int crc = run_git_argv(win->worktree_path, argv_ci, &gout, SWARM_GIT_TIMEOUT_MS);
            if (crc != 0) {
                char *msg = pi_strdup(gout.data && gout.data[0] ? pi_trim_inplace(gout.data) : "git commit failed");
                sb_free(&gout);
                json_free(args);
                char *res = make_err_json(msg, is_error);
                free(msg);
                return res;
            }
            sb_free(&gout);
        }
    }

    /* Check that winner branch has commits ahead of HEAD. */
    char range_buf[256];
    snprintf(range_buf, sizeof(range_buf), "HEAD..%s", win->branch);
    StrBuf cnt_out;
    sb_init(&cnt_out);
    char *argv_cnt[] = { "git", "-C", g_swarm.repo_root, "rev-list", "--count", range_buf, NULL };
    int cnt_rc = run_git_argv(g_swarm.repo_root, argv_cnt, &cnt_out, SWARM_GIT_TIMEOUT_MS);
    int ahead = (cnt_rc == 0 && cnt_out.data) ? atoi(pi_trim_inplace(cnt_out.data)) : 0;
    sb_free(&cnt_out);
    if (ahead <= 0) {
        char ebuf[128];
        snprintf(ebuf, sizeof(ebuf), "winner '%s' has no changes to apply", win->name);
        json_free(args);
        return make_err_json(ebuf, is_error);
    }

    StrBuf merge_out;
    sb_init(&merge_out);
    int mrc = -1;
    if (use_merge) {
        char *argv_m[] = { "git", "-C", g_swarm.repo_root, "merge", "--no-edit", win->branch, NULL };
        mrc = run_git_argv(g_swarm.repo_root, argv_m, &merge_out, SWARM_GIT_TIMEOUT_MS);
        if (mrc != 0) {
            StrBuf ab_out; sb_init(&ab_out);
            char *argv_ab[] = { "git", "-C", g_swarm.repo_root, "merge", "--abort", NULL };
            (void)run_git_argv(g_swarm.repo_root, argv_ab, &ab_out, SWARM_GIT_TIMEOUT_MS);
            sb_free(&ab_out);
        }
    } else {
        char *argv_sq[] = { "git", "-C", g_swarm.repo_root, "merge", "--squash", win->branch, NULL };
        mrc = run_git_argv(g_swarm.repo_root, argv_sq, &merge_out, SWARM_GIT_TIMEOUT_MS);
        if (mrc != 0) {
            StrBuf ab_out; sb_init(&ab_out);
            char *argv_ab[] = { "git", "-C", g_swarm.repo_root, "reset", "--merge", NULL };
            (void)run_git_argv(g_swarm.repo_root, argv_ab, &ab_out, SWARM_GIT_TIMEOUT_MS);
            sb_free(&ab_out);
        }
    }
    if (mrc != 0) {
        char *msg = pi_strdup(merge_out.data && merge_out.data[0] ? pi_trim_inplace(merge_out.data) : "git merge failed");
        sb_free(&merge_out);
        json_free(args);
        char *res = make_err_json(msg, is_error);
        free(msg);
        return res;
    }

    int cleaned = 0;
    if (cleanup_losers) {
        for (size_t i = 0; i < g_swarm.worker_count; i++) {
            SwarmWorker *o = &g_swarm.workers[i];
            if (!o->used || o == win) continue;
            if (o->status == SWARM_RUNNING && o->pid > 0) {
                kill_and_reap_group(o->pid);
                finish_worker_entry(o, SWARM_STOPPED, 137, false);
            }
            if (o->workspace_mode && strcmp(o->workspace_mode, "worktree") == 0 &&
                o->worktree_path && !o->worktree_cleaned) {
                StrBuf gout; sb_init(&gout);
                char *argv_rm[] = { "git", "-C", g_swarm.repo_root, "worktree", "remove", "--force", o->worktree_path, NULL };
                int rc = run_git_argv(g_swarm.repo_root, argv_rm, &gout, SWARM_GIT_TIMEOUT_MS);
                sb_free(&gout);
                if (rc == 0 || !pi_is_dir(o->worktree_path)) {
                    o->worktree_cleaned = true;
                    cleaned++;
                }
            }
            if (o->branch && o->branch[0]) {
                StrBuf gout; sb_init(&gout);
                char *argv_bd[] = { "git", "-C", g_swarm.repo_root, "branch", "-D", o->branch, NULL };
                (void)run_git_argv(g_swarm.repo_root, argv_bd, &gout, SWARM_GIT_TIMEOUT_MS);
                sb_free(&gout);
            }
        }
    }
    if (cleanup_winner && win->worktree_path && !win->worktree_cleaned) {
        StrBuf gout; sb_init(&gout);
        char *argv_rm[] = { "git", "-C", g_swarm.repo_root, "worktree", "remove", "--force", win->worktree_path, NULL };
        int rc = run_git_argv(g_swarm.repo_root, argv_rm, &gout, SWARM_GIT_TIMEOUT_MS);
        sb_free(&gout);
        if (rc == 0 || !pi_is_dir(win->worktree_path)) {
            win->worktree_cleaned = true;
            cleaned++;
        }
        if (win->branch && win->branch[0]) {
            sb_init(&gout);
            char *argv_bd[] = { "git", "-C", g_swarm.repo_root, "branch", "-D", win->branch, NULL };
            (void)run_git_argv(g_swarm.repo_root, argv_bd, &gout, SWARM_GIT_TIMEOUT_MS);
            sb_free(&gout);
        }
    }
    if (cleaned > 0) {
        StrBuf gout; sb_init(&gout);
        char *argv_pr[] = { "git", "-C", g_swarm.repo_root, "worktree", "prune", NULL };
        (void)run_git_argv(g_swarm.repo_root, argv_pr, &gout, SWARM_GIT_TIMEOUT_MS);
        sb_free(&gout);
    }

    if (g_swarm.board_path) {
        StrBuf note;
        sb_init(&note);
        sb_printf(&note, "picked winner '%s' (%s, cleaned=%d)", win->name, use_merge ? "merge" : "squash", cleaned);
        (void)board_append(g_swarm.board_path, "coordinator", "*", "pick", note.data);
        sb_free(&note);
    }

    StrBuf out;
    sb_init(&out);
    sb_puts(&out, "{\"ok\":true,\"winner\":");
    json_write_escaped(&out, win->name);
    sb_puts(&out, ",\"branch\":");
    json_write_escaped(&out, win->branch);
    sb_puts(&out, ",\"mode\":");
    json_write_escaped(&out, use_merge ? "merge" : "squash");
    sb_printf(&out, ",\"cleaned_worktrees\":%d,\"output\":", cleaned);
    json_write_escaped(&out, merge_out.data ? pi_trim_inplace(merge_out.data) : "");
    sb_putc(&out, '}');
    sb_free(&merge_out);
    json_free(args);
    return sb_take(&out);
}

static char *tool_swarm_stop(const char *args_json, void *userdata, bool *is_error) {
    (void)userdata;
    if (is_error) *is_error = false;
    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) return make_err_json(jerr, is_error);

    const char *name = json_get_str(args, "name", NULL);
    bool all = json_get_bool(args, "all", false);
    bool cleanup = json_get_bool(args, "cleanup_worktrees", false);

    if (!all && (!name || !name[0])) {
        json_free(args);
        return make_err_json("swarm_stop requires 'name' or all: true", is_error);
    }

    int stopped_n = 0;
    int cleaned_n = 0;
    int cleanup_errors = 0;
    bool found_any = false;

    for (size_t i = 0; i < g_swarm.worker_count; i++) {
        SwarmWorker *w = &g_swarm.workers[i];
        if (!w->used) continue;
        if (!all && strcmp(w->name, name) != 0) continue;
        found_any = true;

        if (w->status == SWARM_RUNNING) {
            if (w->pid > 0) kill_and_reap_group(w->pid);
            finish_worker_entry(w, SWARM_STOPPED, 137, false);
            stopped_n++;
        }
        if (cleanup && w->workspace_mode && strcmp(w->workspace_mode, "worktree") == 0 &&
            w->worktree_path && !w->worktree_cleaned && g_swarm.repo_root) {
            StrBuf gout;
            sb_init(&gout);
            char *argv_rm[] = { "git", "-C", g_swarm.repo_root, "worktree", "remove", "--force", w->worktree_path, NULL };
            int rc = run_git_argv(g_swarm.repo_root, argv_rm, &gout, SWARM_GIT_TIMEOUT_MS);
            sb_free(&gout);
            if (rc == 0 || !pi_is_dir(w->worktree_path)) {
                w->worktree_cleaned = true;
                cleaned_n++;
            } else {
                cleanup_errors++;
            }
        }
    }

    if (cleanup && g_swarm.repo_root) {
        StrBuf gout;
        sb_init(&gout);
        char *argv_pr[] = { "git", "-C", g_swarm.repo_root, "worktree", "prune", NULL };
        (void)run_git_argv(g_swarm.repo_root, argv_pr, &gout, SWARM_GIT_TIMEOUT_MS);
        sb_free(&gout);
    }

    json_free(args);

    if (!all && !found_any) {
        return make_err_json("worker not found", is_error);
    }

    StrBuf out;
    sb_init(&out);
    sb_printf(&out, "{\"stopped\":%d,\"cleaned_worktrees\":%d,\"cleanup_errors\":%d}",
        stopped_n, cleaned_n, cleanup_errors);
    return sb_take(&out);
}

static char *rpc_swarm_status(const char *params_json, void *userdata, bool *is_error) {
    (void)userdata;
    if (is_error) *is_error = false;
    bool include_output = true;
    if (params_json && params_json[0]) {
        char jerr[128];
        JsonVal *v = json_parse(params_json, jerr, sizeof(jerr));
        if (v) {
            include_output = json_get_bool(v, "include_output", true);
            json_free(v);
        }
    }
    return build_status_json(include_output);
}

static char *rpc_swarm_board(const char *params_json, void *userdata, bool *is_error) {
    return tool_swarm_read(params_json, userdata, is_error);
}

static char *rpc_swarm_spawn(const char *params_json, void *userdata, bool *is_error) {
    return tool_swarm_spawn(params_json, userdata, is_error);
}

static char *rpc_swarm_post(const char *params_json, void *userdata, bool *is_error) {
    return tool_swarm_post(params_json, userdata, is_error);
}

static char *rpc_swarm_stop(const char *params_json, void *userdata, bool *is_error) {
    return tool_swarm_stop(params_json, userdata, is_error);
}

static char *rpc_swarm_race(const char *params_json, void *userdata, bool *is_error) {
    return tool_swarm_race(params_json, userdata, is_error);
}

static char *rpc_swarm_pick(const char *params_json, void *userdata, bool *is_error) {
    return tool_swarm_pick(params_json, userdata, is_error);
}

static int swarm_cmd(const char *args, void *userdata) {
    const char *a = args ? args : "";
    while (*a == ' ' || *a == '\t') a++;

    if (!a[0] || strcmp(a, "status") == 0) {
        swarm_poll_workers();
        if (!g_swarm.swarm_id) {
            printf("No active swarm. Use /swarm start <goal> or ask the agent to call swarm_spawn.\n");
            return 0;
        }
        printf("Swarm %s", g_swarm.swarm_id);
        if (g_swarm.goal && g_swarm.goal[0]) printf(" - %s", g_swarm.goal);
        printf("\nBoard: %s\n", g_swarm.board_path ? g_swarm.board_path : "(none)");
        if (g_swarm.worker_count == 0) {
            printf("(no workers spawned yet)\n");
            return 0;
        }
        for (size_t i = 0; i < g_swarm.worker_count; i++) {
            SwarmWorker *w = &g_swarm.workers[i];
            if (!w->used) continue;
            printf("  - %s [%s] %s%s%s%s%s (%s)\n",
                w->name, status_name(w->status),
                w->provider ? w->provider : "",
                (w->provider && w->model) ? "/" : "",
                w->model ? w->model : "default",
                w->thinking ? ":" : "",
                w->thinking ? w->thinking : "",
                w->workspace_mode ? w->workspace_mode : "inherit");
        }
        return 0;
    }

    if (pi_starts_with(a, "start")) {
        const char *goal = a + 5;
        while (*goal == ' ' || *goal == '\t') goal++;
        char ebuf[256];
        if (!ensure_swarm(resolve_cwd(userdata), goal, ebuf, sizeof(ebuf))) {
            printf("Error: %s\n", ebuf);
            return 1;
        }
        printf("Started swarm %s\nBoard: %s\n", g_swarm.swarm_id, g_swarm.board_path);
        return 0;
    }

    if (pi_starts_with(a, "board")) {
        int limit = 20;
        const char *rest = a + 5;
        while (*rest == ' ' || *rest == '\t') rest++;
        if (rest[0]) limit = atoi(rest);
        const char *bp = active_board_path(resolve_cwd(userdata));
        if (!bp || !pi_file_exists(bp)) {
            printf("(swarm board is empty)\n");
            return 0;
        }
        char *entries = board_read_json(bp, 0, limit, NULL);
        char jerr[128];
        JsonVal *arr = json_parse(entries ? entries : "[]", jerr, sizeof(jerr));
        free(entries);
        if (!arr || arr->type != JSON_ARR || json_arr_len(arr) == 0) {
            if (arr) json_free(arr);
            printf("(swarm board is empty)\n");
            return 0;
        }
        size_t n = json_arr_len(arr);
        for (size_t i = 0; i < n; i++) {
            JsonVal *it = json_arr_get(arr, i);
            int64_t seq = (int64_t)json_get_num(it, "seq", 0);
            const char *from = json_get_str(it, "from", "?");
            const char *to = json_get_str(it, "to", "*");
            const char *kind = json_get_str(it, "kind", "note");
            const char *text = json_get_str(it, "text", "");
            printf("#%lld [%s] %s -> %s: %s\n", (long long)seq, kind, from, to, text);
        }
        json_free(arr);
        return 0;
    }

    if (pi_starts_with(a, "stop")) {
        bool cleanup = (strstr(a, "--cleanup") != NULL);
        char args_buf[128];
        snprintf(args_buf, sizeof(args_buf), "{\"all\":true,\"cleanup_worktrees\":%s}", cleanup ? "true" : "false");
        bool err = false;
        char *res = tool_swarm_stop(args_buf, userdata, &err);
        printf("%s\n", res ? res : "");
        free(res);
        return err ? 1 : 0;
    }

    if (pi_starts_with(a, "race")) {
        const char *rest = a + 4;
        while (*rest == ' ' || *rest == '\t') rest++;
        if (!rest[0]) {
            printf("Usage: /swarm race <name> <brief>\n");
            return 1;
        }
        const char *sp = rest;
        while (*sp && *sp != ' ' && *sp != '\t') sp++;
        char rname[32];
        size_t nl = (size_t)(sp - rest);
        if (nl >= sizeof(rname)) nl = sizeof(rname) - 1;
        memcpy(rname, rest, nl);
        rname[nl] = '\0';
        while (*sp == ' ' || *sp == '\t') sp++;
        if (!sp[0]) {
            printf("Usage: /swarm race <name> <brief>\n");
            return 1;
        }
        StrBuf jb;
        sb_init(&jb);
        sb_puts(&jb, "{\"name\":");
        json_write_escaped(&jb, rname);
        sb_puts(&jb, ",\"brief\":");
        json_write_escaped(&jb, sp);
        sb_puts(&jb, ",\"wait\":false}");
        bool err = false;
        char *res = tool_swarm_race(jb.data, userdata, &err);
        sb_free(&jb);
        printf("%s\n", res ? res : "");
        free(res);
        return err ? 1 : 0;
    }

    if (pi_starts_with(a, "pick")) {
        const char *rest = a + 4;
        while (*rest == ' ' || *rest == '\t') rest++;
        if (!rest[0]) {
            printf("Usage: /swarm pick <winner> [--merge] [--keep-losers] [--cleanup-winner]\n");
            return 1;
        }
        const char *sp = rest;
        while (*sp && *sp != ' ' && *sp != '\t') sp++;
        char wname[32];
        size_t nl = (size_t)(sp - rest);
        if (nl >= sizeof(wname)) nl = sizeof(wname) - 1;
        memcpy(wname, rest, nl);
        wname[nl] = '\0';
        bool use_merge = (strstr(sp, "--merge") != NULL);
        bool keep_losers = (strstr(sp, "--keep-losers") != NULL);
        bool clean_winner = (strstr(sp, "--cleanup-winner") != NULL);
        StrBuf jb;
        sb_init(&jb);
        sb_puts(&jb, "{\"winner\":");
        json_write_escaped(&jb, wname);
        sb_printf(&jb, ",\"mode\":\"%s\",\"cleanup_losers\":%s,\"cleanup_winner\":%s}",
            use_merge ? "merge" : "squash",
            keep_losers ? "false" : "true",
            clean_winner ? "true" : "false");
        bool err = false;
        char *res = tool_swarm_pick(jb.data, userdata, &err);
        sb_free(&jb);
        printf("%s\n", res ? res : "");
        free(res);
        return err ? 1 : 0;
    }

    printf("Usage: /swarm [status|start <goal>|board [n]|race <name> <brief>|pick <winner> [--merge] [--keep-losers] [--cleanup-winner]|stop [--cleanup]|help]\n");
    return 0;
}

static void hook_session_start(PiExtContext *ctx, void *userdata) {
    (void)userdata;
    g_swarm.ctx = ctx;
    const char *wname = swarm_worker_env();
    if (wname && ctx && ctx->append_system_note) {
        StrBuf note;
        sb_init(&note);
        sb_printf(&note,
            "Swarm worker mode active. Worker name: %s. Swarm ID: %s. "
            "Use swarm_read and swarm_post to coordinate with the coordinator and sibling workers. "
            "You cannot spawn nested swarm workers.",
            wname, swarm_id_env() ? swarm_id_env() : "unknown");
        ctx->append_system_note(note.data, ctx->host_ctx);
        sb_free(&note);
    }
}

static void hook_before_turn(PiExtContext *ctx, const char *user_prompt, PiExtHookResult *out, void *userdata) {
    (void)ctx;
    (void)user_prompt;
    (void)userdata;
    if (!out || swarm_depth_env() >= 1 || g_swarm.worker_count == 0) return;

    swarm_poll_workers();
    int running = 0, done = 0, err = 0;
    for (size_t i = 0; i < g_swarm.worker_count; i++) {
        if (!g_swarm.workers[i].used) continue;
        if (g_swarm.workers[i].status == SWARM_RUNNING) running++;
        else if (g_swarm.workers[i].status == SWARM_DONE) done++;
        else if (g_swarm.workers[i].status == SWARM_ERROR) err++;
    }
    StrBuf sb;
    sb_init(&sb);
    sb_printf(&sb, "[swarm %s: %d running, %d done, %d error]",
        g_swarm.swarm_id ? g_swarm.swarm_id : "active", running, done, err);
    out->inject_text = sb_take(&sb);
}

static void hook_session_shutdown(PiExtContext *ctx, void *userdata) {
    (void)userdata;
    if (g_swarm.ctx == ctx || g_swarm.ctx == NULL) {
        swarm_reset_state();
    }
}

PI_EXTENSION(swarm) {
    api->set_metadata(api, "swarm", "1.0.0",
        "Coordinator + parallel workers in isolated git worktrees with shared message board and model mixing");

    void *rt_ud = api->runtime;

    PiExtTool t_spawn = {
        "swarm_spawn",
        "Spawn one or more parallel swarm workers in isolated git worktrees (or inherited cwd). Supports per-worker model/thinking mixing (e.g. 'provider/model:low') and sharded 'tasks' arrays.",
        "{\"type\":\"object\",\"properties\":{"
            "\"name\":{\"type\":\"string\",\"description\":\"Worker name (1-24 chars [a-z0-9_-], starting with [a-z0-9])\"},"
            "\"brief\":{\"type\":\"string\",\"description\":\"Clear assignment describing what the worker owns and what done looks like\"},"
            "\"tasks\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":\"Optional slice tasks to fan out as <name>-1..<name>-N\"},"
            "\"model\":{\"type\":\"string\",\"description\":\"Optional model spec: provider/model:thinking, provider/model, model:thinking, or model id\"},"
            "\"provider\":{\"type\":\"string\",\"description\":\"Optional explicit provider override\"},"
            "\"thinking\":{\"type\":\"string\",\"enum\":[\"off\",\"minimal\",\"low\",\"medium\",\"high\",\"xhigh\"],\"description\":\"Optional explicit thinking level\"},"
            "\"role\":{\"type\":\"string\",\"description\":\"Short worker role label\"},"
            "\"workspace\":{\"type\":\"string\",\"enum\":[\"worktree\",\"inherit\"],\"description\":\"Workspace isolation mode (default: worktree inside git repos)\"},"
            "\"no_tools\":{\"type\":\"boolean\",\"description\":\"Disable tools for the worker\"},"
            "\"timeout_ms\":{\"type\":\"integer\",\"description\":\"Worker timeout in ms (1000-900000, default 300000)\"}"
        "},\"required\":[\"name\",\"brief\"]}",
        tool_swarm_spawn, rt_ud, false
    };
    api->register_tool(api, &t_spawn);

    PiExtTool t_post = {
        "swarm_post",
        "Post a message to the shared swarm board. Set wake:true to send a follow-up turn to a finished worker.",
        "{\"type\":\"object\",\"properties\":{"
            "\"text\":{\"type\":\"string\",\"description\":\"Message content\"},"
            "\"to\":{\"type\":\"string\",\"description\":\"Recipient worker name, 'coordinator', or '*' (default)\"},"
            "\"kind\":{\"type\":\"string\",\"description\":\"Message kind (note, question, done, blocker, etc.)\"},"
            "\"from\":{\"type\":\"string\",\"description\":\"Optional sender override\"},"
            "\"wake\":{\"type\":\"boolean\",\"description\":\"Wake recipient worker with a follow-up turn if not running\"}"
        "},\"required\":[\"text\"]}",
        tool_swarm_post, rt_ud, false
    };
    api->register_tool(api, &t_post);

    PiExtTool t_read = {
        "swarm_read",
        "Read messages from the shared swarm message board.",
        "{\"type\":\"object\",\"properties\":{"
            "\"since_seq\":{\"type\":\"integer\",\"description\":\"Only return entries with seq > since_seq\"},"
            "\"limit\":{\"type\":\"integer\",\"description\":\"Max entries to return (default 50, max 500)\"},"
            "\"to\":{\"type\":\"string\",\"description\":\"Optional filter by recipient/sender name\"}"
        "}}",
        tool_swarm_read, rt_ud, true
    };
    api->register_tool(api, &t_read);

    PiExtTool t_wait = {
        "swarm_wait",
        "Wait for running swarm workers to finish (abort-aware and non-blocking to RPC polling).",
        "{\"type\":\"object\",\"properties\":{"
            "\"names\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":\"Optional subset of worker names to wait for\"},"
            "\"timeout_ms\":{\"type\":\"integer\",\"description\":\"Wait timeout in ms (default 300000)\"}"
        "}}",
        tool_swarm_wait, rt_ud, true
    };
    api->register_tool(api, &t_wait);

    PiExtTool t_stop = {
        "swarm_stop",
        "Stop one or all swarm workers and optionally remove their git worktrees.",
        "{\"type\":\"object\",\"properties\":{"
            "\"name\":{\"type\":\"string\",\"description\":\"Worker name to stop\"},"
            "\"all\":{\"type\":\"boolean\",\"description\":\"Stop all workers\"},"
            "\"cleanup_worktrees\":{\"type\":\"boolean\",\"description\":\"Remove git worktrees and prune\"}"
        "}}",
        tool_swarm_stop, rt_ud, false
    };
    api->register_tool(api, &t_stop);

    PiExtTool t_race = {
        "swarm_race",
        "Run a Best-of-N race across isolated git worktrees, optionally verify each candidate with verify_cmd, and recommend the fastest passing winner.",
        "{\"type\":\"object\",\"properties\":{"
            "\"name\":{\"type\":\"string\",\"description\":\"Base race name (1-18 chars [a-z0-9_-], starting with [a-z0-9])\"},"
            "\"brief\":{\"type\":\"string\",\"description\":\"Shared task brief for all competing candidates\"},"
            "\"candidates\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":\"Optional 2-6 model specs (e.g. ['fireworks-ai/fw-deepseek-ultrafast','fireworks-ai/fw-glm-ultrafast'])\"},"
            "\"count\":{\"type\":\"integer\",\"description\":\"Number of racers when candidates is omitted (2-6, default 3)\"},"
            "\"model\":{\"type\":\"string\",\"description\":\"Optional default model spec\"},"
            "\"provider\":{\"type\":\"string\",\"description\":\"Optional default provider\"},"
            "\"thinking\":{\"type\":\"string\",\"enum\":[\"off\",\"minimal\",\"low\",\"medium\",\"high\",\"xhigh\"],\"description\":\"Optional default thinking level\"},"
            "\"verify_cmd\":{\"type\":\"string\",\"description\":\"Optional shell command run in each finished racer worktree\"},"
            "\"wait\":{\"type\":\"boolean\",\"description\":\"Wait for racers and run verification (default true)\"},"
            "\"timeout_ms\":{\"type\":\"integer\",\"description\":\"Worker timeout in ms (default 300000)\"},"
            "\"verify_timeout_ms\":{\"type\":\"integer\",\"description\":\"Verify command timeout in ms (1000-300000, default 60000)\"}"
        "},\"required\":[\"name\",\"brief\"]}",
        tool_swarm_race, rt_ud, false
    };
    api->register_tool(api, &t_race);

    PiExtTool t_pick = {
        "swarm_pick",
        "Apply a winning swarm worktree candidate (squash or merge) into the repository root and optionally clean up loser worktrees and branches.",
        "{\"type\":\"object\",\"properties\":{"
            "\"winner\":{\"type\":\"string\",\"description\":\"Name of the winning worker\"},"
            "\"mode\":{\"type\":\"string\",\"enum\":[\"squash\",\"merge\"],\"description\":\"How to apply the winner branch (default 'squash')\"},"
            "\"cleanup_losers\":{\"type\":\"boolean\",\"description\":\"Remove loser worktrees and branches (default true)\"},"
            "\"cleanup_winner\":{\"type\":\"boolean\",\"description\":\"Remove winner worktree and branch after applying (default false)\"}"
        "},\"required\":[\"winner\"]}",
        tool_swarm_pick, rt_ud, false
    };
    api->register_tool(api, &t_pick);

    PiExtCommand cmd = {
        "swarm",
        "Manage swarm mode (/swarm [status|start <goal>|board [n]|race <name> <brief>|pick <winner>|stop [--cleanup]|help])",
        swarm_cmd, rt_ud
    };
    api->register_command(api, &cmd);

    if (api->register_rpc_command) {
        PiExtRpcCommand r1 = { "swarm_status", "Get swarm status and worker states", rpc_swarm_status, rt_ud };
        PiExtRpcCommand r2 = { "swarm_board",  "Read swarm message board entries",  rpc_swarm_board,  rt_ud };
        PiExtRpcCommand r3 = { "swarm_spawn",  "Spawn swarm worker(s)",             rpc_swarm_spawn,  rt_ud };
        PiExtRpcCommand r4 = { "swarm_post",   "Post message to swarm board",       rpc_swarm_post,   rt_ud };
        PiExtRpcCommand r5 = { "swarm_stop",   "Stop swarm worker(s)",              rpc_swarm_stop,   rt_ud };
        PiExtRpcCommand r6 = { "swarm_race",   "Run Best-of-N swarm race",          rpc_swarm_race,   rt_ud };
        PiExtRpcCommand r7 = { "swarm_pick",   "Pick and apply winning candidate",  rpc_swarm_pick,   rt_ud };
        api->register_rpc_command(api, &r1);
        api->register_rpc_command(api, &r2);
        api->register_rpc_command(api, &r3);
        api->register_rpc_command(api, &r4);
        api->register_rpc_command(api, &r5);
        api->register_rpc_command(api, &r6);
        api->register_rpc_command(api, &r7);
    }

    PiExtHooks hooks;
    memset(&hooks, 0, sizeof(hooks));
    hooks.on_session_start = hook_session_start;
    hooks.on_before_turn = hook_before_turn;
    hooks.on_session_shutdown = hook_session_shutdown;
    hooks.userdata = rt_ud;
    api->register_hooks(api, &hooks);
}
