#include "keymenu.h"
#include "keyboard.h"
#include "keycodes.h"
#include "status_display.h"
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

typedef struct {
    const char *label;
    int key;
} item_t;

static const item_t keys_tab[] = {
    {"Home", KEY_HOME},
    {"End", KEY_END},
    {"Page Up", KEY_PGUP},
    {"Page Down", KEY_PGDN},
    {"Insert", KEY_INSERT},
    {"Print Screen", KEY_PRINT},
    {"Pause / Break", KEY_PAUSE},
    {"Caps Lock", KEY_CAPS},
    {"Num Lock", KEY_NUMLOCK},
    {"Scroll Lock", KEY_SCROLL},
    {"Menu (context)", KEY_MENU},
    {"Shift+Tab", '\t' | KEY_SHIFT},
    {"Ctrl+Alt+Del", KEY_DELETE | KEY_CTRL | KEY_ALT},
    {"Ctrl+Shift+Esc", KEY_ESC | KEY_CTRL | KEY_SHIFT},
    {"Alt+F4", (KEY_F1 + 3) | KEY_ALT},
};

static const item_t windows_tab[] = {
    {"Win+Shift+S  snip screen", 's' | KEY_OPT | KEY_SHIFT},
    {"Win+L        lock", 'l' | KEY_OPT},
    {"Win+D        desktop", 'd' | KEY_OPT},
    {"Win+E        explorer", 'e' | KEY_OPT},
    {"Win+R        run", 'r' | KEY_OPT},
    {"Win+I        settings", 'i' | KEY_OPT},
    {"Win+X        power menu", 'x' | KEY_OPT},
    {"Win+V        clipboard", 'v' | KEY_OPT},
    {"Win+.        emoji", '.' | KEY_OPT},
    {"Win+Tab      task view", '\t' | KEY_OPT},
    {"Win+PrtScr   screenshot", KEY_PRINT | KEY_OPT},
    {"Win+Up       maximize", KEY_UP | KEY_OPT},
    {"Win+Down     minimize", KEY_DOWN | KEY_OPT},
    {"Win+Left     snap left", KEY_LEFT | KEY_OPT},
    {"Win+Right    snap right", KEY_RIGHT | KEY_OPT},
};

static const struct {
    const char *name;
    const item_t *items;
    int count; // at most 15: rows 1..15
} tabs[] = {
    {"KEYS", keys_tab, sizeof(keys_tab) / sizeof(keys_tab[0])},
    {"WINDOWS", windows_tab, sizeof(windows_tab) / sizeof(windows_tab[0])},
};
enum { TABS = sizeof(tabs) / sizeof(tabs[0]) };

enum { MENU_MODS = KEY_CTRL | KEY_ALT | KEY_SHIFT | KEY_OPT };

// "Ctrl+Shift+" for the modifiers held now that the item does not contain already.
static void mod_prefix(int held, int item, char *out, size_t size)
{
    static const struct { int bit; const char *name; } names[] = {
        {KEY_CTRL, "Ctrl+"}, {KEY_ALT, "Alt+"}, {KEY_SHIFT, "Shift+"}, {KEY_OPT, "Win+"},
    };
    out[0] = 0;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
        if ((held & names[i].bit) && !(item & names[i].bit)) strlcat(out, names[i].name, size);
}

int keymenu_pick(void)
{
    static int tab, sel[TABS]; // remembered: Fn+K, Enter repeats the last key
    bool redraw = true;
    int held = keyboard_mods() & MENU_MODS;
    for (;;) {
        int count = tabs[tab].count;
        int now = keyboard_mods() & MENU_MODS; // held Shift/Ctrl/Alt/Win change the items
        if (now != held) held = now, redraw = true;
        if (redraw) {
            char line[48] = "";
            for (int t = 0; t < TABS; ++t) {
                char part[16];
                snprintf(part, sizeof(part), t == tab ? "[%s] " : " %s  ", tabs[t].name);
                strlcat(line, part, sizeof(line));
            }
            strlcat(line, " Tab  Esc", sizeof(line));
            display_text_line(0, line, true);
            for (int i = 0; i < 15; ++i) {
                char item[44] = "";
                if (i < count) {
                    char prefix[24];
                    mod_prefix(held, tabs[tab].items[i].key, prefix, sizeof(prefix));
                    snprintf(item, sizeof(item), "  %s%s", prefix, tabs[tab].items[i].label);
                }
                display_text_line(1 + i, item, i == sel[tab]);
            }
            display_term_clear_bottom(TERM_ROWS * 8);
            redraw = false;
        }
        int key = keyboard_read_char();
        int code = key & KEY_CODE_MASK;
        if (code == ';' || code == ':' || code == KEY_UP) { // also with Shift held
            sel[tab] = (sel[tab] + count - 1) % count;
            redraw = true;
        } else if (code == '.' || code == '>' || code == KEY_DOWN) {
            sel[tab] = (sel[tab] + 1) % count;
            redraw = true;
        } else if (key & KEY_REPEAT) {
            // only navigation repeats
        } else if (code == '\t' && !(key & (KEY_CTRL | KEY_ALT | KEY_OPT))) {
            tab = (tab + (key & KEY_SHIFT ? TABS - 1 : 1)) % TABS;
            redraw = true;
        } else if (code == '\n') {
            return tabs[tab].items[sel[tab]].key | (keyboard_mods() & MENU_MODS);
        } else if (code == KEY_ESC || code == KEY_BACK || code == '`' || ((key & KEY_FN) && (code == 'k' || code == 'q'))) {
            return 0;
        }
        vTaskDelay(pdMS_TO_TICKS(30));
    }
}
