#include "packages.h"
#include "json.h"
#include "settings.h"
#include "str.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct PkgEntry {
    char *name;
    char *source;
    char *path;
    bool managed; /* true if cloned/copied into packages/<name> */
    bool enabled; /* default true; false disables resource loading via pi config */
} PkgEntry;

static void free_entries(PkgEntry *list, size_t n) {
    for (size_t i = 0; i < n; i++) {
        free(list[i].name);
        free(list[i].source);
        free(list[i].path);
    }
    free(list);
}

static char *manifest_path(const char *cwd, bool local) {
    if (local) return pi_path_join(cwd ? cwd : ".", ".pi/packages.json");
    char *adir = pi_settings_agent_dir();
    char *p = pi_path_join(adir, "packages.json");
    free(adir);
    return p;
}

static char *packages_root(const char *cwd, bool local) {
    if (local) return pi_path_join(cwd ? cwd : ".", ".pi/packages");
    char *adir = pi_settings_agent_dir();
    char *p = pi_path_join(adir, "packages");
    free(adir);
    return p;
}

static PkgEntry *load_manifest(const char *cwd, bool local, size_t *out_count) {
    if (out_count) *out_count = 0;
    char *mp = manifest_path(cwd, local);
    char *raw = pi_read_file(mp, NULL);
    free(mp);
    if (!raw) return NULL;
    char err[128];
    JsonVal *root = json_parse(raw, err, sizeof(err));
    free(raw);
    if (!root) return NULL;
    JsonVal *arr = (root->type == JSON_ARR) ? root : json_obj_get(root, "packages");
    size_t len = json_arr_len(arr);
    if (len == 0) {
        json_free(root);
        return NULL;
    }
    PkgEntry *list = (PkgEntry *)calloc(len, sizeof(PkgEntry));
    size_t n = 0;
    for (size_t i = 0; i < len; i++) {
        JsonVal *it = json_arr_get(arr, i);
        const char *name = json_get_str(it, "name", NULL);
        const char *source = json_get_str(it, "source", NULL);
        const char *path = json_get_str(it, "path", NULL);
        if (!name || !name[0] || !path || !path[0]) continue;
        list[n].name = pi_strdup(name);
        list[n].source = pi_strdup(source ? source : path);
        list[n].path = pi_strdup(path);
        list[n].managed = json_get_bool(it, "managed", false);
        list[n].enabled = json_get_bool(it, "enabled", true);
        n++;
    }
    json_free(root);
    if (out_count) *out_count = n;
    return list;
}

static bool save_manifest(const char *cwd, bool local, const PkgEntry *list, size_t n) {
    char *mp = manifest_path(cwd, local);
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, "{\n  \"packages\": [\n");
    for (size_t i = 0; i < n; i++) {
        if (i > 0) sb_puts(&sb, ",\n");
        sb_puts(&sb, "    {\"name\":");
        json_write_escaped(&sb, list[i].name);
        sb_puts(&sb, ",\"source\":");
        json_write_escaped(&sb, list[i].source);
        sb_puts(&sb, ",\"path\":");
        json_write_escaped(&sb, list[i].path);
        sb_printf(&sb, ",\"managed\":%s,\"enabled\":%s}",
            list[i].managed ? "true" : "false",
            list[i].enabled ? "true" : "false");
    }
    sb_puts(&sb, "\n  ]\n}\n");
    bool ok = pi_write_file(mp, sb.data, sb.len);
    sb_free(&sb);
    free(mp);
    return ok;
}

static int run_proc(char *const argv[]) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        execvp(argv[0], argv);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {}
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static bool is_git_source(const char *src) {
    return pi_starts_with(src, "https://") ||
           pi_starts_with(src, "http://") ||
           pi_starts_with(src, "git@") ||
           pi_starts_with(src, "ssh://") ||
           pi_starts_with(src, "github:");
}

static char *normalize_git_url(const char *src) {
    if (pi_starts_with(src, "github:")) {
        StrBuf sb; sb_init(&sb);
        sb_printf(&sb, "https://github.com/%s.git", src + 7);
        return sb_take(&sb);
    }
    return pi_strdup(src);
}

