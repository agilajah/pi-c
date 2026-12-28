#include "templates.h"
#include "settings.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void pi_templates_init(PiTemplateSet *ts) {
    memset(ts, 0, sizeof(*ts));
}

void pi_templates_free(PiTemplateSet *ts) {
    if (!ts) return;
    for (size_t i = 0; i < ts->count; i++) {
        free(ts->items[i].name);
        free(ts->items[i].description);
        free(ts->items[i].body);
        free(ts->items[i].path);
    }
    free(ts->items);
    memset(ts, 0, sizeof(*ts));
}

static void upsert_template(PiTemplateSet *ts, const char *name, const char *desc, const char *body, const char *path) {
    if (!ts || !name || !name[0]) return;
    for (size_t i = 0; i < ts->count; i++) {
        if (strcmp(ts->items[i].name, name) == 0) {
            free(ts->items[i].description);
            free(ts->items[i].body);
            free(ts->items[i].path);
            ts->items[i].description = pi_strdup(desc ? desc : "");
            ts->items[i].body = pi_strdup(body ? body : "");
            ts->items[i].path = pi_strdup(path ? path : "");
            return;
        }
    }
    if (ts->count == ts->cap) {
        size_t ncap = ts->cap ? ts->cap * 2 : 16;
        PiPromptTemplate *ni = (PiPromptTemplate *)realloc(ts->items, ncap * sizeof(PiPromptTemplate));
        if (!ni) return;
        ts->items = ni;
        ts->cap = ncap;
    }
    PiPromptTemplate *t = &ts->items[ts->count++];
    t->name = pi_strdup(name);
    t->description = pi_strdup(desc ? desc : "");
    t->body = pi_strdup(body ? body : "");
    t->path = pi_strdup(path ? path : "");
}

static char *strip_quotes_inplace(char *s) {
    s = pi_trim_inplace(s);
    size_t l = strlen(s);
    if (l >= 2 && ((s[0] == '"' && s[l - 1] == '"') || (s[0] == '\'' && s[l - 1] == '\''))) {
        s[l - 1] = '\0';
        return s + 1;
    }
    return s;
}

static void load_template_file(PiTemplateSet *ts, const char *path) {
    size_t len = 0;
    char *raw = pi_read_file(path, &len);
    if (!raw) return;

    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    char *name = pi_strdup(base);
    if (pi_ends_with(name, ".md")) name[strlen(name) - 3] = '\0';
    char *desc = NULL;
    const char *body = raw;

    if (pi_starts_with(raw, "---\n") || pi_starts_with(raw, "---\r\n")) {
        char *p = strchr(raw, '\n');
        if (p) {
            p++;
            char *fm_start = p;
            char *fm_end = NULL;
            while (*p) {
                if (pi_starts_with(p, "---\n") || pi_starts_with(p, "---\r\n") || strcmp(p, "---") == 0) {
                    fm_end = p;
                    break;
                }
                char *nl = strchr(p, '\n');
                if (!nl) break;
                p = nl + 1;
            }
            if (fm_end) {
                char *fm = pi_strndup(fm_start, (size_t)(fm_end - fm_start));
                char *lp = fm;
                while (*lp) {
                    char *nl = strchr(lp, '\n');
                    if (nl) *nl = '\0';
                    char *tr = pi_trim_inplace(lp);
                    if (pi_starts_with(tr, "name:")) {
                        char *v = strip_quotes_inplace(tr + 5);
                        if (v[0]) { free(name); name = pi_strdup(v); }
                    } else if (pi_starts_with(tr, "description:")) {
                        char *v = strip_quotes_inplace(tr + 12);
                        if (v[0]) { free(desc); desc = pi_strdup(v); }
                    }
                    if (!nl) break;
                    lp = nl + 1;
                }
                free(fm);
                char *after = strchr(fm_end, '\n');
                body = after ? after + 1 : "";
            }
        }
    }

    if (!desc || !desc[0]) {
        /* Fallback description from first non-empty line */
        const char *p = body;
        while (*p == '\n' || *p == '\r' || *p == ' ' || *p == '\t') p++;
        const char *nl = strchr(p, '\n');
        size_t dl = nl ? (size_t)(nl - p) : strlen(p);
        if (dl > 72) dl = 72;
        free(desc);
        desc = dl > 0 ? pi_strndup(p, dl) : pi_strdup("prompt template");
    }

    upsert_template(ts, name, desc, body, path);
    free(name);
    free(desc);
    free(raw);
}

static void scan_templates_dir(PiTemplateSet *ts, const char *dir) {
    if (!dir || !dir[0]) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        if (!pi_ends_with(ent->d_name, ".md")) continue;
        char *full = pi_path_join(dir, ent->d_name);
        if (!pi_is_dir(full)) load_template_file(ts, full);
        free(full);
    }
    closedir(d);
}

