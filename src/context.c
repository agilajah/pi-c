#include "context.h"
#include "packages.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char *find_git_root(const char *cwd) {
    char *home = pi_home_dir();
    char *cur = pi_strdup(cwd ? cwd : ".");
    bool inside_home = home && pi_starts_with(cur, home) && strcmp(cur, home) != 0;
    for (int depth = 0; depth < 32; depth++) {
        /* Never treat a dotfile repo at ~/.git as a project's git root */
        if (inside_home && strcmp(cur, home) == 0) break;
        char *git = pi_path_join(cur, ".git");
        bool exists = pi_file_exists(git);
        free(git);
        if (exists) {
            free(home);
            return cur;
        }
        char *slash = strrchr(cur, '/');
        if (!slash || slash == cur) break;
        *slash = '\0';
    }
    free(home);
    free(cur);
    return NULL;
}

static void append_file_if_present(StrBuf *sb, const char *path, const char *label) {
    size_t len = 0;
    char *txt = pi_read_file(path, &len);
    if (!txt || len == 0) { free(txt); return; }
    if (len > 16384) len = 16384;
    sb_printf(sb, "\n\n# Context from %s\n\n", label);
    sb_putn(sb, txt, len);
    free(txt);
}

static char *read_skill_description(const char *skill_md_path) {
    FILE *f = fopen(skill_md_path, "rb");
    if (!f) return NULL;
    char buf[1025];
    size_t n = fread(buf, 1, 1024, f);
    fclose(f);
    buf[n] = '\0';
    if (!pi_starts_with(buf, "---")) return NULL;
    char *p = strchr(buf, '\n');
    if (!p) return NULL;
    p++;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        char *t = pi_trim_inplace(p);
        if (strcmp(t, "---") == 0) break;
        if (pi_starts_with(t, "description:")) {
            char *val = pi_trim_inplace(t + 12);
            size_t vl = strlen(val);
            if (vl >= 2 && ((val[0] == '"' && val[vl - 1] == '"') || (val[0] == '\'' && val[vl - 1] == '\''))) {
                val[vl - 1] = '\0';
                val++;
            }
            if (val[0]) return pi_strdup(val);
            return NULL;
        }
        if (!nl) break;
        p = nl + 1;
    }
    return NULL;
}

static int cmp_str_ptr(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static void scan_skills_dir(const char *dir, StrBuf *out) {
    DIR *d = opendir(dir);
    if (!d) return;

    /* Collect candidate entry names first so output order is deterministic
       (readdir order is filesystem-dependent). */
    char **names = NULL;
    size_t count = 0;
    size_t cap = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char *sub = pi_path_join(dir, ent->d_name);
        char *skill = pi_path_join(sub, "SKILL.md");
        bool has_skill = pi_file_exists(skill);
        free(skill);
        free(sub);
        if (!has_skill) continue;
        if (count == cap) {
            size_t ncap = cap ? cap * 2 : 16;
            char **grown = (char **)realloc(names, ncap * sizeof(*names));
            if (!grown) break;
            names = grown;
            cap = ncap;
        }
        char *dup = pi_strdup(ent->d_name);
        if (!dup) break;
        names[count++] = dup;
    }
    closedir(d);

    if (count > 0) qsort(names, count, sizeof(*names), cmp_str_ptr);

    for (size_t i = 0; i < count; i++) {
        char *sub = pi_path_join(dir, names[i]);
        char *skill = pi_path_join(sub, "SKILL.md");
        if (pi_file_exists(skill)) {
            char *desc = read_skill_description(skill);
            if (desc && desc[0]) {
                sb_printf(out, "- %s: %s (%s)\n", names[i], desc, skill);
            } else {
                sb_printf(out, "- %s (%s)\n", names[i], skill);
            }
            free(desc);
        }
        free(skill);
        free(sub);
        free(names[i]);
    }
    free(names);
}

static void add_single_skill_path(const char *cwd, const char *path, StrBuf *out) {
    if (!path || !path[0]) return;
    char *full = pi_path_resolve(cwd, path);
    if (pi_is_dir(full)) {
        char *sm = pi_path_join(full, "SKILL.md");
        if (pi_file_exists(sm)) {
            const char *base = strrchr(full, '/');
            base = base ? base + 1 : full;
            char *desc = read_skill_description(sm);
            if (desc && desc[0]) sb_printf(out, "- %s: %s (%s)\n", base, desc, sm);
            else sb_printf(out, "- %s (%s)\n", base, sm);
            free(desc);
        } else {
            scan_skills_dir(full, out);
        }
        free(sm);
    } else if (pi_file_exists(full)) {
        char *desc = read_skill_description(full);
        const char *base = strrchr(full, '/');
        base = base ? base + 1 : full;
        if (desc && desc[0]) sb_printf(out, "- %s: %s (%s)\n", base, desc, full);
        else sb_printf(out, "- %s (%s)\n", base, full);
        free(desc);
    }
    free(full);
}

void pi_context_list_skills(const char *cwd, StrBuf *out) {
    char *local = pi_path_join(cwd, ".pi/skills");
    scan_skills_dir(local, out);
    free(local);

    size_t pn = 0;
    char **pdirs = pi_packages_dirs(cwd, &pn);
    for (size_t i = 0; i < pn; i++) {
        char *ps = pi_path_join(pdirs[i], "skills");
        scan_skills_dir(ps, out);
        free(ps);
    }
    pi_packages_free_dirs(pdirs, pn);

    char *home = pi_home_dir();
    char *agents = pi_path_join(home, ".agents/skills");
    scan_skills_dir(agents, out);
    free(agents);
    char *global = pi_path_join(home, ".pi/skills");
    scan_skills_dir(global, out);
    free(global);
    free(home);
}

