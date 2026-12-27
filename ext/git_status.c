#include "pi_ext.h"
#include "../src/str.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static char *find_git_entry(const char *cwd) {
    char *home = pi_home_dir();
    char *cur = pi_strdup(cwd && cwd[0] ? cwd : ".");
    bool inside_home = home && pi_starts_with(cur, home) && strcmp(cur, home) != 0;
    for (int depth = 0; depth < 32; depth++) {
        if (inside_home && strcmp(cur, home) == 0) break;
        char *cand = pi_path_join(cur, ".git");
        struct stat st;
        if (stat(cand, &st) == 0) {
            free(home);
            free(cur);
            return cand;
        }
        free(cand);
        char *slash = strrchr(cur, '/');
        if (!slash || slash == cur) break;
        *slash = '\0';
    }
    free(home);
    free(cur);
    return NULL;
}

static char *read_git_head_branch(const char *git_entry) {
    if (!git_entry) return NULL;
    struct stat st;
    if (stat(git_entry, &st) != 0) return NULL;

    char *git_dir = NULL;
    if (S_ISDIR(st.st_mode)) {
        git_dir = pi_strdup(git_entry);
    } else if (S_ISREG(st.st_mode)) {
        size_t len = 0;
        char *txt = pi_read_file(git_entry, &len);
        if (!txt) return NULL;
        char *trimmed = pi_trim_inplace(txt);
        if (pi_starts_with(trimmed, "gitdir:")) {
            char *target = pi_trim_inplace(trimmed + 7);
            if (target[0] == '/') {
                git_dir = pi_strdup(target);
            } else {
                char *parent = pi_strdup(git_entry);
                char *slash = strrchr(parent, '/');
                if (slash) *slash = '\0';
                git_dir = pi_path_join(parent, target);
                free(parent);
            }
        }
        free(txt);
    }
    if (!git_dir) return NULL;

    char *head_path = pi_path_join(git_dir, "HEAD");
    free(git_dir);
    size_t hlen = 0;
    char *head = pi_read_file(head_path, &hlen);
    free(head_path);
    if (!head) return NULL;

    char *trimmed = pi_trim_inplace(head);
    char *branch = NULL;
    if (pi_starts_with(trimmed, "ref: refs/heads/")) {
        branch = pi_strdup(trimmed + strlen("ref: refs/heads/"));
    } else if (pi_starts_with(trimmed, "ref: ")) {
        branch = pi_strdup(trimmed + 5);
    } else if (strlen(trimmed) >= 7) {
        branch = pi_strndup(trimmed, 7);
    }
    free(head);
    return branch;
}

static char *run_git_cmd(const char *cwd, const char *subcmd) {
    StrBuf cmd;
    sb_init(&cmd);
    if (cwd && cwd[0]) {
        sb_printf(&cmd, "git -C \"%s\" %s 2>/dev/null", cwd, subcmd);
    } else {
        sb_printf(&cmd, "git %s 2>/dev/null", subcmd);
    }
    FILE *p = popen(cmd.data, "r");
    sb_free(&cmd);
    if (!p) return NULL;
    StrBuf out;
    sb_init(&out);
    char buf[512];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), p)) > 0) {
        sb_putn(&out, buf, n);
        if (out.len > 2048) break;
    }
    int st = pclose(p);
    if (st != 0) {
        sb_free(&out);
        return NULL;
    }
    char *s = sb_take(&out);
    size_t sl = strlen(s);
    while (sl > 0 && (s[sl - 1] == '\n' || s[sl - 1] == '\r')) s[--sl] = '\0';
    return s;
}

static void git_on_session_start(PiExtContext *ctx, void *userdata) {
    (void)userdata;
    if (!ctx || !ctx->append_system_note) return;
    char *git_entry = find_git_entry(ctx->cwd);
    if (!git_entry) return;
    char *branch = read_git_head_branch(git_entry);
    free(git_entry);
    if (!branch || !branch[0]) {
        free(branch);
        return;
    }
    StrBuf note;
    sb_init(&note);
    sb_printf(&note, "Git context: branch '%s'", branch);
    if (ctx->interactive) {
        char *status = run_git_cmd(ctx->cwd, "status --short");
        if (status && status[0]) {
            int lines = 1;
            for (const char *p = status; *p; p++) if (*p == '\n') lines++;
            sb_printf(&note, " (%d dirty entries)", lines);
        } else {
            sb_puts(&note, " (clean working tree)");
        }
        free(status);
    }
    ctx->append_system_note(note.data, ctx->host_ctx);
    sb_free(&note);
    free(branch);
}

static int git_cmd(const char *args, void *userdata) {
    (void)args;
    (void)userdata;
    char *cwd = pi_get_cwd();
    char *branch = run_git_cmd(cwd, "rev-parse --abbrev-ref HEAD");
    if (!branch) {
        printf("Not inside a git repository.\n");
        free(cwd);
        return 0;
    }
    char *status = run_git_cmd(cwd, "status --short");
    printf("Branch: %s\n", branch);
    if (status && status[0]) printf("%s\n", status);
    else printf("(clean)\n");
    free(branch);
    free(status);
    free(cwd);
    return 0;
}

PI_EXTENSION(git_status) {
    api->set_metadata(api, "git_status", "1.0.0", "Adds git branch context at session start and /git command");
    PiExtHooks hooks = { 0 };
    hooks.on_session_start = git_on_session_start;
    api->register_hooks(api, &hooks);
    PiExtCommand cmd = { "git", "Show git branch and short status", git_cmd, NULL };
    api->register_command(api, &cmd);
}
