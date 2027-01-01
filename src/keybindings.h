#ifndef PI_KEYBINDINGS_H
#define PI_KEYBINDINGS_H

#include <stdbool.h>
#include <stddef.h>

/* Shared key codes between keybindings.c and tui.c */
typedef enum PiKeyKind {
    PI_KEY_NONE = 0,
    PI_KEY_CHAR,
    PI_KEY_ENTER,
    PI_KEY_ALT_ENTER,
    PI_KEY_NEWLINE,
    PI_KEY_BACKSPACE,
    PI_KEY_DELETE,
    PI_KEY_TAB,
    PI_KEY_SHIFT_TAB,
    PI_KEY_ESC,
    PI_KEY_UP,
    PI_KEY_DOWN,
    PI_KEY_LEFT,
    PI_KEY_RIGHT,
    PI_KEY_HOME,
    PI_KEY_END,
    PI_KEY_PGUP,
    PI_KEY_PGDN,
    PI_KEY_ALT_LEFT,
    PI_KEY_ALT_RIGHT,
    PI_KEY_ALT_CHAR,
    PI_KEY_CTRL_CHAR,
    PI_KEY_CTRL_A,
    PI_KEY_CTRL_C,
    PI_KEY_CTRL_D,
    PI_KEY_CTRL_E,
    PI_KEY_CTRL_J,
    PI_KEY_CTRL_K,
    PI_KEY_CTRL_L,
    PI_KEY_CTRL_O,
    PI_KEY_CTRL_P,
    PI_KEY_CTRL_S,
    PI_KEY_CTRL_T,
    PI_KEY_CTRL_U,
    PI_KEY_CTRL_W,
    PI_KEY_PASTE_START,
    PI_KEY_PASTE_END,
    PI_KEY_MOUSE_UP,
    PI_KEY_MOUSE_DOWN,
    PI_KEY_MOUSE_PRESS,
    PI_KEY_MOUSE_DRAG,
    PI_KEY_MOUSE_RELEASE
} PiKeyKind;

typedef enum PiAction {
    PI_ACT_NONE = 0,
    PI_ACT_MODEL_SELECTOR,
    PI_ACT_CYCLE_MODEL,
    PI_ACT_CYCLE_THINKING,
    PI_ACT_TOGGLE_TOOLS,
    PI_ACT_TOGGLE_THINKING,
    PI_ACT_SCROLL_UP,
    PI_ACT_SCROLL_DOWN,
    PI_ACT_OPEN_TREE,
    PI_ACT_FORK,
    PI_ACT_INTERRUPT,
    PI_ACT_CLEAR_OR_EXIT,
    PI_ACT_EXIT_EMPTY,
    PI_ACT_COUNT
} PiAction;

typedef struct PiKeySpec {
    int kind;
    unsigned char ch;
    char label[32];
} PiKeySpec;

typedef struct PiKeybindings {
    PiKeySpec specs[PI_ACT_COUNT];
} PiKeybindings;

void pi_keybindings_defaults(PiKeybindings *kb);
bool pi_keybindings_load(PiKeybindings *kb, const char *cwd);
bool pi_keybindings_load_file(PiKeybindings *kb, const char *path);
bool pi_keybindings_parse_spec(const char *spec, int *kind_out, unsigned char *ch_out);
PiAction pi_keybindings_match(const PiKeybindings *kb, int key_kind, unsigned char ch);
const char *pi_keybindings_label(const PiKeybindings *kb, PiAction act);

#endif /* PI_KEYBINDINGS_H */