char *pi_context_build_system_prompt(const char *cwd, const PiExtRuntime *rt) {
    return pi_context_build_system_prompt_ex(cwd, rt, NULL);
}

static bool is_hex_prefix(const char *s, size_t n) {
    if (!s || strlen(s) < n) return false;
    for (size_t i = 0; i < n; i++) {
        if (!isxdigit((unsigned char)s[i])) return false;
    }
    return true;
}

static bool git_resolve_common_dir(const char *git_dir, char *out, size_t cap) {
    if (!git_dir || !git_dir[0] || !out || cap == 0) return false;
    char *cd_path = pi_path_join(git_dir, "commondir");
    if (cd_path && pi_file_exists(cd_path)) {
        char *raw = pi_read_file(cd_path, NULL);
        free(cd_path);
        if (raw) {
            char *t = pi_trim_inplace(raw);
            if (t[0]) {
                char *joined = (t[0] == '/') ? pi_strdup(t) : pi_path_join(git_dir, t);
                free(raw);
                if (joined) {
                    (void)pi_context_canonical_path(joined, out, cap);
                    free(joined);
                    return true;
                }
            } else {
                free(raw);
            }
        }
    } else {
        free(cd_path);
    }
    (void)pi_context_canonical_path(git_dir, out, cap);
    return false;
}

static bool git_read_ref_short_sha(const char *git_dir, const char *common_dir, const char *ref_name, char *out, size_t cap) {
    if (!out || cap < 8 || !ref_name || !ref_name[0]) return false;
    out[0] = '\0';
    const char *bases[2] = { git_dir, (common_dir && (!git_dir || strcmp(common_dir, git_dir) != 0)) ? common_dir : NULL };
    for (int i = 0; i < 2; i++) {
        if (!bases[i] || !bases[i][0]) continue;
        char *rf = pi_path_join(bases[i], ref_name);
        if (rf && pi_file_exists(rf)) {
            char *raw = pi_read_file(rf, NULL);
            free(rf);
            if (raw) {
                char *t = pi_trim_inplace(raw);
                if (is_hex_prefix(t, 7)) {
                    memcpy(out, t, 7);
                    out[7] = '\0';
                    free(raw);
                    return true;
                }
                free(raw);
            }
        } else {
            free(rf);
        }
    }
    if (common_dir && common_dir[0]) {
        char *pf = pi_path_join(common_dir, "packed-refs");
        FILE *fp = pf ? fopen(pf, "r") : NULL;
        free(pf);
        if (fp) {
            char line[1024];
            size_t rlen = strlen(ref_name);
            while (fgets(line, sizeof(line), fp)) {
                pi_trim_inplace(line);
                if (!line[0] || line[0] == '#' || line[0] == '^') continue;
                char *sp = strchr(line, ' ');
                if (!sp || (size_t)(sp - line) < 7) continue;
                if (is_hex_prefix(line, 7) && strlen(sp + 1) == rlen && strcmp(sp + 1, ref_name) == 0) {
                    memcpy(out, line, 7);
                    out[7] = '\0';
                    fclose(fp);
                    return true;
                }
            }
            fclose(fp);
        }
    }
    return false;
}

static bool git_read_head_from_gitdir(
    const char *git_dir,
    char *branch_out, size_t branch_cap,
    char *short_sha_out, size_t sha_cap
) {
    if (branch_out && branch_cap > 0) branch_out[0] = '\0';
    if (short_sha_out && sha_cap > 0) short_sha_out[0] = '\0';
    if (!git_dir || !git_dir[0]) return false;

    char *head_path = pi_path_join(git_dir, "HEAD");
    char *raw = head_path ? pi_read_file(head_path, NULL) : NULL;
    free(head_path);
    if (!raw) return false;

    char *t = pi_trim_inplace(raw);
    bool ok = false;
    if (pi_starts_with(t, "ref: ")) {
        const char *ref_name = pi_trim_inplace(t + 5);
        if (ref_name[0]) {
            ok = true;
            if (branch_out && branch_cap > 0) {
                const char *b = pi_starts_with(ref_name, "refs/heads/") ? ref_name + 11 : ref_name;
                snprintf(branch_out, branch_cap, "%s", b);
            }
            if (short_sha_out && sha_cap >= 8) {
                char common_dir[PATH_MAX] = {0};
                (void)git_resolve_common_dir(git_dir, common_dir, sizeof(common_dir));
                (void)git_read_ref_short_sha(git_dir, common_dir, ref_name, short_sha_out, sha_cap);
            }
        }
    } else if (is_hex_prefix(t, 7)) {
        ok = true;
        if (branch_out && branch_cap >= 8) {
            memcpy(branch_out, t, 7);
            branch_out[7] = '\0';
        }
        if (short_sha_out && sha_cap >= 8) {
            memcpy(short_sha_out, t, 7);
            short_sha_out[7] = '\0';
        }
    }
    free(raw);
    return ok;
}

