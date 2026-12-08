#pragma once
#include <stdint.h>
#include "esp_err.h"

// The Cardputer ADV's RGB LED (WS2812 on GPIO21).
esp_err_t led_init(void);
void led_set(uint8_t r, uint8_t g, uint8_t b);
