#include "pi_ext.h"
#include "../src/str.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
    char *branch = run_git_cmd(ctx->cwd, "rev-parse --abbrev-ref HEAD");
    if (!branch || !branch[0]) {
        free(branch);
        return;
    }
    char *status = run_git_cmd(ctx->cwd, "status --short");
    StrBuf note;
    sb_init(&note);
    sb_printf(&note, "Git context: branch '%s'", branch);
    if (status && status[0]) {
        int lines = 1;
        for (const char *p = status; *p; p++) if (*p == '\n') lines++;
        sb_printf(&note, " (%d dirty entries)", lines);
    } else {
        sb_puts(&note, " (clean working tree)");
    }
    ctx->append_system_note(note.data, ctx->host_ctx);
    sb_free(&note);
    free(branch);
    free(status);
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