bool pi_git_find_root(const char *dir, char *top_out, size_t top_cap, char *git_dir_out, size_t git_dir_cap) {
    if (top_out && top_cap > 0) top_out[0] = '\0';
    if (git_dir_out && git_dir_cap > 0) git_dir_out[0] = '\0';
    if (!dir || !dir[0]) return false;

    char cur[PATH_MAX] = {0};
    (void)pi_context_canonical_path(dir, cur, sizeof(cur));
    if (!cur[0]) return false;

    struct stat st;
    if (stat(cur, &st) == 0 && !S_ISDIR(st.st_mode)) {
        char *sl = strrchr(cur, '/');
        if (sl) {
            if (sl == cur) sl[1] = '\0';
            else *sl = '\0';
        }
    }

    char *home = pi_home_dir();
    char home_real[PATH_MAX] = {0};
    bool has_home = (home && home[0] && pi_context_canonical_path(home, home_real, sizeof(home_real)));
    if (!has_home && home && home[0]) {
        snprintf(home_real, sizeof(home_real), "%s", home);
        has_home = true;
    }
    free(home);

    bool inside_home = has_home && pi_starts_with(cur, home_real) && strcmp(cur, home_real) != 0;

    for (int depth = 0; depth < 64; depth++) {
        /* Ignore a stray ~/.git dotfile repo when dir is a subdir inside $HOME */
        if (inside_home && strcmp(cur, home_real) == 0) break;

        char *gpath = pi_path_join(cur, ".git");
        if (gpath && stat(gpath, &st) == 0) {
            char resolved_gdir[PATH_MAX] = {0};
            bool valid = false;
            if (S_ISDIR(st.st_mode)) {
                (void)pi_context_canonical_path(gpath, resolved_gdir, sizeof(resolved_gdir));
                valid = (resolved_gdir[0] != '\0');
            } else if (S_ISREG(st.st_mode)) {
                char *txt = pi_read_file(gpath, NULL);
                if (txt) {
                    char *tr = pi_trim_inplace(txt);
                    if (pi_starts_with(tr, "gitdir:")) {
                        char *target = pi_trim_inplace(tr + 7);
                        if (target[0]) {
                            char *joined = (target[0] == '/') ? pi_strdup(target) : pi_path_join(cur, target);
                            if (joined) {
                                (void)pi_context_canonical_path(joined, resolved_gdir, sizeof(resolved_gdir));
                                valid = (resolved_gdir[0] != '\0' && pi_is_dir(resolved_gdir));
                                free(joined);
                            }
                        }
                    }
                    free(txt);
                }
            }
            free(gpath);
            if (valid) {
                if (top_out && top_cap > 0) snprintf(top_out, top_cap, "%s", cur);
                if (git_dir_out && git_dir_cap > 0) snprintf(git_dir_out, git_dir_cap, "%s", resolved_gdir);
                return true;
            }
        } else {
            free(gpath);
        }

        if (strcmp(cur, "/") == 0 || strcmp(cur, ".") == 0) break;
        char *sl = strrchr(cur, '/');
        if (!sl) break;
        if (sl == cur) cur[1] = '\0';
        else *sl = '\0';
    }
    return false;
}

bool pi_git_read_head(const char *dir, char *branch_out, size_t branch_cap, char *short_sha_out, size_t sha_cap) {
    if (branch_out && branch_cap > 0) branch_out[0] = '\0';
    if (short_sha_out && sha_cap > 0) short_sha_out[0] = '\0';
    char git_dir[PATH_MAX] = {0};
    if (!pi_git_find_root(dir, NULL, 0, git_dir, sizeof(git_dir))) return false;
    return git_read_head_from_gitdir(git_dir, branch_out, branch_cap, short_sha_out, sha_cap);
}

static void git_read_branch(const char *dir, char *branch, size_t cap) {
    (void)pi_git_read_head(dir, branch, cap, NULL, 0);
}

static void strip_trailing_dot_git(const char *path, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!path || !path[0]) return;
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
    if (len >= 5 && strcmp(tmp + len - 5, "/.git") == 0) {
        tmp[len - 5] = '\0';
        if (!tmp[0]) snprintf(tmp, sizeof(tmp), "/");
    }
    (void)pi_context_canonical_path(tmp, out, cap);
}

static void append_git_container_children(const char *cwd, StrBuf *sb) {
    DIR *dp = opendir(cwd);
    if (!dp) return;
    struct dirent *de;
    char children[8][512];
    char branches[8][128];
    int found = 0;
    while ((de = readdir(dp)) != NULL && found < 8) {
        if (de->d_name[0] == '.') continue;
        char *child = pi_path_join(cwd, de->d_name);
        if (!child) continue;
        struct stat st;
        if (stat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
            char *gpath = pi_path_join(child, ".git");
            if (gpath && stat(gpath, &st) == 0) {
                snprintf(children[found], sizeof(children[found]), "%s", child);
                git_read_branch(child, branches[found], sizeof(branches[found]));
                found++;
            }
            free(gpath);
        }
        free(child);
    }
    closedir(dp);
    if (found == 0) return;

    sb_puts(sb, "\n# Git Workspace\n");
    sb_puts(sb, "- Note: current directory is a container holding child git worktrees (NOT a repo root itself):\n");
    for (int i = 0; i < found; i++) {
        sb_printf(sb, "  - %s", children[i]);
        if (branches[i][0]) sb_printf(sb, " (branch: %s)", branches[i]);
        sb_putc(sb, '\n');
    }
    sb_puts(sb, "- Use these paths directly (or switch with /cwd <dir>); avoid repeating pwd or git worktree list.\n");
}

bool pi_context_canonical_path(const char *path, char *out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = '\0';
    if (!path || !path[0]) return false;
    char resolved[PATH_MAX];
    if (realpath(path, resolved)) {
        snprintf(out, cap, "%s", resolved);
        return true;
    }
    snprintf(out, cap, "%s", path);
    return false;
}

