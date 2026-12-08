#pragma once

// Key codes returned by keyboard_read_char(): ASCII or KEY_* below,
// optionally OR-ed with modifier flags.
enum {
    KEY_ESC = 0x1b,
    KEY_UP = 0x100,
    KEY_DOWN,
    KEY_LEFT,
    KEY_RIGHT,
    KEY_DELETE,
    KEY_MODS, // a modifier (Ctrl, Alt, Opt, Fn) changed; flags carry the new state
    KEY_F1,   // Fn+1 ... Fn+0, Fn+-, Fn+= give F1 ... F12
    KEY_F12 = KEY_F1 + 11,
    KEY_HOME, // the keys below come from the Fn+K key menu
    KEY_END,
    KEY_PGUP,
    KEY_PGDN,
    KEY_INSERT,
    KEY_PRINT,
    KEY_PAUSE,
    KEY_CAPS,
    KEY_NUMLOCK,
    KEY_SCROLL,
    KEY_MENU,
    KEY_BACK, // the G0 side button: leave the client or screen, cancel an input
    KEY_CODE_MASK = 0xfff,
    KEY_CTRL = 0x1000,
    KEY_ALT = 0x2000,
    KEY_OPT = 0x4000,    // the Opt key: Win/Super on the server
    KEY_REPEAT = 0x8000, // generated while a key is held down
    KEY_FN = 0x10000,    // Fn + a letter: viewer commands
    KEY_SHIFT = 0x20000, // Shift with a key that has no shifted character (Tab, arrows, F-keys, ...)
};
