#include "pi_ext.h"
#include "../src/json.h"
#include "../src/str.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CKPT_MAX 64

typedef struct CkptEntry {
    int id;
    char tree_hash[48];
    char label[128];
    char repo_root[512];
    int64_t created_ms;
} CkptEntry;

static CkptEntry g_ckpts[CKPT_MAX];
static int g_ckpt_count = 0;
static int g_ckpt_next_id = 1;
static int g_ckpt_tmp_seq = 0;
static char g_ckpt_cwd[512] = "";
static bool g_turn_auto_saved = false;

static int ckpt_run_git(
    const char *cwd,
    const char *git_index_file,
    char *const argv[],
    StrBuf *out,
    StrBuf *err_out
) {
    int out_p[2], err_p[2];
    if (pipe(out_p) != 0) return -1;
    if (pipe(err_p) != 0) {
        close(out_p[0]); close(out_p[1]);
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        return -1;
    }

    if (pid == 0) {
        if (cwd && cwd[0] && chdir(cwd) != 0) _exit(126);
        if (git_index_file && git_index_file[0]) setenv("GIT_INDEX_FILE", git_index_file, 1);
        dup2(out_p[1], STDOUT_FILENO);
        dup2(err_p[1], STDERR_FILENO);
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        execvp("git", argv);
        _exit(127);
    }

    close(out_p[1]);
    close(err_p[1]);
    fcntl(out_p[0], F_SETFL, O_NONBLOCK);
    fcntl(err_p[0], F_SETFL, O_NONBLOCK);

    bool eof_out = false, eof_err = false;
    char buf[4096];
    const size_t cap_max = 256 * 1024;

    while (!eof_out || !eof_err) {
        struct pollfd pfds[2];
        int nf = 0;
        int oi = -1, ei = -1;
        if (!eof_out) { oi = nf; pfds[nf].fd = out_p[0]; pfds[nf].events = POLLIN; pfds[nf].revents = 0; nf++; }
        if (!eof_err) { ei = nf; pfds[nf].fd = err_p[0]; pfds[nf].events = POLLIN; pfds[nf].revents = 0; nf++; }
        if (nf == 0) break;
        int pr = poll(pfds, (nfds_t)nf, 100);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (oi >= 0 && (pfds[oi].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n;
            while ((n = read(out_p[0], buf, sizeof(buf))) > 0) {
                if (out && out->len < cap_max) {
                    size_t take = (size_t)n;
                    if (out->len + take > cap_max) take = cap_max - out->len;
                    sb_putn(out, buf, take);
                }
            }
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) eof_out = true;
        }
        if (ei >= 0 && (pfds[ei].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n;
            while ((n = read(err_p[0], buf, sizeof(buf))) > 0) {
                if (err_out && err_out->len < cap_max) {
                    size_t take = (size_t)n;
                    if (err_out->len + take > cap_max) take = cap_max - err_out->len;
                    sb_putn(err_out, buf, take);
                }
            }
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) eof_err = true;
        }
    }

    close(out_p[0]);
    close(err_p[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static const char *effective_cwd(void) {
    if (g_ckpt_cwd[0]) return g_ckpt_cwd;
    return ".";
}

static char *ckpt_repo_root(const char *cwd) {
    char *argv[] = { (char *)"git", (char *)"rev-parse", (char *)"--show-toplevel", NULL };
    StrBuf out;
    sb_init(&out);
    int rc = ckpt_run_git(cwd, NULL, argv, &out, NULL);
    if (rc != 0 || out.len == 0) {
        sb_free(&out);
        return NULL;
    }
    char *s = sb_take(&out);
    return pi_trim_inplace(s);
}

static char *ckpt_git_dir(const char *repo_root) {
    char *argv[] = { (char *)"git", (char *)"rev-parse", (char *)"--git-dir", NULL };
    StrBuf out;
    sb_init(&out);
    int rc = ckpt_run_git(repo_root, NULL, argv, &out, NULL);
    if (rc != 0 || out.len == 0) {
        sb_free(&out);
        return NULL;
    }
    char *s = pi_trim_inplace(sb_take(&out));
    if (s[0] == '/') return s;
    char *abs = pi_path_join(repo_root, s);
    free(s);
    return abs;
}

static bool copy_file_bytes(const char *src, const char *dst) {
    int in_fd = open(src, O_RDONLY);
    if (in_fd < 0) return false;
    int out_fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (out_fd < 0) {
        close(in_fd);
        return false;
    }
    char buf[8192];
    ssize_t n;
    bool ok = true;
    while ((n = read(in_fd, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out_fd, buf + off, (size_t)(n - off));
            if (w <= 0) {
                if (w < 0 && errno == EINTR) continue;
                ok = false;
                break;
            }
            off += w;
        }
        if (!ok) break;
    }
    if (n < 0) ok = false;
    close(in_fd);
    close(out_fd);
    if (!ok) unlink(dst);
    return ok;
}

static bool ckpt_capture_tree(const char *repo_root, char out_hash[48], StrBuf *err_out) {
    char *git_dir = ckpt_git_dir(repo_root);
    if (!git_dir) {
        if (err_out) sb_puts(err_out, "failed to locate git directory");
        return false;
    }

    char tmp_idx[128];
    snprintf(tmp_idx, sizeof(tmp_idx), "/tmp/pi_ckpt_idx_%ld_%d", (long)getpid(), ++g_ckpt_tmp_seq);
    unlink(tmp_idx);

    char *real_idx = pi_path_join(git_dir, "index");
    free(git_dir);
    if (pi_file_exists(real_idx)) {
        (void)copy_file_bytes(real_idx, tmp_idx);
    }
    free(real_idx);

    char *add_argv[] = { (char *)"git", (char *)"add", (char *)"-A", NULL };
    int rc = ckpt_run_git(repo_root, tmp_idx, add_argv, NULL, err_out);
    if (rc != 0) {
        unlink(tmp_idx);
        return false;
    }

    char *wt_argv[] = { (char *)"git", (char *)"write-tree", NULL };
    StrBuf hash_sb;
    sb_init(&hash_sb);
    rc = ckpt_run_git(repo_root, tmp_idx, wt_argv, &hash_sb, err_out);
    unlink(tmp_idx);
    if (rc != 0 || hash_sb.len < 7) {
        sb_free(&hash_sb);
        return false;
    }
    char *h = pi_trim_inplace(sb_take(&hash_sb));
    snprintf(out_hash, 48, "%s", h);
    free(h);
    return true;
}

static CkptEntry *ckpt_store(const char *repo_root, const char *tree_hash, const char *label) {
    if (g_ckpt_count >= CKPT_MAX) {
        memmove(&g_ckpts[0], &g_ckpts[1], (CKPT_MAX - 1) * sizeof(CkptEntry));
        g_ckpt_count = CKPT_MAX - 1;
    }
    CkptEntry *e = &g_ckpts[g_ckpt_count++];
    memset(e, 0, sizeof(*e));
    e->id = g_ckpt_next_id++;
    snprintf(e->tree_hash, sizeof(e->tree_hash), "%s", tree_hash);
    snprintf(e->label, sizeof(e->label), "%s", (label && label[0]) ? label : "manual");
    snprintf(e->repo_root, sizeof(e->repo_root), "%s", repo_root);
    e->created_ms = pi_epoch_ms();
    return e;
}

static CkptEntry *ckpt_find_by_id(int id) {
    for (int i = g_ckpt_count - 1; i >= 0; i--) {
        if (g_ckpts[i].id == id) return &g_ckpts[i];
    }
    return NULL;
}

static CkptEntry *ckpt_find_latest(bool skip_before_undo) {
    for (int i = g_ckpt_count - 1; i >= 0; i--) {
        if (skip_before_undo && strcmp(g_ckpts[i].label, "before-undo") == 0) continue;
        return &g_ckpts[i];
    }
    return g_ckpt_count > 0 ? &g_ckpts[g_ckpt_count - 1] : NULL;
}

static bool is_safe_rel_path(const char *rel) {
    if (!rel || !rel[0]) return false;
    if (rel[0] == '/') return false;
    const char *p = rel;
    while (*p) {
        if (p[0] == '.' && p[1] == '.' && (p[2] == '\0' || p[2] == '/')) return false;
        const char *sl = strchr(p, '/');
        if (!sl) break;
        p = sl + 1;
    }
    return true;
}

static bool ckpt_restore_entry(const CkptEntry *target, bool skip_backup, StrBuf *summary_out, StrBuf *err_out) {
    char cur_hash[48] = {0};
    if (!ckpt_capture_tree(target->repo_root, cur_hash, err_out)) return false;

    int backup_id = 0;
    if (!skip_backup && strcmp(cur_hash, target->tree_hash) != 0) {
        CkptEntry *b = ckpt_store(target->repo_root, cur_hash, "before-undo");
        backup_id = b->id;
    }

    /* Delete files added after the target snapshot. */
    char *diff_z_argv[] = {
        (char *)"git", (char *)"diff", (char *)"--name-only", (char *)"-z",
        (char *)"--diff-filter=A", (char *)target->tree_hash, cur_hash, NULL
    };
    StrBuf added_buf;
    sb_init(&added_buf);
    int rc = ckpt_run_git(target->repo_root, NULL, diff_z_argv, &added_buf, err_out);
    int removed_files = 0;
    if (rc == 0 && added_buf.data && added_buf.len > 0) {
        size_t pos = 0;
        while (pos < added_buf.len) {
            const char *rel = added_buf.data + pos;
            size_t rlen = strlen(rel);
            if (rlen > 0 && is_safe_rel_path(rel)) {
                char *full = pi_path_join(target->repo_root, rel);
                if (unlink(full) == 0) removed_files++;
                free(full);
            }
            pos += rlen + 1;
        }
    }
    sb_free(&added_buf);

    /* Restore all files from target tree using a temporary index. */
    char tmp_idx[128];
    snprintf(tmp_idx, sizeof(tmp_idx), "/tmp/pi_ckpt_idx_%ld_%d", (long)getpid(), ++g_ckpt_tmp_seq);
    unlink(tmp_idx);

    char *rt_argv[] = { (char *)"git", (char *)"read-tree", (char *)target->tree_hash, NULL };
    rc = ckpt_run_git(target->repo_root, tmp_idx, rt_argv, NULL, err_out);
    if (rc != 0) {
        unlink(tmp_idx);
        return false;
    }

    char *co_argv[] = { (char *)"git", (char *)"checkout-index", (char *)"-a", (char *)"-f", NULL };
    rc = ckpt_run_git(target->repo_root, tmp_idx, co_argv, NULL, err_out);
    unlink(tmp_idx);
    if (rc != 0) return false;

    char *stat_argv[] = { (char *)"git", (char *)"diff", (char *)"--stat", cur_hash, (char *)target->tree_hash, NULL };
    StrBuf stat_sb;
    sb_init(&stat_sb);
    (void)ckpt_run_git(target->repo_root, NULL, stat_argv, &stat_sb, NULL);

    if (summary_out) {
        sb_printf(summary_out, "Restored checkpoint #%d (%s, %.10s)", target->id, target->label, target->tree_hash);
        if (removed_files > 0) sb_printf(summary_out, ", removed %d added file(s)", removed_files);
        if (backup_id > 0) sb_printf(summary_out, " [backup saved as #%d]", backup_id);
        sb_putc(summary_out, '\n');
        if (stat_sb.len > 0) sb_puts(summary_out, stat_sb.data);
        else sb_puts(summary_out, "(no file differences)");
    }
    sb_free(&stat_sb);
    return true;
}

static char *ckpt_format_list(void) {
    StrBuf sb;
    sb_init(&sb);
    if (g_ckpt_count == 0) {
        sb_puts(&sb, "(no checkpoints saved)");
        return sb_take(&sb);
    }
    for (int i = g_ckpt_count - 1; i >= 0; i--) {
        sb_printf(&sb, "#%d  %.10s  %s\n", g_ckpts[i].id, g_ckpts[i].tree_hash, g_ckpts[i].label);
    }
    return sb_take(&sb);
}

static char *ckpt_execute(const char *args_json, void *userdata, bool *is_error) {
    (void)userdata;
    if (is_error) *is_error = false;
    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) {
        if (is_error) *is_error = true;
        return pi_strdup(jerr);
    }
    const char *action = json_get_str(args, "action", "list");
    const char *label = json_get_str(args, "label", "manual");
    int id = (int)json_get_num(args, "id", 0);
    bool skip_backup = json_get_bool(args, "skip_backup", false);
    char *act_copy = pi_strdup(action);
    char *lbl_copy = pi_strdup(label);
    json_free(args);

    if (strcmp(act_copy, "list") == 0) {
        free(act_copy); free(lbl_copy);
        return ckpt_format_list();
    }

    if (strcmp(act_copy, "save") == 0) {
        char *root = ckpt_repo_root(effective_cwd());
        if (!root) {
            free(act_copy); free(lbl_copy);
            if (is_error) *is_error = true;
            return pi_strdup("checkpoint requires a git repository.");
        }
        char hash[48] = {0};
        StrBuf err; sb_init(&err);
        bool ok = ckpt_capture_tree(root, hash, &err);
        if (!ok) {
            if (is_error) *is_error = true;
            StrBuf msg; sb_init(&msg);
            sb_printf(&msg, "Failed to save checkpoint: %s", err.len ? err.data : "git error");
            sb_free(&err); free(root); free(act_copy); free(lbl_copy);
            return sb_take(&msg);
        }
        sb_free(&err);
        CkptEntry *e = ckpt_store(root, hash, lbl_copy);
        free(root); free(act_copy); free(lbl_copy);
        StrBuf out; sb_init(&out);
        sb_printf(&out, "Saved checkpoint #%d (%.10s): %s", e->id, e->tree_hash, e->label);
        return sb_take(&out);
    }

    if (strcmp(act_copy, "diff") == 0) {
        CkptEntry *target = id > 0 ? ckpt_find_by_id(id) : ckpt_find_latest(true);
        free(act_copy); free(lbl_copy);
        if (!target) {
            if (is_error) *is_error = true;
            return pi_strdup(id > 0 ? "checkpoint not found." : "no checkpoints saved.");
        }
        char cur_hash[48] = {0};
        StrBuf err; sb_init(&err);
        if (!ckpt_capture_tree(target->repo_root, cur_hash, &err)) {
            if (is_error) *is_error = true;
            char *r = err.len ? sb_take(&err) : pi_strdup("failed to compute current state");
            sb_free(&err);
            return r;
        }
        sb_free(&err);
        char *diff_argv[] = { (char *)"git", (char *)"diff", (char *)"--stat", target->tree_hash, cur_hash, NULL };
        StrBuf out; sb_init(&out);
        (void)ckpt_run_git(target->repo_root, NULL, diff_argv, &out, NULL);
        StrBuf msg; sb_init(&msg);
        sb_printf(&msg, "Diff since checkpoint #%d (%s, %.10s):\n", target->id, target->label, target->tree_hash);
        sb_puts(&msg, out.len ? out.data : "(no changes)");
        sb_free(&out);
        return sb_take(&msg);
    }

    if (strcmp(act_copy, "restore") == 0) {
        CkptEntry *target = id > 0 ? ckpt_find_by_id(id) : ckpt_find_latest(true);
        free(act_copy); free(lbl_copy);
        if (!target) {
            if (is_error) *is_error = true;
            return pi_strdup(id > 0 ? "checkpoint not found." : "no checkpoints saved.");
        }
        StrBuf sum, err;
        sb_init(&sum); sb_init(&err);
        bool ok = ckpt_restore_entry(target, skip_backup, &sum, &err);
        if (!ok) {
            if (is_error) *is_error = true;
            sb_free(&sum);
            StrBuf msg; sb_init(&msg);
            sb_printf(&msg, "Failed to restore checkpoint #%d: %s", target->id, err.len ? err.data : "git error");
            sb_free(&err);
            return sb_take(&msg);
        }
        sb_free(&err);
        return sb_take(&sum);
    }

    free(act_copy); free(lbl_copy);
    if (is_error) *is_error = true;
    return pi_strdup("unknown checkpoint action (expected save|list|restore|diff)");
}

static void ckpt_on_session_start(PiExtContext *ctx, void *userdata) {
    (void)userdata;
    if (ctx && ctx->cwd && ctx->cwd[0]) {
        snprintf(g_ckpt_cwd, sizeof(g_ckpt_cwd), "%s", ctx->cwd);
    } else {
        char *cwd = pi_get_cwd();
        if (cwd) {
            snprintf(g_ckpt_cwd, sizeof(g_ckpt_cwd), "%s", cwd);
            free(cwd);
        }
    }
    g_turn_auto_saved = false;
}

static void ckpt_on_before_turn(PiExtContext *ctx, const char *user_prompt, PiExtHookResult *out, void *userdata) {
    (void)user_prompt; (void)out; (void)userdata;
    if (ctx && ctx->cwd && ctx->cwd[0]) {
        snprintf(g_ckpt_cwd, sizeof(g_ckpt_cwd), "%s", ctx->cwd);
    }
    g_turn_auto_saved = false;
}

static void ckpt_on_tool_call(PiExtContext *ctx, const char *tool_name, const char *args_json, PiExtHookResult *out, void *userdata) {
    (void)args_json; (void)out; (void)userdata;
    if (g_turn_auto_saved || !tool_name) return;
    if (strcmp(tool_name, "write") != 0 &&
        strcmp(tool_name, "edit") != 0 &&
        strcmp(tool_name, "bash") != 0) {
        return;
    }
    const char *cwd = (ctx && ctx->cwd && ctx->cwd[0]) ? ctx->cwd : effective_cwd();
    snprintf(g_ckpt_cwd, sizeof(g_ckpt_cwd), "%s", cwd);
    char *root = ckpt_repo_root(cwd);
    if (!root) {
        g_turn_auto_saved = true;
        return;
    }
    char hash[48] = {0};
    if (ckpt_capture_tree(root, hash, NULL)) {
        char lbl[128];
        snprintf(lbl, sizeof(lbl), "auto: before %s", tool_name);
        (void)ckpt_store(root, hash, lbl);
    }
    free(root);
    g_turn_auto_saved = true;
}

static int checkpoint_cmd(const char *args, void *userdata) {
    (void)userdata;
    if (!args || !args[0] || strcmp(args, "list") == 0) {
        char *r = ckpt_format_list();
        printf("%s\n", r);
        free(r);
        return 0;
    }
    StrBuf j; sb_init(&j);
    if (pi_starts_with(args, "save")) {
        const char *lbl = args + 4;
        while (*lbl == ' ') lbl++;
        sb_puts(&j, "{\"action\":\"save\",\"label\":");
        json_write_escaped(&j, lbl[0] ? lbl : "manual");
        sb_putc(&j, '}');
    } else if (pi_starts_with(args, "diff")) {
        int id = atoi(args + 4);
        sb_printf(&j, "{\"action\":\"diff\",\"id\":%d}", id);
    } else if (pi_starts_with(args, "restore")) {
        int id = atoi(args + 7);
        sb_printf(&j, "{\"action\":\"restore\",\"id\":%d}", id);
    } else {
        sb_free(&j);
        printf("Usage: /checkpoint [list|save <label>|diff [id]|restore [id]]\n");
        return 0;
    }
    bool err = false;
    char *r = ckpt_execute(j.data, NULL, &err);
    sb_free(&j);
    printf("%s\n", r);
    free(r);
    return err ? 1 : 0;
}

static int undo_cmd(const char *args, void *userdata) {
    (void)userdata;
    int id = (args && args[0]) ? atoi(args) : 0;
    StrBuf j; sb_init(&j);
    sb_printf(&j, "{\"action\":\"restore\",\"id\":%d}", id);
    bool err = false;
    char *r = ckpt_execute(j.data, NULL, &err);
    sb_free(&j);
    printf("%s\n", r);
    free(r);
    return err ? 1 : 0;
}

static char *rpc_checkpoint_list(const char *params_json, void *userdata, bool *is_error) {
    (void)params_json; (void)userdata;
    if (is_error) *is_error = false;
    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"checkpoints\":[");
    for (int i = g_ckpt_count - 1; i >= 0; i--) {
        if (i < g_ckpt_count - 1) sb_putc(&sb, ',');
        sb_printf(&sb, "{\"id\":%d,\"tree\":", g_ckpts[i].id);
        json_write_escaped(&sb, g_ckpts[i].tree_hash);
        sb_puts(&sb, ",\"label\":");
        json_write_escaped(&sb, g_ckpts[i].label);
        sb_puts(&sb, ",\"repo_root\":");
        json_write_escaped(&sb, g_ckpts[i].repo_root);
        sb_printf(&sb, ",\"created_ms\":%lld}", (long long)g_ckpts[i].created_ms);
    }
    sb_puts(&sb, "]}");
    return sb_take(&sb);
}

static char *rpc_checkpoint_save(const char *params_json, void *userdata, bool *is_error) {
    (void)userdata;
    if (is_error) *is_error = false;
    char jerr[128];
    JsonVal *p = json_parse(params_json && params_json[0] ? params_json : "{}", jerr, sizeof(jerr));
    const char *lbl = p ? json_get_str(p, "label", "manual") : "manual";
    const char *cwd = p ? json_get_str(p, "cwd", NULL) : NULL;
    if (cwd && cwd[0]) snprintf(g_ckpt_cwd, sizeof(g_ckpt_cwd), "%s", cwd);
    char *lbl_copy = pi_strdup(lbl);
    if (p) json_free(p);

    char *root = ckpt_repo_root(effective_cwd());
    if (!root) {
        free(lbl_copy);
        if (is_error) *is_error = true;
        return pi_strdup("{\"error\":\"checkpoint requires a git repository\"}");
    }
    char hash[48] = {0};
    StrBuf err; sb_init(&err);
    if (!ckpt_capture_tree(root, hash, &err)) {
        if (is_error) *is_error = true;
        StrBuf out; sb_init(&out);
        sb_puts(&out, "{\"error\":");
        json_write_escaped(&out, err.len ? err.data : "git error");
        sb_putc(&out, '}');
        sb_free(&err); free(root); free(lbl_copy);
        return sb_take(&out);
    }
    sb_free(&err);
    CkptEntry *e = ckpt_store(root, hash, lbl_copy);
    free(root); free(lbl_copy);

    StrBuf out; sb_init(&out);
    sb_printf(&out, "{\"id\":%d,\"tree\":", e->id);
    json_write_escaped(&out, e->tree_hash);
    sb_puts(&out, ",\"label\":");
    json_write_escaped(&out, e->label);
    sb_putc(&out, '}');
    return sb_take(&out);
}

static char *rpc_checkpoint_restore(const char *params_json, void *userdata, bool *is_error) {
    (void)userdata;
    if (is_error) *is_error = false;
    char jerr[128];
    JsonVal *p = json_parse(params_json && params_json[0] ? params_json : "{}", jerr, sizeof(jerr));
    int id = p ? (int)json_get_num(p, "id", 0) : 0;
    bool skip_backup = p ? json_get_bool(p, "skip_backup", false) : false;
    if (p) json_free(p);

    CkptEntry *target = id > 0 ? ckpt_find_by_id(id) : ckpt_find_latest(true);
    if (!target) {
        if (is_error) *is_error = true;
        return pi_strdup("{\"error\":\"checkpoint not found\"}");
    }
    StrBuf sum, err;
    sb_init(&sum); sb_init(&err);
    if (!ckpt_restore_entry(target, skip_backup, &sum, &err)) {
        if (is_error) *is_error = true;
        sb_free(&sum);
        StrBuf out; sb_init(&out);
        sb_puts(&out, "{\"error\":");
        json_write_escaped(&out, err.len ? err.data : "git error");
        sb_putc(&out, '}');
        sb_free(&err);
        return sb_take(&out);
    }
    sb_free(&err);
    StrBuf out; sb_init(&out);
    sb_printf(&out, "{\"ok\":true,\"id\":%d,\"summary\":", target->id);
    json_write_escaped(&out, sum.data ? sum.data : "");
    sb_putc(&out, '}');
    sb_free(&sum);
    return sb_take(&out);
}

PI_EXTENSION(checkpoint) {
    api->set_metadata(api, "checkpoint", "1.0.0", "Automatic git-tree snapshots and /undo rollback without modifying HEAD or index");

    PiExtHooks hooks = { 0 };
    hooks.on_session_start = ckpt_on_session_start;
    hooks.on_before_turn = ckpt_on_before_turn;
    hooks.on_tool_call = ckpt_on_tool_call;
    api->register_hooks(api, &hooks);

    PiExtTool tool = {
        "checkpoint",
        "Save, list, diff, or restore clean working-tree snapshots using a temporary git index (never touches HEAD, branches, or .git/index).",
        "{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\",\"enum\":[\"save\",\"list\",\"restore\",\"diff\"]},\"label\":{\"type\":\"string\",\"description\":\"Optional snapshot label for save\"},\"id\":{\"type\":\"integer\",\"description\":\"Checkpoint id for restore or diff\"}},\"required\":[\"action\"]}",
        ckpt_execute,
        NULL,
        false
    };
    api->register_tool(api, &tool);

    PiExtCommand c1 = { "checkpoint", "Manage checkpoints (/checkpoint [list|save|diff|restore])", checkpoint_cmd, NULL };
    PiExtCommand c2 = { "undo", "Restore latest checkpoint (/undo [id])", undo_cmd, NULL };
    api->register_command(api, &c1);
    api->register_command(api, &c2);

    if (api->register_rpc_command) {
        PiExtRpcCommand r1 = { "checkpoint_list", "List saved checkpoints", rpc_checkpoint_list, NULL };
        PiExtRpcCommand r2 = { "checkpoint_save", "Save a checkpoint snapshot", rpc_checkpoint_save, NULL };
        PiExtRpcCommand r3 = { "checkpoint_restore", "Restore a checkpoint snapshot", rpc_checkpoint_restore, NULL };
        api->register_rpc_command(api, &r1);
        api->register_rpc_command(api, &r2);
        api->register_rpc_command(api, &r3);
    }
}