static void append_git_workspace_info(const char *cwd, StrBuf *sb) {
    if (!cwd || !cwd[0] || !sb) return;
    char top[PATH_MAX] = {0};
    char git_dir[PATH_MAX] = {0};
    if (!pi_git_find_root(cwd, top, sizeof(top), git_dir, sizeof(git_dir))) {
        append_git_container_children(cwd, sb);
        return;
    }

    char branch[128] = {0};
    (void)git_read_head_from_gitdir(git_dir, branch, sizeof(branch), NULL, 0);

    sb_puts(sb, "\n# Git Workspace\n");
    sb_printf(sb, "- Active worktree: %s (active)", top);
    if (branch[0]) sb_printf(sb, " (branch: %s)", branch);
    sb_putc(sb, '\n');

    /* Enumerate sibling worktrees directly from <common_dir>/worktrees (zero popen). */
    char common_dir[PATH_MAX] = {0};
    bool is_linked = git_resolve_common_dir(git_dir, common_dir, sizeof(common_dir));
    StrBuf others;
    sb_init(&others);
    int count = 0;

    if (is_linked && common_dir[0]) {
        char main_wt[PATH_MAX] = {0};
        strip_trailing_dot_git(common_dir, main_wt, sizeof(main_wt));
        if (main_wt[0] && pi_is_dir(main_wt) && strcmp(main_wt, top) != 0) {
            char mbr[128] = {0};
            (void)git_read_head_from_gitdir(common_dir, mbr, sizeof(mbr), NULL, 0);
            sb_puts(&others, main_wt);
            if (mbr[0]) sb_printf(&others, " [%s]", mbr);
            count++;
        }
    }

    if (common_dir[0] && count < 8) {
        char *wt_root = pi_path_join(common_dir, "worktrees");
        DIR *dp = wt_root ? opendir(wt_root) : NULL;
        if (dp) {
            struct dirent *de;
            while ((de = readdir(dp)) != NULL && count < 8) {
                if (de->d_name[0] == '.') continue;
                char *wdir = pi_path_join(wt_root, de->d_name);
                if (!wdir || !pi_is_dir(wdir)) { free(wdir); continue; }
                char *gd_file = pi_path_join(wdir, "gitdir");
                char *raw_gd = gd_file ? pi_read_file(gd_file, NULL) : NULL;
                free(gd_file);
                if (raw_gd) {
                    char *tr = pi_trim_inplace(raw_gd);
                    char wt_path[PATH_MAX] = {0};
                    strip_trailing_dot_git(tr, wt_path, sizeof(wt_path));
                    if (wt_path[0] && pi_is_dir(wt_path) && strcmp(wt_path, top) != 0) {
                        char wbr[128] = {0};
                        (void)git_read_head_from_gitdir(wdir, wbr, sizeof(wbr), NULL, 0);
                        if (others.len > 0) sb_puts(&others, ", ");
                        sb_puts(&others, wt_path);
                        if (wbr[0]) sb_printf(&others, " [%s]", wbr);
                        count++;
                    }
                    free(raw_gd);
                }
                free(wdir);
            }
            closedir(dp);
        }
        free(wt_root);
    }

    if (others.len > 0) {
        sb_printf(sb, "- Other worktrees: %s\n", others.data);
    }
    sb_free(&others);
    sb_puts(sb, "- Use the paths above directly; avoid repeating pwd or git worktree list unless you switch directories.\n");
}

char *pi_context_build_system_prompt_ex(const char *cwd, const PiExtRuntime *rt, const PiContextOptions *opts) {
    StrBuf sb;
    sb_init(&sb);

    if (opts && opts->system_prompt_override && opts->system_prompt_override[0]) {
        sb_puts(&sb, opts->system_prompt_override);
    } else {
        sb_puts(&sb,
            "You are pi-c, a minimal native C23 coding agent compiled with FTLC.\n"
            "You help users inspect, edit, build, and debug code directly in their terminal.\n\n"
            "Available built-in tools: read, write, edit, bash, grep, find, ls.\n"
            "Guidelines:\n"
            "- Read files before editing them; use edit for targeted unique replacements.\n"
            "- Be concise, accurate, and verify changes with commands when helpful.\n"
            "- You can extend yourself with compile-in C extensions: create a .c file in "
            ".pi/c-extensions/<name>.c (using #include \"pi_ext.h\" and PI_EXTENSION(<name>)) "
            "and run `pi rebuild` to recompile everything into one fast executable.\n"
        );
    }

    sb_printf(&sb, "\n\nWorking directory: %s\n", cwd ? cwd : ".");
    if (opts && opts->model_label && opts->model_label[0]) {
        sb_printf(&sb, "Active model: %s\n", opts->model_label);
    }
    append_git_workspace_info(cwd, &sb);

    if (opts && opts->agent_mode_note && opts->agent_mode_note[0]) {
        sb_puts(&sb, "\n\n# Active Mode\n");
        sb_puts(&sb, opts->agent_mode_note);
        sb_putc(&sb, '\n');
    }

    if (!opts || !opts->no_context_files) {
        char *git_root = find_git_root(cwd);
        char *check_dir = pi_strdup(cwd ? cwd : ".");
        for (int depth = 0; depth < 32; depth++) {
            const char *files[] = { ".pi/SYSTEM.md", "AGENTS.md", "CLAUDE.md", NULL };
            for (int i = 0; files[i]; i++) {
                char *p = pi_path_join(check_dir, files[i]);
                if (pi_file_exists(p)) append_file_if_present(&sb, p, p);
                free(p);
            }
            if (git_root && strcmp(check_dir, git_root) == 0) break;
            if (!git_root && depth == 0) break;
            char *slash = strrchr(check_dir, '/');
            if (!slash || slash == check_dir) break;
            *slash = '\0';
        }
        free(check_dir);
        free(git_root);
    }

    if (!opts || !opts->no_skills) {
        StrBuf skills;
        sb_init(&skills);
        pi_context_list_skills(cwd, &skills);
        if (opts) {
            for (size_t i = 0; i < opts->extra_skill_count; i++) {
                add_single_skill_path(cwd, opts->extra_skills[i], &skills);
            }
        }
        if (skills.len > 0) {
            sb_puts(&sb, "\n\n# Discovered Skills\n");
            sb_puts(&sb, skills.data);
        }
        sb_free(&skills);
    } else if (opts && opts->extra_skill_count > 0) {
        StrBuf skills;
        sb_init(&skills);
        for (size_t i = 0; i < opts->extra_skill_count; i++) {
            add_single_skill_path(cwd, opts->extra_skills[i], &skills);
        }
        if (skills.len > 0) {
            sb_puts(&sb, "\n\n# Discovered Skills\n");
            sb_puts(&sb, skills.data);
        }
        sb_free(&skills);
    }

    if (rt && rt->system_notes.len > 0) {
        sb_puts(&sb, "\n\n# Extension Notes\n");
        sb_puts(&sb, rt->system_notes.data);
        sb_putc(&sb, '\n');
    }

    if (opts) {
        for (size_t i = 0; i < opts->append_prompt_count; i++) {
            if (opts->append_prompts[i] && opts->append_prompts[i][0]) {
                sb_puts(&sb, "\n\n");
                sb_puts(&sb, opts->append_prompts[i]);
            }
        }
    }

    return sb_take(&sb);
}

