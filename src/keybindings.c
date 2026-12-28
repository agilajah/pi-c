#include "keybindings.h"
#include "json.h"
#include "settings.h"
#include "str.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void set_binding(PiKeybindings *kb, PiAction act, const char *label) {
    if (!kb || act <= PI_ACT_NONE || act >= PI_ACT_COUNT || !label || !label[0]) return;
    int kind = PI_KEY_NONE;
    unsigned char ch = 0;
    if (!pi_keybindings_parse_spec(label, &kind, &ch)) return;
    kb->specs[act].kind = kind;
    kb->specs[act].ch = ch;
    snprintf(kb->specs[act].label, sizeof(kb->specs[act].label), "%s", label);
}

void pi_keybindings_defaults(PiKeybindings *kb) {
    if (!kb) return;
    memset(kb, 0, sizeof(*kb));
    set_binding(kb, PI_ACT_MODEL_SELECTOR,  "ctrl+l");
    set_binding(kb, PI_ACT_CYCLE_MODEL,     "ctrl+p");
    set_binding(kb, PI_ACT_CYCLE_THINKING,  "shift+tab");
    set_binding(kb, PI_ACT_TOGGLE_TOOLS,    "ctrl+o");
    set_binding(kb, PI_ACT_TOGGLE_THINKING, "ctrl+t");
    set_binding(kb, PI_ACT_SCROLL_UP,       "pgup");
    set_binding(kb, PI_ACT_SCROLL_DOWN,     "pgdn");
    set_binding(kb, PI_ACT_INTERRUPT,       "esc");
    set_binding(kb, PI_ACT_CLEAR_OR_EXIT,   "ctrl+c");
    set_binding(kb, PI_ACT_EXIT_EMPTY,      "ctrl+d");
}

bool pi_keybindings_parse_spec(const char *spec, int *kind_out, unsigned char *ch_out) {
    if (!spec || !spec[0] || !kind_out || !ch_out) return false;
    *kind_out = PI_KEY_NONE;
    *ch_out = 0;

    char buf[64];
    size_t len = strlen(spec);
    if (len >= sizeof(buf)) len = sizeof(buf) - 1;
    size_t j = 0;
    for (size_t i = 0; i < len; i++) {
        char c = spec[i];
        if (c == ' ' || c == '\t') continue;
        buf[j++] = (char)tolower((unsigned char)c);
    }
    buf[j] = '\0';
    if (!buf[0]) return false;

    if (strcmp(buf, "shift+tab") == 0 || strcmp(buf, "s-tab") == 0) {
        *kind_out = PI_KEY_SHIFT_TAB;
        return true;
    }
    if (strcmp(buf, "pgup") == 0 || strcmp(buf, "pageup") == 0) {
        *kind_out = PI_KEY_PGUP;
        return true;
    }
    if (strcmp(buf, "pgdn") == 0 || strcmp(buf, "pagedown") == 0) {
        *kind_out = PI_KEY_PGDN;
        return true;
    }
    if (strcmp(buf, "esc") == 0 || strcmp(buf, "escape") == 0) {
        *kind_out = PI_KEY_ESC;
        return true;
    }
    if (strcmp(buf, "enter") == 0 || strcmp(buf, "return") == 0) {
        *kind_out = PI_KEY_ENTER;
        return true;
    }
    if (strcmp(buf, "tab") == 0) {
        *kind_out = PI_KEY_TAB;
        return true;
    }
    if (strcmp(buf, "home") == 0) {
        *kind_out = PI_KEY_HOME;
        return true;
    }
    if (strcmp(buf, "end") == 0) {
        *kind_out = PI_KEY_END;
        return true;
    }

    if ((pi_starts_with(buf, "ctrl+") || pi_starts_with(buf, "c-")) &&
        strlen(buf + (buf[1] == '-' ? 2 : 5)) == 1) {
        unsigned char c = (unsigned char)buf[buf[1] == '-' ? 2 : 5];
        if (c < 'a' || c > 'z') return false;
        *ch_out = c;
        switch (c) {
            case 'a': *kind_out = PI_KEY_CTRL_A; break;
            case 'c': *kind_out = PI_KEY_CTRL_C; break;
            case 'd': *kind_out = PI_KEY_CTRL_D; break;
            case 'e': *kind_out = PI_KEY_CTRL_E; break;
            case 'j': *kind_out = PI_KEY_CTRL_J; break;
            case 'k': *kind_out = PI_KEY_CTRL_K; break;
            case 'l': *kind_out = PI_KEY_CTRL_L; break;
            case 'o': *kind_out = PI_KEY_CTRL_O; break;
            case 'p': *kind_out = PI_KEY_CTRL_P; break;
            case 's': *kind_out = PI_KEY_CTRL_S; break;
            case 't': *kind_out = PI_KEY_CTRL_T; break;
            case 'u': *kind_out = PI_KEY_CTRL_U; break;
            case 'w': *kind_out = PI_KEY_CTRL_W; break;
            default:  *kind_out = PI_KEY_CTRL_CHAR; break;
        }
        return true;
    }

    if ((pi_starts_with(buf, "alt+") || pi_starts_with(buf, "m-")) &&
        strlen(buf + (buf[1] == '-' ? 2 : 4)) == 1) {
        unsigned char c = (unsigned char)buf[buf[1] == '-' ? 2 : 4];
        if (c < 33 || c > 126) return false;
        *kind_out = PI_KEY_ALT_CHAR;
        *ch_out = c;
        return true;
    }

    return false;
}