static char *derive_pkg_name(const char *src) {
    char *copy = pi_strdup(src ? src : "package");
    size_t l = strlen(copy);
    while (l > 1 && copy[l - 1] == '/') copy[--l] = '\0';
    const char *base = strrchr(copy, '/');
    base = base ? base + 1 : copy;
    const char *col = strrchr(base, ':');
    if (col && col[1]) base = col + 1;
    char *name = pi_strdup(base);
    if (pi_ends_with(name, ".git")) name[strlen(name) - 4] = '\0';
    if (!name[0]) { free(name); name = pi_strdup("package"); }
    free(copy);
    return name;
}

static void rm_rf_dir(const char *path) {
    if (!path || !path[0]) return;
    char *const argv[] = { (char *)"rm", (char *)"-rf", (char *)path, NULL };
    (void)run_proc(argv);
}

static void describe_pkg_contents(const char *dir, StrBuf *out) {
    const char *subs[] = { "skills", "prompts", "themes", "js-extensions", "extensions", NULL };
    bool first = true;
    for (int i = 0; subs[i]; i++) {
        char *p = pi_path_join(dir, subs[i]);
        if (pi_is_dir(p)) {
            if (!first) sb_puts(out, ", ");
            sb_puts(out, subs[i]);
            first = false;
        }
        free(p);
    }
    if (first) sb_puts(out, "empty");
}

char **pi_packages_dirs(const char *cwd, size_t *out_count) {
    if (out_count) *out_count = 0;
    char **dirs = NULL;
    size_t n = 0, cap = 0;
    for (int local = 0; local <= 1; local++) {
        size_t ec = 0;
        PkgEntry *list = load_manifest(cwd, local == 1, &ec);
        for (size_t i = 0; i < ec; i++) {
            if (!list[i].enabled) continue;
            if (!pi_is_dir(list[i].path)) continue;
            bool dup = false;
            for (size_t k = 0; k < n; k++) {
                if (strcmp(dirs[k], list[i].path) == 0) { dup = true; break; }
            }
            if (dup) continue;
            if (n == cap) {
                size_t ncap = cap ? cap * 2 : 8;
                char **nd = (char **)realloc(dirs, ncap * sizeof(char *));
                if (!nd) break;
                dirs = nd;
                cap = ncap;
            }
            dirs[n++] = pi_strdup(list[i].path);
        }
        free_entries(list, ec);
    }
    if (out_count) *out_count = n;
    return dirs;
}

void pi_packages_free_dirs(char **dirs, size_t count) {
    if (!dirs) return;
    for (size_t i = 0; i < count; i++) free(dirs[i]);
    free(dirs);
}

