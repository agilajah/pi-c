#include "theme.h"
#include "json.h"
#include "packages.h"
#include "screen.h"
#include "settings.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static PiTheme g_active_theme;
static bool g_theme_inited = false;
static char g_active_theme_path[1024] = {0};
static time_t g_active_theme_mtime = 0;

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool hex_to_ansi(const char *hex, bool is_bg, char *out, size_t cap) {
    if (!hex || hex[0] != '#' || strlen(hex) != 7) return false;
    int r1 = hex_val(hex[1]), r2 = hex_val(hex[2]);
    int g1 = hex_val(hex[3]), g2 = hex_val(hex[4]);
    int b1 = hex_val(hex[5]), b2 = hex_val(hex[6]);
    if (r1 < 0 || r2 < 0 || g1 < 0 || g2 < 0 || b1 < 0 || b2 < 0) return false;
    int r = r1 * 16 + r2, g = g1 * 16 + g2, b = b1 * 16 + b2;
    snprintf(out, cap, "\x1b[%d;2;%d;%d;%dm", is_bg ? 48 : 38, r, g, b);
    return true;
}

void pi_theme_builtin(const char *name, PiTheme *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    const char *n = (name && name[0]) ? name : "dark";

    if (pi_strcasecmp(n, "light") == 0) {
        snprintf(out->name, sizeof(out->name), "light");
        hex_to_ansi("#e9eef6", true,  out->bg_user,     sizeof(out->bg_user));
        hex_to_ansi("#e4f3e8", true,  out->bg_tool_ok,  sizeof(out->bg_tool_ok));
        hex_to_ansi("#fae6e8", true,  out->bg_tool_err, sizeof(out->bg_tool_err));
        hex_to_ansi("#f2f4f8", true,  out->bg_modal,    sizeof(out->bg_modal));
        hex_to_ansi("#d7e3f7", true,  out->bg_sel,      sizeof(out->bg_sel));
        hex_to_ansi("#1f2430", false, out->fg_text,     sizeof(out->fg_text));
        hex_to_ansi("#5d6678", false, out->fg_dim,      sizeof(out->fg_dim));
        hex_to_ansi("#9a6700", false, out->fg_amber,    sizeof(out->fg_amber));
        hex_to_ansi("#0969da", false, out->fg_cyan,     sizeof(out->fg_cyan));
        hex_to_ansi("#1a7f37", false, out->fg_green,    sizeof(out->fg_green));
        hex_to_ansi("#cf222e", false, out->fg_red,      sizeof(out->fg_red));
        hex_to_ansi("#8250df", false, out->fg_purple,   sizeof(out->fg_purple));
        hex_to_ansi("#218bff", false, out->fg_blue,     sizeof(out->fg_blue));
        hex_to_ansi("#afb8c1", false, out->fg_border,   sizeof(out->fg_border));
    } else if (pi_strcasecmp(n, "orbital") == 0) {
        snprintf(out->name, sizeof(out->name), "orbital");
        hex_to_ansi("#162138", true,  out->bg_user,     sizeof(out->bg_user));
        hex_to_ansi("#10292b", true,  out->bg_tool_ok,  sizeof(out->bg_tool_ok));
        hex_to_ansi("#321922", true,  out->bg_tool_err, sizeof(out->bg_tool_err));
        hex_to_ansi("#0f172a", true,  out->bg_modal,    sizeof(out->bg_modal));
        hex_to_ansi("#1e3a5f", true,  out->bg_sel,      sizeof(out->bg_sel));
        hex_to_ansi("#e8f0ff", false, out->fg_text,     sizeof(out->fg_text));
        hex_to_ansi("#8ca0c2", false, out->fg_dim,      sizeof(out->fg_dim));
        hex_to_ansi("#ffd166", false, out->fg_amber,    sizeof(out->fg_amber));
        hex_to_ansi("#67e8f9", false, out->fg_cyan,     sizeof(out->fg_cyan));
        hex_to_ansi("#6ee7b7", false, out->fg_green,    sizeof(out->fg_green));
        hex_to_ansi("#fb7185", false, out->fg_red,      sizeof(out->fg_red));
        hex_to_ansi("#c4b5fd", false, out->fg_purple,   sizeof(out->fg_purple));
        hex_to_ansi("#60a5fa", false, out->fg_blue,     sizeof(out->fg_blue));
        hex_to_ansi("#334e73", false, out->fg_border,   sizeof(out->fg_border));
    } else if (pi_strcasecmp(n, "blood") == 0) {
        snprintf(out->name, sizeof(out->name), "blood");
        hex_to_ansi("#2f1a1d", true,  out->bg_user,     sizeof(out->bg_user));
        hex_to_ansi("#1e2820", true,  out->bg_tool_ok,  sizeof(out->bg_tool_ok));
        hex_to_ansi("#3f171c", true,  out->bg_tool_err, sizeof(out->bg_tool_err));
        hex_to_ansi("#1f1215", true,  out->bg_modal,    sizeof(out->bg_modal));
        hex_to_ansi("#4b2128", true,  out->bg_sel,      sizeof(out->bg_sel));
        hex_to_ansi("#f4e6e8", false, out->fg_text,     sizeof(out->fg_text));
        hex_to_ansi("#a6848a", false, out->fg_dim,      sizeof(out->fg_dim));
        hex_to_ansi("#f4a261", false, out->fg_amber,    sizeof(out->fg_amber));
        hex_to_ansi("#f28482", false, out->fg_cyan,     sizeof(out->fg_cyan));
        hex_to_ansi("#95d5b2", false, out->fg_green,    sizeof(out->fg_green));
        hex_to_ansi("#ff6b6b", false, out->fg_red,      sizeof(out->fg_red));
        hex_to_ansi("#d8a7ca", false, out->fg_purple,   sizeof(out->fg_purple));
        hex_to_ansi("#e5989b", false, out->fg_blue,     sizeof(out->fg_blue));
        hex_to_ansi("#6e3a42", false, out->fg_border,   sizeof(out->fg_border));
    } else {
        /* Default "dark" theme matching original screen.h palette */
        snprintf(out->name, sizeof(out->name), "dark");
        snprintf(out->bg_user,     sizeof(out->bg_user),     "%s", PI_BG_USER);
        snprintf(out->bg_tool_ok,  sizeof(out->bg_tool_ok),  "%s", PI_BG_TOOL_OK);
        snprintf(out->bg_tool_err, sizeof(out->bg_tool_err), "%s", PI_BG_TOOL_ERR);
        snprintf(out->bg_modal,    sizeof(out->bg_modal),    "%s", PI_BG_MODAL);
        snprintf(out->bg_sel,      sizeof(out->bg_sel),      "%s", PI_BG_SEL);
        snprintf(out->fg_text,     sizeof(out->fg_text),     "%s", PI_FG_TEXT);
        snprintf(out->fg_dim,      sizeof(out->fg_dim),      "%s", PI_FG_DIM);
        snprintf(out->fg_amber,    sizeof(out->fg_amber),    "%s", PI_FG_AMBER);
        snprintf(out->fg_cyan,     sizeof(out->fg_cyan),     "%s", PI_FG_CYAN);
        snprintf(out->fg_green,    sizeof(out->fg_green),    "%s", PI_FG_GREEN);
        snprintf(out->fg_red,      sizeof(out->fg_red),      "%s", PI_FG_RED);
        snprintf(out->fg_purple,   sizeof(out->fg_purple),   "%s", PI_FG_PURPLE);
        snprintf(out->fg_blue,     sizeof(out->fg_blue),     "%s", PI_FG_BLUE);
        snprintf(out->fg_border,   sizeof(out->fg_border),   "%s", PI_FG_BORDER);
    }
}

