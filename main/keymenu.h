#pragma once

// Fn+K: modal list of keys the Cardputer keyboard lacks (Home, End, PgUp, ...).
// Returns the chosen key code (keycodes.h), or 0 when cancelled. The caller redraws.
int keymenu_pick(void);