const char *pi_image_mime_for_path(const char *path) {
    if (!path) return NULL;
    const char *dot = strrchr(path, '.');
    if (!dot) return NULL;
    if (pi_strcasecmp(dot, ".png") == 0) return "image/png";
    if (pi_strcasecmp(dot, ".jpg") == 0 || pi_strcasecmp(dot, ".jpeg") == 0) return "image/jpeg";
    if (pi_strcasecmp(dot, ".webp") == 0) return "image/webp";
    if (pi_strcasecmp(dot, ".gif") == 0) return "image/gif";
    return NULL;
}

const char *pi_media_kind_for_path(const char *path) {
    if (!path) return NULL;
    const char *base = strrchr(path, '/');
    const char *dot = strrchr(base ? base + 1 : path, '.');
    if (!dot) return NULL;
    static const char *const kImg[] = {
        ".png", ".jpg", ".jpeg", ".webp", ".gif", ".heic", ".heif",
        ".bmp", ".tiff", ".tif", ".ico", ".avif", NULL
    };
    static const char *const kVid[] = {
        ".mp4", ".mov", ".m4v", ".mkv", ".webm", ".avi", ".wmv",
        ".flv", ".mpeg", ".mpg", NULL
    };
    static const char *const kAud[] = {
        ".mp3", ".wav", ".m4a", ".aac", ".ogg", ".opus", ".flac", NULL
    };
    static const char *const kDoc[] = {
        ".pdf", ".docx", ".doc", ".pptx", ".ppt", ".xlsx", ".xls",
        ".pages", ".key", ".numbers", NULL
    };
    static const char *const kArc[] = {
        ".zip", ".tar", ".gz", ".tgz", ".bz2", ".xz", ".7z", ".rar",
        ".dmg", ".pkg", ".iso", ".wasm", ".bin", ".exe", ".dylib", ".so", ".a", NULL
    };
    for (int i = 0; kImg[i]; i++) if (pi_strcasecmp(dot, kImg[i]) == 0) return "image";
    for (int i = 0; kVid[i]; i++) if (pi_strcasecmp(dot, kVid[i]) == 0) return "video";
    for (int i = 0; kAud[i]; i++) if (pi_strcasecmp(dot, kAud[i]) == 0) return "audio";
    for (int i = 0; kDoc[i]; i++) if (pi_strcasecmp(dot, kDoc[i]) == 0) return "document";
    for (int i = 0; kArc[i]; i++) if (pi_strcasecmp(dot, kArc[i]) == 0) return "archive";
    return NULL;
}