static void apply_json_color(JsonVal *root, const char *key, bool is_bg, char *dst, size_t cap) {
    const char *v = json_get_str(root, key, NULL);
    if (!v) return;
    if (v[0] == '#') hex_to_ansi(v, is_bg, dst, cap);
}

bool pi_theme_load_file(const char *path, PiTheme *out) {
    if (!path || !out) return false;
    char *raw = pi_read_file(path, NULL);
    if (!raw) return false;
    char err[128];
    JsonVal *root = json_parse(raw, err, sizeof(err));
    free(raw);
    if (!root || root->type != JSON_OBJ) {
        json_free(root);
        return false;
    }
    pi_theme_builtin("dark", out);
    const char *nm = json_get_str(root, "name", NULL);
    if (nm && nm[0]) snprintf(out->name, sizeof(out->name), "%s", nm);
    else {
        const char *base = strrchr(path, '/');
        base = base ? base + 1 : path;
        snprintf(out->name, sizeof(out->name), "%s", base);
        if (pi_ends_with(out->name, ".json")) out->name[strlen(out->name) - 5] = '\0';
    }
    JsonVal *colors = json_obj_get(root, "colors");
    JsonVal *src = (colors && colors->type == JSON_OBJ) ? colors : root;

    apply_json_color(src, "bg_user",     true,  out->bg_user,     sizeof(out->bg_user));
    apply_json_color(src, "bg_tool_ok",  true,  out->bg_tool_ok,  sizeof(out->bg_tool_ok));
    apply_json_color(src, "bg_tool_err", true,  out->bg_tool_err, sizeof(out->bg_tool_err));
    apply_json_color(src, "bg_modal",    true,  out->bg_modal,    sizeof(out->bg_modal));
    apply_json_color(src, "bg_sel",      true,  out->bg_sel,      sizeof(out->bg_sel));
    apply_json_color(src, "fg_text",     false, out->fg_text,     sizeof(out->fg_text));
    apply_json_color(src, "fg_dim",      false, out->fg_dim,      sizeof(out->fg_dim));
    apply_json_color(src, "fg_amber",    false, out->fg_amber,    sizeof(out->fg_amber));
    apply_json_color(src, "fg_cyan",     false, out->fg_cyan,     sizeof(out->fg_cyan));
    apply_json_color(src, "fg_green",    false, out->fg_green,    sizeof(out->fg_green));
    apply_json_color(src, "fg_red",      false, out->fg_red,      sizeof(out->fg_red));
    apply_json_color(src, "fg_purple",   false, out->fg_purple,   sizeof(out->fg_purple));
    apply_json_color(src, "fg_blue",     false, out->fg_blue,     sizeof(out->fg_blue));
    apply_json_color(src, "fg_border",   false, out->fg_border,   sizeof(out->fg_border));
    json_free(root);
    pi_theme_track_file(path);
    return true;
}

