#include "led.h"
#include "driver/rmt_tx.h"

static rmt_channel_handle_t channel;
static rmt_encoder_handle_t encoder;

esp_err_t led_init(void)
{
    const rmt_tx_channel_config_t cfg = {
        .gpio_num = 21, .clk_src = RMT_CLK_SRC_DEFAULT, .resolution_hz = 10000000, // 0.1 us ticks
        .mem_block_symbols = 48, .trans_queue_depth = 1,
    };
    esp_err_t err = rmt_new_tx_channel(&cfg, &channel);
    if (err != ESP_OK) return err;
    const rmt_bytes_encoder_config_t bits = { // WS2812: 0 = 0.3/0.9 us, 1 = 0.9/0.3 us, MSB first
        .bit0 = {.level0 = 1, .duration0 = 3, .level1 = 0, .duration1 = 9},
        .bit1 = {.level0 = 1, .duration0 = 9, .level1 = 0, .duration1 = 3},
        .flags.msb_first = 1,
    };
    err = rmt_new_bytes_encoder(&bits, &encoder);
    if (err == ESP_OK) err = rmt_enable(channel);
    if (err == ESP_OK) led_set(0, 0, 0);
    return err;
}

void led_set(uint8_t r, uint8_t g, uint8_t b)
{
    if (!channel) return;
    static uint8_t grb[3]; // must stay valid until the transfer ends
    rmt_tx_wait_all_done(channel, 50);
    grb[0] = g, grb[1] = r, grb[2] = b;
    const rmt_transmit_config_t once = {.loop_count = 0};
    rmt_transmit(channel, encoder, grb, sizeof(grb), &once);
    rmt_tx_wait_all_done(channel, 50);
}
