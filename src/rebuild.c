#include "rebuild.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static bool is_ident_char(char c) {
    return isalnum((unsigned char)c) || c == '_';
}

static char *scan_ext_slug(const char *file_path) {
    size_t len = 0;
    char *txt = pi_read_file(file_path, &len);
    if (!txt) return NULL;

    /* Look for PI_EXTENSION(slug) */
    const char *p = strstr(txt, "PI_EXTENSION(");
    if (p) {
        p += strlen("PI_EXTENSION(");
        while (*p == ' ' || *p == '\t') p++;
        const char *start = p;
        while (is_ident_char(*p)) p++;
        if (p > start) {
            char *slug = pi_strndup(start, (size_t)(p - start));
            free(txt);
            return slug;
        }
    }

    /* Fallback: look for pi_ext_init_<slug> */
    p = strstr(txt, "pi_ext_init_");
    if (p) {
        p += strlen("pi_ext_init_");
        const char *start = p;
        while (is_ident_char(*p)) p++;
        if (p > start) {
            char *slug = pi_strndup(start, (size_t)(p - start));
            free(txt);
            return slug;
        }
    }

    free(txt);
    return NULL;
}

typedef struct ExtFile {
    char *path;
    char *slug;
} ExtFile;

static void collect_ext_dir(const char *dir, ExtFile *list, size_t *count, size_t max_count) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && *count < max_count) {
        if (!pi_ends_with(ent->d_name, ".c")) continue;
        char *full = pi_path_join(dir, ent->d_name);
        char *slug = scan_ext_slug(full);
        if (!slug) {
            free(full);
            continue;
        }
        /* Deduplicate by slug (later dirs override earlier ones) */
        bool replaced = false;
        for (size_t i = 0; i < *count; i++) {
            if (strcmp(list[i].slug, slug) == 0) {
                free(list[i].path);
                list[i].path = full;
                free(slug);
                replaced = true;
                break;
            }
        }
        if (!replaced) {
            list[*count].path = full;
            list[*count].slug = slug;
            (*count)++;
        }
    }
    closedir(d);
}

static bool has_executable_in_path(const char *name) {
    const char *path_env = getenv("PATH");
    if (!path_env) return false;
    char *copy = pi_strdup(path_env);
    char *p = copy;
    while (p && *p) {
        char *colon = strchr(p, ':');
        if (colon) *colon = '\0';
        if (p[0]) {
            char *cand = pi_path_join(p, name);
            if (access(cand, X_OK) == 0) {
                free(cand);
                free(copy);
                return true;
            }
            free(cand);
        }
        p = colon ? colon + 1 : NULL;
    }
    free(copy);
    return false;
}

char *pi_find_compiler(void) {
    const char *env = getenv("PI_CC");
    if (env && env[0]) return pi_strdup(env);
    if (has_executable_in_path("ftlc")) return pi_strdup("ftlc");
    char *home = pi_home_dir();
    char *ftlc_home = pi_path_join(home, ".ftlc/bin/ftlc");
    free(home);
    if (access(ftlc_home, X_OK) == 0) return ftlc_home;
    free(ftlc_home);
    if (has_executable_in_path("cc")) return pi_strdup("cc");
    return pi_strdup("clang");
}

static char *resolve_src_dir(void) {
    const char *env = getenv("PI_SRC_DIR");
    if (env && env[0] && pi_is_dir(env)) return pi_strdup(env);
    return pi_strdup(PI_SRC_DIR);
}

static char *resolve_target_bin(const PiRebuildOptions *opts, const char *src_dir) {
    if (opts->target_bin && opts->target_bin[0]) {
        if (strchr(opts->target_bin, '/')) return pi_strdup(opts->target_bin);
        /* Try finding it in PATH or fall back to <src_dir>/pi */
        const char *path_env = getenv("PATH");
        if (path_env) {
            char *copy = pi_strdup(path_env);
            char *p = copy;
            while (p && *p) {
                char *colon = strchr(p, ':');
                if (colon) *colon = '\0';
                if (p[0]) {
                    char *cand = pi_path_join(p, opts->target_bin);
                    if (access(cand, X_OK) == 0) {
                        free(copy);
                        return cand;
                    }
                    free(cand);
                }
                p = colon ? colon + 1 : NULL;
            }
            free(copy);
        }
    }
    return pi_path_join(src_dir, "pi");
}

