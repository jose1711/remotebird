#include "keyboard.h"
#include "keycodes.h"
#include <stdbool.h>
#include "driver/i2c_master.h"
#include "esp_check.h"
#include "esp_timer.h"
#include "driver/gpio.h"

enum { CFG = 1, INT_STATUS = 2, EVENT_A = 4, MATRIX_ROWS = 0x1d,
       MATRIX_COLS = 0x1e, MATRIX_EXTRA = 0x1f };
static i2c_master_dev_handle_t keypad;
static bool shifted, fn;
static int mods; // KEY_CTRL | KEY_ALT | KEY_OPT
static int held_index = -1, held_code; // auto-repeat of the last pressed key
static int64_t next_repeat;
enum { REPEAT_DELAY_US = 400000, REPEAT_RATE_US = 60000 };

static esp_err_t read_event(uint8_t *event)
{
    const uint8_t reg = EVENT_A;
    return i2c_master_transmit_receive(keypad, &reg, 1, event, 1, 25);
}

esp_err_t keyboard_init(void)
{
    i2c_master_bus_handle_t bus;
    const i2c_master_bus_config_t cfg = {
        .i2c_port = I2C_NUM_0, .sda_io_num = 8, .scl_io_num = 9,
        .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&cfg, &bus), "keyboard", "I2C bus");
    const i2c_device_config_t dev = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = 0x34, .scl_speed_hz = 400000,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus, &dev, &keypad), "keyboard", "TCA8418");
    const uint8_t settings[][2] = {
        {MATRIX_ROWS, 0x7f}, {MATRIX_COLS, 0xff}, {MATRIX_EXTRA, 0}, {CFG, 1}, {INT_STATUS, 0x1f}
    };
    for (size_t i = 0; i < sizeof(settings) / sizeof(settings[0]); ++i) {
        ESP_RETURN_ON_ERROR(i2c_master_transmit(keypad, settings[i], 2, 25), "keyboard", "configure");
    }
    // G0 side button (active low): "back" in every screen.
    const gpio_config_t g0 = {.pin_bit_mask = 1ULL << 0, .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE};
    gpio_config(&g0);
    // Drain any events left by the launcher (FIFO holds ten events).
    for (int i = 0; i < 10; ++i) {
        uint8_t event;
        ESP_RETURN_ON_ERROR(read_event(&event), "keyboard", "read FIFO");
        if (!event) break;
    }
    return ESP_OK;
}

static int decode_event(uint8_t event)
{
    static const char normal[4][15] = {
        "`1234567890-=\b", "\tqwertyuiop[]\\", "\0\0asdfghjkl;'\n", "\0\0\0zxcvbnm,./ "
    };
    static const char upper[4][15] = {
        "~!@#$%^&*()_+\b", "\tQWERTYUIOP{}|", "\0\0ASDFGHJKL:\"\n", "\0\0\0ZXCVBNM<>? "
    };
    int index = (event & 0x7f) - 1;
    if (index < 0 || index / 10 >= 7 || index % 10 >= 8) return 0;
    int col = index % 10;
    int y = col % 4;
    int x = (index / 10) * 2 + col / 4;
    bool pressed = (event & 0x80) != 0;
    if (y == 2 && x == 0) {
        fn = pressed;
        return KEY_MODS | mods | (fn ? KEY_FN : 0);
    }
    if (y == 2 && x == 1) { shifted = pressed; return 0; }
    if (y == 3 && x <= 2) {
        int bit = x == 0 ? KEY_CTRL : x == 1 ? KEY_OPT : KEY_ALT;
        mods = pressed ? mods | bit : mods & ~bit;
        return KEY_MODS | mods | (fn ? KEY_FN : 0);
    }
    if (!pressed) {
        if (index == held_index) held_index = -1;
        return 0;
    }
    int ch = (unsigned char)normal[y][x];
    if (!ch) return 0;
    if (fn) {
        switch (ch) {
        case ';': ch = KEY_UP; break;
        case '.': ch = KEY_DOWN; break;
        case ',': ch = KEY_LEFT; break;
        case '/': ch = KEY_RIGHT; break;
        case '`': ch = KEY_ESC; break;
        case '\b': ch = KEY_DELETE; break;
        case '0': ch = KEY_F1 + 9; break;
        case '-': ch = KEY_F1 + 10; break;
        case '=': ch = KEY_F12; break;
        default:
            if (ch >= '1' && ch <= '9') ch = KEY_F1 + (ch - '1');
            else ch |= KEY_FN;
        }
    } else if (shifted && !(mods & (KEY_CTRL | KEY_OPT))) {
        ch = (unsigned char)upper[y][x];
    } else if (shifted) {
        ch |= KEY_SHIFT; // Ctrl+Shift+T, Win+Shift+S: the letter stays, Shift goes along
    }
    held_index = index;
    // Shift has no character of its own for these keys: pass it on as a modifier.
    if (shifted && (ch >= 0x100 || ch == '\t' || ch == '\n' || ch == '\b' || ch == KEY_ESC)) ch |= KEY_SHIFT;
    held_code = ch | mods;
    next_repeat = esp_timer_get_time() + REPEAT_DELAY_US;
    return held_code;
}

bool keyboard_cancel_pressed(void)
{
    int key = keyboard_read_char();
    int code = key & KEY_CODE_MASK;
    return code == KEY_ESC || code == KEY_BACK || ((key & KEY_FN) && code == 'q');
}

int keyboard_mods(void)
{
    return mods | (fn ? KEY_FN : 0) | (shifted ? KEY_SHIFT : 0);
}

// Reports one KEY_BACK per press of G0 (debounced).
static int back_button(void)
{
    static bool down;
    static int64_t changed;
    bool now_down = gpio_get_level(GPIO_NUM_0) == 0;
    int64_t now = esp_timer_get_time();
    if (now_down == down || now - changed < 30000) return 0;
    down = now_down, changed = now;
    return down ? KEY_BACK : 0;
}

int keyboard_read_char(void)
{
    int back = back_button();
    if (back) return back;
    uint8_t event = 0;
    if (read_event(&event) != ESP_OK) return 0;
    if (event) return decode_event(event);
    int64_t now = esp_timer_get_time();
    if (held_index < 0 || now < next_repeat) return 0;
    next_repeat = now + REPEAT_RATE_US;
    return held_code | KEY_REPEAT;
}