static bool try_theme_in_dir(const char *dir, const char *name, PiTheme *out) {
    if (!dir || !name) return false;
    StrBuf p; sb_init(&p);
    sb_printf(&p, "%s/%s%s", dir, name, pi_ends_with(name, ".json") ? "" : ".json");
    bool ok = pi_file_exists(p.data) && pi_theme_load_file(p.data, out);
    sb_free(&p);
    return ok;
}

bool pi_theme_resolve(const char *cwd, const char *name_or_path, const char *extra_theme_path, bool no_themes, PiTheme *out) {
    if (!out) return false;
    if (no_themes) {
        pi_theme_builtin("dark", out);
        return true;
    }
    if (extra_theme_path && extra_theme_path[0]) {
        char *full = pi_path_resolve(cwd, extra_theme_path);
        bool ok = pi_theme_load_file(full, out);
        free(full);
        if (ok && (!name_or_path || !name_or_path[0])) return true;
        if (ok && name_or_path && pi_strcasecmp(out->name, name_or_path) == 0) return true;
    }
    if (!name_or_path || !name_or_path[0]) {
        pi_theme_builtin("dark", out);
        return true;
    }
    if (pi_strcasecmp(name_or_path, "dark") == 0 ||
        pi_strcasecmp(name_or_path, "light") == 0 ||
        pi_strcasecmp(name_or_path, "orbital") == 0 ||
        pi_strcasecmp(name_or_path, "blood") == 0) {
        pi_theme_builtin(name_or_path, out);
        return true;
    }
    char *direct = pi_path_resolve(cwd, name_or_path);
    if (pi_file_exists(direct) && !pi_is_dir(direct)) {
        bool ok = pi_theme_load_file(direct, out);
        free(direct);
        if (ok) return true;
    } else {
        free(direct);
    }

    if (cwd && cwd[0]) {
        char *ldir = pi_path_join(cwd, ".pi/themes");
        bool ok = try_theme_in_dir(ldir, name_or_path, out);
        free(ldir);
        if (ok) return true;
    }

    size_t pn = 0;
    char **pdirs = pi_packages_dirs(cwd, &pn);
    for (size_t i = 0; i < pn; i++) {
        char *pd = pi_path_join(pdirs[i], "themes");
        bool ok = try_theme_in_dir(pd, name_or_path, out);
        free(pd);
        if (ok) {
            pi_packages_free_dirs(pdirs, pn);
            return true;
        }
    }
    pi_packages_free_dirs(pdirs, pn);

    char *adir = pi_settings_agent_dir();
    char *gdir = pi_path_join(adir, "themes");
    bool ok = try_theme_in_dir(gdir, name_or_path, out);
    free(gdir);
    free(adir);
    if (ok) return true;

    pi_theme_builtin("dark", out);
    return false;
}