static PiAction action_from_name(const char *name) {
    if (!name) return PI_ACT_NONE;
    if (strcmp(name, "model_selector") == 0 || strcmp(name, "model") == 0) return PI_ACT_MODEL_SELECTOR;
    if (strcmp(name, "cycle_model") == 0) return PI_ACT_CYCLE_MODEL;
    if (strcmp(name, "cycle_thinking") == 0 || strcmp(name, "thinking") == 0) return PI_ACT_CYCLE_THINKING;
    if (strcmp(name, "toggle_tools") == 0 || strcmp(name, "expand_tools") == 0) return PI_ACT_TOGGLE_TOOLS;
    if (strcmp(name, "toggle_thinking") == 0) return PI_ACT_TOGGLE_THINKING;
    if (strcmp(name, "scroll_up") == 0) return PI_ACT_SCROLL_UP;
    if (strcmp(name, "scroll_down") == 0) return PI_ACT_SCROLL_DOWN;
    if (strcmp(name, "open_tree") == 0 || strcmp(name, "tree") == 0) return PI_ACT_OPEN_TREE;
    if (strcmp(name, "fork") == 0) return PI_ACT_FORK;
    if (strcmp(name, "interrupt") == 0) return PI_ACT_INTERRUPT;
    if (strcmp(name, "clear_or_exit") == 0) return PI_ACT_CLEAR_OR_EXIT;
    if (strcmp(name, "exit_empty") == 0) return PI_ACT_EXIT_EMPTY;
    return PI_ACT_NONE;
}

bool pi_keybindings_load_file(PiKeybindings *kb, const char *path) {
    if (!kb || !path || !path[0]) return false;
    char *raw = pi_read_file(path, NULL);
    if (!raw) return false;
    char err[128];
    JsonVal *root = json_parse(raw, err, sizeof(err));
    free(raw);
    if (!root || root->type != JSON_OBJ) {
        json_free(root);
        return false;
    }
    for (size_t i = 0; i < root->obj_len; i++) {
        PiAction act = action_from_name(root->obj_pairs[i].key);
        JsonVal *val = root->obj_pairs[i].val;
        if (act != PI_ACT_NONE && val && val->type == JSON_STR) {
            set_binding(kb, act, val->str_val);
        }
    }
    json_free(root);
    return true;
}

bool pi_keybindings_load(PiKeybindings *kb, const char *cwd) {
    if (!kb) return false;
    pi_keybindings_defaults(kb);
    bool loaded = false;

    char *adir = pi_settings_agent_dir();
    char *gpath = pi_path_join(adir, "keybindings.json");
    if (pi_keybindings_load_file(kb, gpath)) loaded = true;
    free(gpath);
    free(adir);

    if (cwd && cwd[0]) {
        char *lpath = pi_path_join(cwd, ".pi/keybindings.json");
        if (pi_keybindings_load_file(kb, lpath)) loaded = true;
        free(lpath);
    }
    return loaded;
}

PiAction pi_keybindings_match(const PiKeybindings *kb, int key_kind, unsigned char ch) {
    if (!kb || key_kind == PI_KEY_NONE) return PI_ACT_NONE;
    for (int i = 1; i < PI_ACT_COUNT; i++) {
        const PiKeySpec *sp = &kb->specs[i];
        if (sp->kind == PI_KEY_NONE) continue;
        if (sp->kind == key_kind) {
            if (key_kind == PI_KEY_ALT_CHAR || key_kind == PI_KEY_CTRL_CHAR) {
                if ((unsigned char)tolower(sp->ch) == (unsigned char)tolower(ch)) return (PiAction)i;
            } else {
                return (PiAction)i;
            }
        }
    }
    return PI_ACT_NONE;
}

const char *pi_keybindings_label(const PiKeybindings *kb, PiAction act) {
    if (!kb || act <= PI_ACT_NONE || act >= PI_ACT_COUNT) return "";
    return kb->specs[act].label[0] ? kb->specs[act].label : "unbound";
}
