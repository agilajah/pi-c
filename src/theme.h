#ifndef PI_THEME_H
#define PI_THEME_H

#include "str.h"
#include <stdbool.h>
#include <stddef.h>

typedef struct PiTheme {
    char name[64];
    char bg_user[32];
    char bg_tool_ok[32];
    char bg_tool_err[32];
    char bg_modal[32];
    char bg_sel[32];
    char fg_text[32];
    char fg_dim[32];
    char fg_amber[32];
    char fg_cyan[32];
    char fg_green[32];
    char fg_red[32];
    char fg_purple[32];
    char fg_blue[32];
    char fg_border[32];
} PiTheme;

void pi_theme_builtin(const char *name, PiTheme *out);
bool pi_theme_load_file(const char *path, PiTheme *out);
bool pi_theme_resolve(const char *cwd, const char *name_or_path, const char *extra_theme_path, bool no_themes, PiTheme *out);
void pi_theme_list_names(const char *cwd, StrBuf *out);

const PiTheme *pi_theme_active(void);
void pi_theme_set_active(const PiTheme *t);
bool pi_theme_check_reload(void);
void pi_theme_track_file(const char *path);

#endif /* PI_THEME_H */
