#include "context.h"
#include "packages.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static void attach_file(const char *cwd, const char *ref, StrBuf *out) {
    if (pi_image_mime_for_path(ref)) {
        char *full = pi_path_resolve(cwd, ref);
        if (pi_file_exists(full) && !pi_is_dir(full)) {
            sb_printf(out, "\n[attached image: %s]\n", ref);
        }
        free(full);
        return;
    }
    char *full = pi_path_resolve(cwd, ref);
    size_t len = 0;
    char *content = pi_read_file(full, &len);
    if (content) {
        if (len > 32768) len = 32768;
        sb_printf(out, "\n<file path=\"%s\">\n", ref);
        sb_putn(out, content, len);
        if (len > 0 && content[len - 1] != '\n') sb_putc(out, '\n');
        sb_puts(out, "</file>\n");
        free(content);
    }
    free(full);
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
            const char *start = p + 1;
            const char *end = start;
            while (*end && *end != ' ' && *end != '\n' && *end != '\t' && *end != ',' && *end != ')') end++;
            if (end > start) {
                char *ref = pi_strndup(start, (size_t)(end - start));
                if (attach_single_image(cwd, ref, msg)) added++;
                free(ref);
            }
            p = end;
            continue;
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
    /* Also scan inline @path tokens referencing existing files */
    if (prompt) {
        const char *p = prompt;
        while (*p) {
            if (*p == '@' && (p == prompt || p[-1] == ' ' || p[-1] == '\n' || p[-1] == '\t')) {
                const char *start = p + 1;
                const char *end = start;
                while (*end && *end != ' ' && *end != '\n' && *end != '\t' && *end != ',' && *end != ')') end++;
                if (end > start) {
                    char *ref = pi_strndup(start, (size_t)(end - start));
                    char *full = pi_path_resolve(cwd, ref);
                    if (pi_file_exists(full) && !pi_is_dir(full)) {
                        attach_file(cwd, ref, &out);
                    }
                    free(full);
                    free(ref);
                }
                p = end;
                continue;
            }
            p++;
        }
    }
    return sb_take(&out);
}
