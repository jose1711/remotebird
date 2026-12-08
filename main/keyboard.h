#pragma once

#include "esp_err.h"

esp_err_t keyboard_init(void);
int keyboard_read_char(void);
// Modifiers held right now (KEY_CTRL, KEY_ALT, KEY_OPT, KEY_FN, KEY_SHIFT).
int keyboard_mods(void);