int pi_packages_cli(int argc, char **argv, const char *cwd) {
    if (argc < 2) return 1;
    const char *sub = argv[1];
    bool local = false;
    const char *arg = NULL;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "-l") == 0 || strcmp(argv[i], "--local") == 0) local = true;
        else if (!arg) arg = argv[i];
    }

    if (strcmp(sub, "list") == 0) {
        size_t total = 0;
        for (int loc = 0; loc <= 1; loc++) {
            size_t ec = 0;
            PkgEntry *list = load_manifest(cwd, loc == 1, &ec);
            if (ec == 0) { free_entries(list, ec); continue; }
            printf("%s packages (%zu):\n", loc ? "Project" : "Global", ec);
            for (size_t i = 0; i < ec; i++) {
                StrBuf contents; sb_init(&contents);
                describe_pkg_contents(list[i].path, &contents);
                printf("  %-20s %s [%s]\n", list[i].name, list[i].path, contents.data);
                sb_free(&contents);
                total++;
            }
            free_entries(list, ec);
        }
        if (total == 0) printf("No packages installed. Install with: pi install <git-url|local-dir> [-l]\n");
        return 0;
    }

    if (strcmp(sub, "install") == 0) {
        if (!arg || !arg[0]) {
            fprintf(stderr, "Usage: pi install <git-url|github:owner/repo|local-dir> [-l|--local]\n");
            return 1;
        }
        char *name = derive_pkg_name(arg);
        char *final_path = NULL;
        bool managed = false;

        if (is_git_source(arg)) {
            if (pi_settings_is_offline()) {
                fprintf(stderr, "error: offline mode enabled; cannot clone '%s'\n", arg);
                free(name);
                return 1;
            }
            char *root = packages_root(cwd, local);
            pi_mkdir_p(root);
            final_path = pi_path_join(root, name);
            free(root);
            if (pi_is_dir(final_path)) {
                fprintf(stderr, "error: package '%s' already exists at %s\n", name, final_path);
                free(final_path);
                free(name);
                return 1;
            }
            char *url = normalize_git_url(arg);
            char *const gargv[] = { (char *)"git", (char *)"clone", (char *)"--depth", (char *)"1", url, final_path, NULL };
            int gr = run_proc(gargv);
            free(url);
            if (gr != 0) {
                fprintf(stderr, "error: git clone failed for '%s'\n", arg);
                free(final_path);
                free(name);
                return 1;
            }
            managed = true;
        } else {
            char *resolved = pi_path_resolve(cwd, arg);
            if (!pi_is_dir(resolved)) {
                fprintf(stderr, "error: local package directory not found: %s\n", resolved);
                free(resolved);
                free(name);
                return 1;
            }
            final_path = resolved;
            managed = false;
        }

        size_t ec = 0;
        PkgEntry *list = load_manifest(cwd, local, &ec);
        bool updated = false;
        for (size_t i = 0; i < ec; i++) {
            if (strcmp(list[i].name, name) == 0) {
                free(list[i].source); list[i].source = pi_strdup(arg);
                free(list[i].path); list[i].path = pi_strdup(final_path);
                list[i].managed = managed;
                updated = true;
                break;
            }
        }
        if (!updated) {
            PkgEntry *nl = (PkgEntry *)realloc(list, (ec + 1) * sizeof(PkgEntry));
            if (!nl) { free_entries(list, ec); free(final_path); free(name); return 1; }
            list = nl;
            list[ec].name = pi_strdup(name);
            list[ec].source = pi_strdup(arg);
            list[ec].path = pi_strdup(final_path);
            list[ec].managed = managed;
            list[ec].enabled = true;
            ec++;
        }
        bool ok = save_manifest(cwd, local, list, ec);
        free_entries(list, ec);
        if (ok) printf("Installed %s (%s) -> %s\n", name, local ? "local" : "global", final_path);
        else fprintf(stderr, "error: failed to save packages.json\n");
        free(final_path);
        free(name);
        return ok ? 0 : 1;
    }

    if (strcmp(sub, "remove") == 0 || strcmp(sub, "uninstall") == 0) {
        if (!arg || !arg[0]) {
            fprintf(stderr, "Usage: pi %s <name> [-l|--local]\n", sub);
            return 1;
        }
        size_t ec = 0;
        PkgEntry *list = load_manifest(cwd, local, &ec);
        bool found = false;
        size_t out_n = 0;
        PkgEntry *kept = (ec > 0) ? (PkgEntry *)calloc(ec, sizeof(PkgEntry)) : NULL;
        for (size_t i = 0; i < ec; i++) {
            if (strcmp(list[i].name, arg) == 0 || strcmp(list[i].source, arg) == 0) {
                found = true;
                if (list[i].managed) rm_rf_dir(list[i].path);
                free(list[i].name);
                free(list[i].source);
                free(list[i].path);
            } else {
                kept[out_n++] = list[i];
            }
        }
        free(list);
        if (!found) {
            free_entries(kept, out_n);
            fprintf(stderr, "error: package '%s' not found (%s)\n", arg, local ? "local" : "global");
            return 1;
        }
        bool ok = save_manifest(cwd, local, kept, out_n);
        free_entries(kept, out_n);
        if (ok) printf("Removed package %s\n", arg);
        return ok ? 0 : 1;
    }

    if (strcmp(sub, "update") == 0) {
        if (pi_settings_is_offline()) {
            fprintf(stderr, "error: offline mode enabled; cannot update packages\n");
            return 1;
        }
        size_t updated = 0;
        for (int loc = 0; loc <= 1; loc++) {
            size_t ec = 0;
            PkgEntry *list = load_manifest(cwd, loc == 1, &ec);
            for (size_t i = 0; i < ec; i++) {
                if (arg && arg[0] && strcmp(list[i].name, arg) != 0) continue;
                char *gitdir = pi_path_join(list[i].path, ".git");
                bool is_git = pi_file_exists(gitdir);
                free(gitdir);
                if (!is_git) {
                    printf("Skipping local package %s (%s)\n", list[i].name, list[i].path);
                    continue;
                }
                char *const gargv[] = { (char *)"git", (char *)"-C", list[i].path, (char *)"pull", (char *)"--ff-only", NULL };
                if (run_proc(gargv) == 0) {
                    printf("Updated %s\n", list[i].name);
                    updated++;
                } else {
                    fprintf(stderr, "error: failed to update %s\n", list[i].name);
                }
            }
            free_entries(list, ec);
        }
        if (updated == 0) printf("No git packages updated.\n");
        return 0;
    }

    fprintf(stderr, "Usage: pi <install|remove|uninstall|list|update|config> ...\n");
    return 1;
}