static void format_byte_size(off_t bytes, char *buf, size_t cap) {
    if (bytes >= 1024 * 1024) {
        snprintf(buf, cap, "%.1f MB", (double)bytes / (1024.0 * 1024.0));
    } else if (bytes >= 1024) {
        snprintf(buf, cap, "%.1f KB", (double)bytes / 1024.0);
    } else {
        snprintf(buf, cap, "%lld B", (long long)bytes);
    }
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static char *decode_file_uri_inplace(const char *s) {
    if (!s) return NULL;
    const char *p = s;
    bool is_uri = false;
    if (pi_starts_with(p, "file://localhost/")) {
        p += strlen("file://localhost");
        is_uri = true;
    } else if (pi_starts_with(p, "file:///")) {
        p += strlen("file://");
        is_uri = true;
    }
    if (!is_uri) return pi_strdup(s);
    StrBuf out;
    sb_init(&out);
    while (*p) {
        if (*p == '%' && p[1] && p[2]) {
            int hi = hex_val(p[1]), lo = hex_val(p[2]);
            if (hi >= 0 && lo >= 0) {
                sb_putc(&out, (char)((hi << 4) | lo));
                p += 3;
                continue;
            }
        }
        sb_putc(&out, *p++);
    }
    return sb_take(&out);
}

static bool extract_at_ref(const char *p, char **ref_out, const char **next_out) {
    if (!p || *p != '@') return false;
    const char *s = p + 1;
    StrBuf raw;
    sb_init(&raw);
    if (*s == '"' || *s == '\'') {
        char q = *s++;
        while (*s && *s != q) {
            if (q == '"' && *s == '\\' && s[1]) {
                s++;
                sb_putc(&raw, *s++);
                continue;
            }
            sb_putc(&raw, *s++);
        }
        if (*s != q) {
            sb_free(&raw);
            return false;
        }
        s++;
    } else {
        while (*s && *s != ' ' && *s != '\n' && *s != '\t' && *s != ',' && *s != ')') {
            if (*s == '\\' && s[1] && *s != '\n') {
                s++;
                sb_putc(&raw, *s++);
                continue;
            }
            sb_putc(&raw, *s++);
        }
    }
    if (raw.len == 0) {
        sb_free(&raw);
        return false;
    }
    char *decoded = decode_file_uri_inplace(raw.data);
    sb_free(&raw);
    *ref_out = decoded;
    *next_out = s;
    return decoded && decoded[0];
}

static bool path_needs_quotes(const char *p) {
    for (const char *s = p; *s; s++) {
        if (*s == ' ' || *s == '\t' || *s == '\n' || *s == '"' || *s == '\'' || *s == ',' || *s == ')') {
            return true;
        }
    }
    return false;
}

static void append_normalized_path_token(StrBuf *out, const char *path) {
    if (path_needs_quotes(path)) {
        sb_puts(out, "@\"");
        for (const char *s = path; *s; s++) {
            if (*s == '"' || *s == '\\') sb_putc(out, '\\');
            sb_putc(out, *s);
        }
        sb_puts(out, "\" ");
    } else {
        sb_putc(out, '@');
        sb_puts(out, path);
        sb_putc(out, ' ');
    }
}

bool pi_rewrite_leading_dropped_paths(const char *raw, StrBuf *out, size_t *out_count, char *first_name_out, size_t first_name_cap) {
    if (!raw || !out) return false;
    if (out_count) *out_count = 0;
    if (first_name_out && first_name_cap > 0) first_name_out[0] = '\0';

    const char *p = raw;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (!*p) return false;

    char *home = pi_home_dir();
    char *paths[32];
    size_t count = 0;

    while (*p && count < 32) {
        const char *save = p;
        StrBuf tok;
        sb_init(&tok);
        if (*p == '\'' || *p == '"') {
            char q = *p++;
            while (*p && *p != q) {
                if (q == '"' && *p == '\\' && p[1]) {
                    p++;
                    sb_putc(&tok, *p++);
                    continue;
                }
                sb_putc(&tok, *p++);
            }
            if (*p != q) { sb_free(&tok); p = save; break; }
            p++;
        } else {
            while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
                if (*p == '\\' && p[1] && p[1] != '\n') {
                    p++;
                    sb_putc(&tok, *p++);
                    continue;
                }
                sb_putc(&tok, *p++);
            }
        }
        if (tok.len == 0) { sb_free(&tok); p = save; break; }
        char *decoded = decode_file_uri_inplace(tok.data);
        sb_free(&tok);
        if (!decoded) { p = save; break; }

        char *resolved = NULL;
        if (pi_starts_with(decoded, "~/") && home) {
            resolved = pi_path_join(home, decoded + 2);
            free(decoded);
        } else {
            resolved = decoded;
        }
        struct stat st;
        if (!resolved || resolved[0] != '/' || stat(resolved, &st) != 0) {
            free(resolved);
            p = save;
            break;
        }
        paths[count++] = resolved;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    }
    free(home);

    if (count == 0) return false;
    for (size_t i = 0; i < count; i++) {
        append_normalized_path_token(out, paths[i]);
    }
    if (*p) sb_puts(out, p);
    if (out_count) *out_count = count;
    if (first_name_out && first_name_cap > 0) {
        const char *base = strrchr(paths[0], '/');
        base = base ? base + 1 : paths[0];
        snprintf(first_name_out, first_name_cap, "%s", base);
    }
    for (size_t i = 0; i < count; i++) free(paths[i]);
    return true;
}

