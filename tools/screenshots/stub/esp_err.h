#pragma once
#include <stdint.h>
#include <stdbool.h>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_RETURN_ON_ERROR(x, tag, msg) do { esp_err_t e_ = (x); if (e_) return e_; } while (0)
typedef void *esp_lcd_panel_handle_t, *esp_lcd_panel_io_handle_t;
typedef struct { int mosi_io_num, miso_io_num, sclk_io_num, quadwp_io_num, quadhd_io_num, max_transfer_sz; } spi_bus_config_t;
typedef struct { int cs_gpio_num, dc_gpio_num, pclk_hz, trans_queue_depth, lcd_cmd_bits, lcd_param_bits; } esp_lcd_panel_io_spi_config_t;
typedef struct { int reset_gpio_num, bits_per_pixel; } esp_lcd_panel_dev_config_t;
enum { SPI3_HOST = 2, SPI_DMA_CH_AUTO = 3, GPIO_NUM_38 = 38, GPIO_MODE_OUTPUT = 1 };
esp_err_t esp_lcd_panel_draw_bitmap(esp_lcd_panel_handle_t p, int x0, int y0, int x1, int y1, const void *px);
static inline esp_err_t esp_lcd_panel_io_tx_param(esp_lcd_panel_io_handle_t io, int c, const void *p, int n) { return 0; }
static inline esp_err_t spi_bus_initialize(int h, const spi_bus_config_t *b, int d) { return 0; }
static inline esp_err_t esp_lcd_new_panel_io_spi(int h, const esp_lcd_panel_io_spi_config_t *c, esp_lcd_panel_io_handle_t *io) { *io = (void *)1; return 0; }
static inline esp_err_t esp_lcd_new_panel_st7789(esp_lcd_panel_io_handle_t io, const esp_lcd_panel_dev_config_t *d, esp_lcd_panel_handle_t *p) { *p = (void *)1; return 0; }
static inline esp_err_t esp_lcd_panel_reset(esp_lcd_panel_handle_t p) { return 0; }
static inline esp_err_t esp_lcd_panel_init(esp_lcd_panel_handle_t p) { return 0; }
static inline esp_err_t esp_lcd_panel_swap_xy(esp_lcd_panel_handle_t p, bool b) { return 0; }
static inline esp_err_t esp_lcd_panel_mirror(esp_lcd_panel_handle_t p, bool a, bool b) { return 0; }
static inline esp_err_t esp_lcd_panel_set_gap(esp_lcd_panel_handle_t p, int a, int b) { return 0; }
static inline esp_err_t esp_lcd_panel_invert_color(esp_lcd_panel_handle_t p, bool b) { return 0; }
static inline esp_err_t esp_lcd_panel_disp_on_off(esp_lcd_panel_handle_t p, bool b) { return 0; }
static inline esp_err_t gpio_set_direction(int g, int m) { return 0; }
static inline esp_err_t gpio_set_level(int g, int l) { return 0; }