int pi_packages_config_cli(int argc, char **argv, const char *cwd) {
    bool local = false;
    const char *action = NULL;
    const char *target = NULL;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "-l") == 0 || strcmp(argv[i], "--local") == 0) {
            local = true;
        } else if (!action) {
            action = argv[i];
        } else if (!target) {
            target = argv[i];
        }
    }

    size_t ec = 0;
    PkgEntry *list = load_manifest(cwd, local, &ec);

    if (action && (strcmp(action, "enable") == 0 || strcmp(action, "disable") == 0 || strcmp(action, "toggle") == 0)) {
        if (!target || !target[0]) {
            fprintf(stderr, "Usage: pi config [-l] %s <name>\n", action);
            free_entries(list, ec);
            return 1;
        }
        bool found = false;
        for (size_t i = 0; i < ec; i++) {
            if (strcmp(list[i].name, target) == 0 || strcmp(list[i].source, target) == 0) {
                found = true;
                if (strcmp(action, "enable") == 0) list[i].enabled = true;
                else if (strcmp(action, "disable") == 0) list[i].enabled = false;
                else list[i].enabled = !list[i].enabled;
                printf("%s: %s (%s)\n", list[i].name, list[i].enabled ? "enabled" : "disabled", local ? "local" : "global");
                break;
            }
        }
        if (!found) {
            fprintf(stderr, "error: package '%s' not found (%s)\n", target, local ? "local" : "global");
            free_entries(list, ec);
            return 1;
        }
        bool ok = save_manifest(cwd, local, list, ec);
        free_entries(list, ec);
        return ok ? 0 : 1;
    }

    if (ec == 0) {
        printf("No %s packages configured.\n", local ? "local" : "global");
        free_entries(list, ec);
        return 0;
    }

    if (isatty(STDIN_FILENO)) {
        for (;;) {
            printf("\n%s packages (%s):\n", local ? "Local" : "Global", local ? ".pi/packages.json" : "~/.pi/agent/packages.json");
            for (size_t i = 0; i < ec; i++) {
                printf("  %zu) [%c] %s  (%s)\n", i + 1, list[i].enabled ? 'x' : ' ', list[i].name, list[i].path);
            }
            printf("Enter number to toggle (or q to quit): ");
            fflush(stdout);
            char buf[64] = {0};
            if (!fgets(buf, sizeof(buf), stdin)) break;
            char *t = pi_trim_inplace(buf);
            if (!t[0] || t[0] == 'q' || t[0] == 'Q') break;
            int idx = atoi(t);
            if (idx >= 1 && (size_t)idx <= ec) {
                list[idx - 1].enabled = !list[idx - 1].enabled;
                (void)save_manifest(cwd, local, list, ec);
            }
        }
    } else {
        for (size_t i = 0; i < ec; i++) {
            printf("[%c] %s  (%s)\n", list[i].enabled ? 'x' : ' ', list[i].name, list[i].path);
        }
    }

    free_entries(list, ec);
    return 0;
}