bool pi_normalize_dropped_paths(const char *raw, StrBuf *out, size_t *out_count, char *first_name_out, size_t first_name_cap) {
    if (!raw || !out) return false;
    if (out_count) *out_count = 0;
    if (first_name_out && first_name_cap > 0) first_name_out[0] = '\0';

    const char *p = raw;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (!*p) return false;

    char *home = pi_home_dir();
    char *paths[32];
    size_t count = 0;
    bool valid = true;

    while (*p) {
        if (count >= 32) { valid = false; break; }
        StrBuf tok;
        sb_init(&tok);
        if (*p == '\'' || *p == '"') {
            char q = *p++;
            while (*p && *p != q) {
                if (q == '"' && *p == '\\' && p[1]) {
                    p++;
                    sb_putc(&tok, *p++);
                    continue;
                }
                sb_putc(&tok, *p++);
            }
            if (*p != q) { sb_free(&tok); valid = false; break; }
            p++;
        } else {
            while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
                if (*p == '\\' && p[1] && p[1] != '\n') {
                    p++;
                    sb_putc(&tok, *p++);
                    continue;
                }
                sb_putc(&tok, *p++);
            }
        }
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;

        if (tok.len == 0) { sb_free(&tok); valid = false; break; }
        char *decoded = decode_file_uri_inplace(tok.data);
        sb_free(&tok);
        if (!decoded) { valid = false; break; }

        char *resolved = NULL;
        if (pi_starts_with(decoded, "~/") && home) {
            resolved = pi_path_join(home, decoded + 2);
            free(decoded);
        } else {
            resolved = decoded;
        }
        struct stat st;
        if (!resolved || resolved[0] != '/' || stat(resolved, &st) != 0) {
            free(resolved);
            valid = false;
            break;
        }
        paths[count++] = resolved;
    }
    free(home);

    if (!valid || count == 0) {
        for (size_t i = 0; i < count; i++) free(paths[i]);
        return false;
    }

    for (size_t i = 0; i < count; i++) {
        if (path_needs_quotes(paths[i])) {
            sb_puts(out, "@\"");
            for (const char *s = paths[i]; *s; s++) {
                if (*s == '"' || *s == '\\') sb_putc(out, '\\');
                sb_putc(out, *s);
            }
            sb_puts(out, "\" ");
        } else {
            sb_putc(out, '@');
            sb_puts(out, paths[i]);
            sb_putc(out, ' ');
        }
    }
    if (out_count) *out_count = count;
    if (first_name_out && first_name_cap > 0) {
        const char *base = strrchr(paths[0], '/');
        base = base ? base + 1 : paths[0];
        snprintf(first_name_out, first_name_cap, "%s", base);
    }
    for (size_t i = 0; i < count; i++) free(paths[i]);
    return true;
}

static void attach_file(const char *cwd, const char *ref, StrBuf *out) {
    char *full = pi_path_resolve(cwd, ref);
    struct stat st;
    if (stat(full, &st) != 0) {
        free(full);
        return;
    }
    if (S_ISDIR(st.st_mode)) {
        sb_printf(out, "\n[attached directory: %s]\n", ref);
        free(full);
        return;
    }
    if (pi_image_mime_for_path(ref)) {
        sb_printf(out, "\n[attached image: %s]\n", ref);
        free(full);
        return;
    }
    const char *kind = pi_media_kind_for_path(ref);
    if (kind) {
        char sz[32];
        format_byte_size(st.st_size, sz, sizeof(sz));
        sb_printf(out, "\n[attached %s: %s (%s)]\n", kind, ref, sz);
        free(full);
        return;
    }
    size_t len = 0;
    char *content = pi_read_file(full, &len);
    free(full);
    if (content) {
        size_t probe = len < 512 ? len : 512;
        bool is_bin = false;
        for (size_t i = 0; i < probe; i++) {
            if (content[i] == '\0') { is_bin = true; break; }
        }
        if (is_bin) {
            char sz[32];
            format_byte_size((off_t)len, sz, sizeof(sz));
            sb_printf(out, "\n[attached binary file: %s (%s)]\n", ref, sz);
        } else {
            if (len > 32768) len = 32768;
            sb_printf(out, "\n<file path=\"%s\">\n", ref);
            sb_putn(out, content, len);
            if (len > 0 && content[len - 1] != '\n') sb_putc(out, '\n');
            sb_puts(out, "</file>\n");
        }
        free(content);
    }
}

static bool attach_single_image(const char *cwd, const char *ref, PiMessage *msg) {
    const char *mime = pi_image_mime_for_path(ref);
    if (!mime) return false;
    char *full = pi_path_resolve(cwd, ref);
    if (!pi_file_exists(full) || pi_is_dir(full)) {
        free(full);
        return false;
    }
    size_t len = 0;
    char *raw = pi_read_file(full, &len);
    free(full);
    if (!raw || len == 0 || len > 10 * 1024 * 1024) {
        free(raw);
        return false;
    }
    char *b64 = pi_base64_encode((const uint8_t *)raw, len);
    free(raw);
    if (!b64) return false;
    pi_msg_add_image(msg, mime, b64, ref);
    free(b64);
    return true;
}

size_t pi_context_attach_images(
    const char *cwd,
    const char *prompt,
    const char *const *extra_files,
    size_t extra_count,
    PiMessage *msg
) {
    if (!msg) return 0;
    size_t added = 0;
    for (size_t i = 0; i < extra_count; i++) {
        if (attach_single_image(cwd, extra_files[i], msg)) added++;
    }
    if (!prompt) return added;
    const char *p = prompt;
    while (*p) {
        if (*p == '@' && (p == prompt || p[-1] == ' ' || p[-1] == '\n' || p[-1] == '\t')) {
            char *ref = NULL;
            const char *next = NULL;
            if (extract_at_ref(p, &ref, &next)) {
                if (attach_single_image(cwd, ref, msg)) added++;
                free(ref);
                p = next;
                continue;
            }
        }
        p++;
    }
    return added;
}

char *pi_context_expand_at_files(const char *cwd, const char *prompt, const char *const *extra_files, size_t extra_count) {
    StrBuf out;
    sb_init(&out);
    for (size_t i = 0; i < extra_count; i++) {
        attach_file(cwd, extra_files[i], &out);
    }
    if (prompt) sb_puts(&out, prompt);
    /* Also scan inline @path tokens referencing existing files (supports quotes/escapes/file://) */
    if (prompt) {
        const char *p = prompt;
        while (*p) {
            if (*p == '@' && (p == prompt || p[-1] == ' ' || p[-1] == '\n' || p[-1] == '\t')) {
                char *ref = NULL;
                const char *next = NULL;
                if (extract_at_ref(p, &ref, &next)) {
                    char *full = pi_path_resolve(cwd, ref);
                    if (pi_file_exists(full)) {
                        attach_file(cwd, ref, &out);
                    }
                    free(full);
                    free(ref);
                    p = next;
                    continue;
                }
            }
            p++;
        }
    }
    return sb_take(&out);
}