bool pi_rebuild_self(const PiRebuildOptions *opts, StrBuf *log_out) {
    char *src_dir = resolve_src_dir();
    char *inc_check = pi_path_join(src_dir, "include/pi_ext.h");
    if (!pi_file_exists(inc_check)) {
        free(inc_check);
        if (log_out) sb_printf(log_out, "error: pi-c source dir not found at '%s' (set PI_SRC_DIR)\n", src_dir);
        free(src_dir);
        return false;
    }
    free(inc_check);

    ExtFile exts[64];
    size_t ext_count = 0;

    if (!opts->no_default_ext) {
        char *def_ext = pi_path_join(src_dir, "ext");
        collect_ext_dir(def_ext, exts, &ext_count, 64);
        free(def_ext);
    }

    char *home = pi_home_dir();
    char *global_ext = pi_path_join(home, ".pi/c-extensions");
    collect_ext_dir(global_ext, exts, &ext_count, 64);
    free(global_ext);
    free(home);

    if (opts->cwd && opts->cwd[0]) {
        char *local_ext = pi_path_join(opts->cwd, ".pi/c-extensions");
        collect_ext_dir(local_ext, exts, &ext_count, 64);
        free(local_ext);
    }

    for (size_t i = 0; i < opts->extra_count && ext_count < 64; i++) {
        char *full = pi_path_resolve(opts->cwd, opts->extra_files[i]);
        char *slug = scan_ext_slug(full);
        if (!slug) {
            if (log_out) sb_printf(log_out, "error: '%s' does not define PI_EXTENSION(<name>)\n", full);
            free(full);
            for (size_t k = 0; k < ext_count; k++) { free(exts[k].path); free(exts[k].slug); }
            free(src_dir);
            return false;
        }
        exts[ext_count].path = full;
        exts[ext_count].slug = slug;
        ext_count++;
    }

    /* Generate src/ext_registry.inc */
    StrBuf reg;
    sb_init(&reg);
    sb_puts(&reg, "/* Auto-generated by pi rebuild / scripts/gen_ext_registry.sh */\n");
    sb_puts(&reg, "#ifdef PI_EXT_DECLS\n");
    for (size_t i = 0; i < ext_count; i++) {
        sb_printf(&reg, "extern void pi_ext_init_%s(PiExtApi *api);\n", exts[i].slug);
    }
    sb_puts(&reg, "#endif\n\n#ifdef PI_EXT_CALLS\n");
    for (size_t i = 0; i < ext_count; i++) {
        sb_printf(&reg, "if (rt->ext_count < 64) {\n");
        sb_printf(&reg, "    api.current_ext_idx = (int)rt->ext_count;\n");
        sb_printf(&reg, "    snprintf(rt->exts[rt->ext_count].name, sizeof(rt->exts[rt->ext_count].name), \"%s\");\n", exts[i].slug);
        sb_printf(&reg, "    rt->ext_count++;\n");
        sb_printf(&reg, "    pi_ext_init_%s(&api);\n", exts[i].slug);
        sb_puts(&reg, "}\n");
    }
    sb_puts(&reg, "#endif\n");

    char *reg_path = pi_path_join(src_dir, "src/ext_registry.inc");
    if (!pi_write_file(reg_path, reg.data, reg.len)) {
        if (log_out) sb_printf(log_out, "error: failed to write %s\n", reg_path);
        sb_free(&reg);
        free(reg_path);
        for (size_t k = 0; k < ext_count; k++) { free(exts[k].path); free(exts[k].slug); }
        free(src_dir);
        return false;
    }
    sb_free(&reg);
    free(reg_path);

    char *cc = pi_find_compiler();
    char *target = resolve_target_bin(opts, src_dir);
    StrBuf tmp_bin;
    sb_init(&tmp_bin);
    sb_printf(&tmp_bin, "%s.new", target);

    char *inc_dir = pi_path_join(src_dir, "include");
    char *src_sub = pi_path_join(src_dir, "src");
    char *qjs_dir = pi_path_join(src_dir, "vendor/quickjs");
    char *qjs_obj = pi_path_join(qjs_dir, "quickjs-amalgam.o");
    char *qjs_src = pi_path_join(qjs_dir, "quickjs-amalgam.c");
    StrBuf inc_flag, src_flag, qjs_flag, def_flag;
    sb_init(&inc_flag); sb_printf(&inc_flag, "-I%s", inc_dir);
    sb_init(&src_flag); sb_printf(&src_flag, "-I%s", src_sub);
    sb_init(&qjs_flag); sb_printf(&qjs_flag, "-I%s", qjs_dir);
    sb_init(&def_flag); sb_printf(&def_flag, "-DPI_SRC_DIR=\"%s\"", src_dir);

    const char *core_files[] = {
        "str.c", "json.c", "http.c", "settings.c", "sigv4.c", "acp.c", "oauth.c", "screen.c", "theme.c", "keybindings.c", "templates.c", "packages.c", "provider.c", "tools.c", "ext.c",
        "session.c", "context.c", "codemode.c", "mcp.c", "goal.c", "subagent.c", "agent.c", "rebuild.c", "tui.c", "modes.c", "main.c", NULL
    };

    char *argv[128];
    char *owned[40];
    size_t owned_n = 0;
    int argc = 0;
    bool is_ftlc = (strstr(cc, "ftlc") != NULL);
    argv[argc++] = cc;
    if (!is_ftlc) {
        argv[argc++] = (char *)"-std=c11";
        argv[argc++] = (char *)"-O2";
        argv[argc++] = (char *)"-D_POSIX_C_SOURCE=200809L";
        argv[argc++] = (char *)"-D_DEFAULT_SOURCE";
        argv[argc++] = (char *)"-D_DARWIN_C_SOURCE";
    }
    argv[argc++] = inc_flag.data;
    argv[argc++] = src_flag.data;
    argv[argc++] = qjs_flag.data;
    argv[argc++] = def_flag.data;
    argv[argc++] = (char *)"-o";
    argv[argc++] = tmp_bin.data;

    for (int i = 0; core_files[i]; i++) {
        char *f = pi_path_join(src_sub, core_files[i]);
        owned[owned_n++] = f;
        argv[argc++] = f;
    }
    for (size_t i = 0; i < ext_count && argc < 122; i++) {
        argv[argc++] = exts[i].path;
    }
    if (pi_file_exists(qjs_obj)) {
        argv[argc++] = qjs_obj;
    } else if (pi_file_exists(qjs_src)) {
        argv[argc++] = qjs_src;
    }
    if (!is_ftlc && argc < 125) {
        argv[argc++] = (char *)"-lm";
        argv[argc++] = (char *)"-lpthread";
    }
    argv[argc] = NULL;

    int64_t t0 = pi_now_ms();
    int err_pipe[2];
    if (pipe(err_pipe) != 0) err_pipe[0] = err_pipe[1] = -1;

    pid_t pid = fork();
    if (pid == 0) {
        if (err_pipe[1] >= 0) {
            dup2(err_pipe[1], STDERR_FILENO);
            dup2(err_pipe[1], STDOUT_FILENO);
            close(err_pipe[0]);
            close(err_pipe[1]);
        }
        execvp(cc, argv);
        _exit(127);
    }

    StrBuf diag;
    sb_init(&diag);
    if (err_pipe[0] >= 0) {
        close(err_pipe[1]);
        char buf[1024];
        ssize_t n;
        while ((n = read(err_pipe[0], buf, sizeof(buf))) > 0) sb_putn(&diag, buf, (size_t)n);
        close(err_pipe[0]);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    int64_t elapsed = pi_now_ms() - t0;
    int exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;

    bool ok = (exit_code == 0);
    if (!ok) {
        unlink(tmp_bin.data);
        if (log_out) {
            sb_printf(log_out, "rebuild failed (%s exited %d in %lld ms):\n%s\n",
                cc, exit_code, (long long)elapsed, diag.data ? diag.data : "");
        }
    } else {
        if (rename(tmp_bin.data, target) != 0) {
            ok = false;
            if (log_out) sb_printf(log_out, "rebuild compiled, but rename(%s -> %s) failed: %s\n",
                tmp_bin.data, target, strerror(errno));
            unlink(tmp_bin.data);
        } else {
            struct stat st;
            double kb = 0.0;
            if (stat(target, &st) == 0) kb = (double)st.st_size / 1024.0;
            if (log_out) {
                sb_printf(log_out, "Rebuilt %s with %s in %lld ms (%.0f KB, %zu extension%s: ",
                    target, cc, (long long)elapsed, kb, ext_count, ext_count == 1 ? "" : "s");
                for (size_t i = 0; i < ext_count; i++) {
                    if (i > 0) sb_puts(log_out, ", ");
                    sb_puts(log_out, exts[i].slug);
                }
                sb_puts(log_out, ")\n");
            }
        }
    }

    sb_free(&diag);
    for (size_t i = 0; i < owned_n; i++) free(owned[i]);
    for (size_t i = 0; i < ext_count; i++) { free(exts[i].path); free(exts[i].slug); }
    sb_free(&inc_flag);
    sb_free(&src_flag);
    sb_free(&qjs_flag);
    sb_free(&def_flag);
    sb_free(&tmp_bin);
    free(inc_dir);
    free(src_sub);
    free(qjs_dir);
    free(qjs_obj);
    free(qjs_src);
    free(target);
    free(cc);
    free(src_dir);
    return ok;
}

int pi_ext_cmd_list(const PiExtRuntime *rt) {
    printf("Compiled-in extensions (%zu):\n", rt->ext_count);
    for (size_t i = 0; i < rt->ext_count; i++) {
        printf("  - %s", rt->exts[i].name);
        if (rt->exts[i].version[0]) printf(" v%s", rt->exts[i].version);
        if (rt->exts[i].description[0]) printf(" — %s", rt->exts[i].description);
        putchar('\n');
    }
    if (rt->tool_count > 0) {
        printf("Custom tools (%zu):", rt->tool_count);
        for (size_t i = 0; i < rt->tool_count; i++) printf(" %s", rt->tools[i].name);
        putchar('\n');
    }
    if (rt->command_count > 0) {
        printf("Custom commands (%zu):", rt->command_count);
        for (size_t i = 0; i < rt->command_count; i++) printf(" /%s", rt->commands[i].name);
        putchar('\n');
    }
    return 0;
}

int pi_ext_cmd_new(const char *cwd, const char *name, bool global) {
    if (!name || !name[0]) {
        fprintf(stderr, "Usage: pi ext new <name> [--global]\n");
        return 1;
    }
    /* Sanitize slug */
    StrBuf slug;
    sb_init(&slug);
    for (const char *p = name; *p; p++) {
        if (is_ident_char(*p)) sb_putc(&slug, *p);
        else sb_putc(&slug, '_');
    }

    char *dir = NULL;
    if (global) {
        char *home = pi_home_dir();
        dir = pi_path_join(home, ".pi/c-extensions");
        free(home);
    } else {
        dir = pi_path_join(cwd, ".pi/c-extensions");
    }
    pi_mkdir_p(dir);

    StrBuf fname;
    sb_init(&fname);
    sb_printf(&fname, "%s/%s.c", dir, slug.data);
    free(dir);

    if (pi_file_exists(fname.data)) {
        fprintf(stderr, "error: '%s' already exists\n", fname.data);
        sb_free(&fname);
        sb_free(&slug);
        return 1;
    }

    StrBuf tpl;
    sb_init(&tpl);
    sb_printf(&tpl,
        "#include \"pi_ext.h\"\n"
        "#include <stdio.h>\n"
        "#include <stdlib.h>\n\n"
        "static int %s_cmd(const char *args, void *userdata) {\n"
        "    (void)userdata;\n"
        "    printf(\"hello from %s! args=%%s\\n\", args && args[0] ? args : \"(none)\");\n"
        "    return 0;\n"
        "}\n\n"
        "PI_EXTENSION(%s) {\n"
        "    api->set_metadata(api, \"%s\", \"0.1.0\", \"Custom compile-in extension\");\n"
        "    PiExtCommand cmd = { \"%s\", \"Run %s command\", %s_cmd, NULL };\n"
        "    api->register_command(api, &cmd);\n"
        "}\n",
        slug.data, slug.data, slug.data, slug.data, slug.data, slug.data, slug.data
    );

    bool ok = pi_write_file(fname.data, tpl.data, tpl.len);
    sb_free(&tpl);
    if (!ok) {
        fprintf(stderr, "error: failed to write '%s'\n", fname.data);
        sb_free(&fname);
        sb_free(&slug);
        return 1;
    }
    printf("Created extension template: %s\n", fname.data);
    printf("Next: run `pi rebuild` to compile it into your pi binary.\n");
    sb_free(&fname);
    sb_free(&slug);
    return 0;
}

int pi_ext_cmd_add(const char *cwd, const char *file_path, bool global) {
    if (!file_path || !file_path[0]) {
        fprintf(stderr, "Usage: pi ext add <file.c> [--global]\n");
        return 1;
    }
    char *src = pi_path_resolve(cwd, file_path);
    size_t len = 0;
    char *content = pi_read_file(src, &len);
    if (!content) {
        fprintf(stderr, "error: cannot read '%s'\n", src);
        free(src);
        return 1;
    }
    const char *base = strrchr(src, '/');
    base = base ? base + 1 : src;
    char *dir = NULL;
    if (global) {
        char *home = pi_home_dir();
        dir = pi_path_join(home, ".pi/c-extensions");
        free(home);
    } else {
        dir = pi_path_join(cwd, ".pi/c-extensions");
    }
    pi_mkdir_p(dir);
    char *dst = pi_path_join(dir, base);
    bool ok = pi_write_file(dst, content, len);
    free(dir);
    free(content);
    free(src);
    if (!ok) {
        fprintf(stderr, "error: failed to copy to '%s'\n", dst);
        free(dst);
        return 1;
    }
    printf("Installed extension: %s\nNext: run `pi rebuild`.\n", dst);
    free(dst);
    return 0;
}