static void list_theme_dir(const char *dir, StrBuf *out) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.' || !pi_ends_with(ent->d_name, ".json")) continue;
        char *nm = pi_strdup(ent->d_name);
        nm[strlen(nm) - 5] = '\0';
        sb_printf(out, "  %s (custom: %s/%s)\n", nm, dir, ent->d_name);
        free(nm);
    }
    closedir(d);
}

void pi_theme_list_names(const char *cwd, StrBuf *out) {
    if (!out) return;
    sb_puts(out, "Built-in themes:\n  dark     (default)\n  light\n  orbital\n  blood\n");
    if (cwd && cwd[0]) {
        char *ldir = pi_path_join(cwd, ".pi/themes");
        list_theme_dir(ldir, out);
        free(ldir);
    }
    char *adir = pi_settings_agent_dir();
    char *gdir = pi_path_join(adir, "themes");
    list_theme_dir(gdir, out);
    free(gdir);
    free(adir);
}

const PiTheme *pi_theme_active(void) {
    if (!g_theme_inited) {
        pi_theme_builtin("dark", &g_active_theme);
        g_theme_inited = true;
    }
    return &g_active_theme;
}

void pi_theme_set_active(const PiTheme *t) {
    if (!t) return;
    g_active_theme = *t;
    g_theme_inited = true;
}

void pi_theme_track_file(const char *path) {
    if (!path || !path[0]) {
        g_active_theme_path[0] = '\0';
        g_active_theme_mtime = 0;
        return;
    }
    struct stat st;
    if (stat(path, &st) == 0) {
        snprintf(g_active_theme_path, sizeof(g_active_theme_path), "%s", path);
        g_active_theme_mtime = st.st_mtime;
    }
}

bool pi_theme_check_reload(void) {
    if (!g_active_theme_path[0]) return false;
    struct stat st;
    if (stat(g_active_theme_path, &st) != 0) return false;
    if (st.st_mtime == g_active_theme_mtime) return false;
    PiTheme tmp;
    if (!pi_theme_load_file(g_active_theme_path, &tmp)) {
        /* Half-written or invalid JSON: wait for the next frame. */
        return false;
    }
    g_active_theme = tmp;
    g_theme_inited = true;
    g_active_theme_mtime = st.st_mtime;
    return true;
}