static const char *tool_img_ext_for_mime(const char *mime_type) {
    if (!mime_type || !mime_type[0]) return "png";
    if (pi_icontains(mime_type, "jpeg") || pi_icontains(mime_type, "jpg")) return "jpg";
    if (pi_icontains(mime_type, "webp")) return "webp";
    if (pi_icontains(mime_type, "gif")) return "gif";
    return "png";
}

bool pi_tool_save_image_b64(const char *mime_type, const char *b64_data, char *path_out, size_t path_cap) {
    if (path_out && path_cap > 0) path_out[0] = '\0';
    if (!b64_data || !b64_data[0] || !path_out || path_cap < 32) return false;
    /* Reject absurdly large base64 payloads upfront (> ~11 MB encoded -> > 8 MB decoded). */
    size_t blen = strlen(b64_data);
    if (blen > 12 * 1024 * 1024) return false;

    size_t raw_len = 0;
    uint8_t *raw = pi_base64_decode(b64_data, &raw_len);
    if (!raw || raw_len == 0 || raw_len > 8 * 1024 * 1024) {
        free(raw);
        return false;
    }

    static unsigned long s_img_seq = 0;
    const char *ext = tool_img_ext_for_mime(mime_type);
    unsigned long pid = (unsigned long)getpid();
    int fd = -1;
    char candidate[PATH_MAX];
    for (int attempt = 0; attempt < 32; attempt++) {
        unsigned long seq = ++s_img_seq;
        int n = snprintf(candidate, sizeof(candidate), "/tmp/pi_tool_img_%lu_%lu.%s", pid, seq, ext);
        if (n <= 0 || (size_t)n >= sizeof(candidate) || (size_t)n >= path_cap) {
            free(raw);
            return false;
        }
        fd = open(candidate, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) break;
        if (errno != EEXIST) {
            free(raw);
            return false;
        }
    }
    if (fd < 0) {
        free(raw);
        return false;
    }

    size_t off = 0;
    bool ok = true;
    while (off < raw_len) {
        ssize_t w = write(fd, raw + off, raw_len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        off += (size_t)w;
    }
    if (close(fd) != 0) ok = false;
    free(raw);
    if (!ok) {
        unlink(candidate);
        return false;
    }
    strncpy(path_out, candidate, path_cap - 1);
    path_out[path_cap - 1] = '\0';
    return true;
}

static bool msg_has_image_label(const PiMessage *msg, const char *label) {
    if (!msg || !label) return false;
    for (size_t i = 0; i < msg->block_count; i++) {
        const PiContentBlock *b = &msg->blocks[i];
        if (b->type == PI_BLOCK_IMAGE && b->name && strcmp(b->name, label) == 0) {
            return true;
        }
    }
    return false;
}

size_t pi_tool_attach_result_images(const char *cwd, const char *tool_text, PiMessage *msg, size_t max_images) {
    if (!tool_text || !msg || max_images == 0) return 0;
    static const char kMarker[] = "[pi-image:";
    size_t klen = sizeof(kMarker) - 1;
    size_t attached = 0;
    const char *p = tool_text;

    while (attached < max_images) {
        const char *hit = strstr(p, kMarker);
        if (!hit) break;
        const char *mstart = hit + klen;
        const char *sep = strchr(mstart, ':');
        if (!sep || sep == mstart) { p = mstart; continue; }
        const char *vend = sep;
        for (const char *q = mstart; q < sep; q++) {
            if (*q == '\n' || *q == '\r' || *q == ']') { vend = NULL; break; }
        }
        if (!vend) { p = mstart; continue; }

        size_t mlen = (size_t)(sep - mstart);
        if (mlen < 6 || mlen >= 64 || strncmp(mstart, "image/", 6) != 0) {
            p = sep + 1;
            continue;
        }
        char mime[64];
        memcpy(mime, mstart, mlen);
        mime[mlen] = '\0';

        const char *pstart = sep + 1;
        const char *pend = pstart;
        while (*pend && *pend != ']' && *pend != '\n' && *pend != '\r') pend++;
        if (*pend != ']' || pend == pstart) {
            p = pend;
            continue;
        }
        size_t plen = (size_t)(pend - pstart);
        if (plen >= PATH_MAX) {
            p = pend + 1;
            continue;
        }
        char img_path[PATH_MAX];
        memcpy(img_path, pstart, plen);
        img_path[plen] = '\0';
        p = pend + 1;

        if (msg_has_image_label(msg, img_path)) continue;
        char *full = pi_path_resolve(cwd, img_path);
        if (!full || !pi_file_exists(full) || pi_is_dir(full)) {
            free(full);
            continue;
        }
        size_t raw_len = 0;
        char *raw = pi_read_file(full, &raw_len);
        free(full);
        if (!raw || raw_len == 0 || raw_len > 4 * 1024 * 1024) {
            free(raw);
            continue;
        }
        char *b64 = pi_base64_encode((const uint8_t *)raw, raw_len);
        free(raw);
        if (!b64) continue;
        pi_msg_add_image(msg, mime, b64, img_path);
        free(b64);
        attached++;
    }
    return attached;
}