void pi_templates_load(
    PiTemplateSet *ts,
    const char *cwd,
    const char *const *extra_paths,
    size_t extra_count,
    const char *const *pkg_dirs,
    size_t pkg_count,
    bool disabled
) {
    if (!ts || disabled) return;

    char *adir = pi_settings_agent_dir();
    char *g1 = pi_path_join(adir, "prompts");
    scan_templates_dir(ts, g1);
    free(g1);
    free(adir);

    char *home = pi_home_dir();
    char *g2 = pi_path_join(home, ".pi/prompts");
    scan_templates_dir(ts, g2);
    free(g2);
    free(home);

    for (size_t i = 0; i < pkg_count; i++) {
        if (!pkg_dirs || !pkg_dirs[i]) continue;
        char *pd = pi_path_join(pkg_dirs[i], "prompts");
        scan_templates_dir(ts, pd);
        free(pd);
    }

    if (cwd && cwd[0]) {
        char *ldir = pi_path_join(cwd, ".pi/prompts");
        scan_templates_dir(ts, ldir);
        free(ldir);
    }

    for (size_t i = 0; i < extra_count; i++) {
        if (!extra_paths || !extra_paths[i]) continue;
        char *full = pi_path_resolve(cwd, extra_paths[i]);
        if (pi_is_dir(full)) scan_templates_dir(ts, full);
        else if (pi_file_exists(full)) load_template_file(ts, full);
        free(full);
    }
}

const PiPromptTemplate *pi_templates_find(const PiTemplateSet *ts, const char *name) {
    if (!ts || !name || !name[0]) return NULL;
    for (size_t i = 0; i < ts->count; i++) {
        if (strcmp(ts->items[i].name, name) == 0) return &ts->items[i];
    }
    return NULL;
}

static size_t split_template_args(const char *args_str, char **out_argv, size_t max_args) {
    if (!args_str || !args_str[0] || max_args == 0) return 0;
    size_t n = 0;
    const char *p = args_str;
    while (*p && n < max_args) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        StrBuf tok;
        sb_init(&tok);
        char quote = 0;
        while (*p) {
            if (!quote && isspace((unsigned char)*p)) break;
            if (!quote && (*p == '"' || *p == '\'')) {
                quote = *p++;
                continue;
            }
            if (quote && *p == quote) {
                quote = 0;
                p++;
                continue;
            }
            if (*p == '\\' && quote != '\'' && p[1]) {
                p++;
                sb_putc(&tok, *p++);
                continue;
            }
            sb_putc(&tok, *p++);
        }
        out_argv[n++] = sb_take(&tok);
    }
    return n;
}

char *pi_templates_expand(const PiPromptTemplate *tpl, const char *args_str) {
    if (!tpl || !tpl->body) return pi_strdup("");
    const char *raw_args = (args_str && args_str[0]) ? args_str : "";
    char *argv[32];
    size_t argc = split_template_args(raw_args, argv, 32);

    StrBuf out;
    sb_init(&out);
    bool used_placeholder = false;

    const char *p = tpl->body;
    while (*p) {
        if (*p == '$') {
            if (pi_starts_with(p, "$ARGUMENTS")) {
                sb_puts(&out, raw_args);
                p += 10;
                used_placeholder = true;
                continue;
            }
            if (p[1] == '@') {
                sb_puts(&out, raw_args);
                p += 2;
                used_placeholder = true;
                continue;
            }
            if (pi_starts_with(p, "${@:")) {
                const char *num = p + 4;
                char *end = NULL;
                long idx = strtol(num, &end, 10);
                if (end && *end == '}' && idx >= 1) {
                    size_t start = (size_t)(idx - 1);
                    for (size_t i = start; i < argc; i++) {
                        if (i > start) sb_putc(&out, ' ');
                        sb_puts(&out, argv[i]);
                    }
                    p = end + 1;
                    used_placeholder = true;
                    continue;
                }
            }
            if (p[1] >= '1' && p[1] <= '9') {
                size_t idx = (size_t)(p[1] - '1');
                if (idx < argc) sb_puts(&out, argv[idx]);
                p += 2;
                used_placeholder = true;
                continue;
            }
        }
        sb_putc(&out, *p++);
    }

    if (!used_placeholder && raw_args[0]) {
        if (out.len > 0 && out.data[out.len - 1] != '\n') sb_putc(&out, '\n');
        sb_puts(&out, "\n");
        sb_puts(&out, raw_args);
    }

    for (size_t i = 0; i < argc; i++) free(argv[i]);
    return sb_take(&out);
}

void pi_templates_list(const PiTemplateSet *ts, StrBuf *out) {
    if (!out) return;
    if (!ts || ts->count == 0) {
        sb_puts(out, "No prompt templates loaded (.pi/prompts/*.md or ~/.pi/agent/prompts/*.md).\n");
        return;
    }
    sb_printf(out, "Prompt templates (%zu):\n", ts->count);
    for (size_t i = 0; i < ts->count; i++) {
        sb_printf(out, "  /%-16s %s\n", ts->items[i].name, ts->items[i].description ? ts->items[i].description : "");
    }
}
