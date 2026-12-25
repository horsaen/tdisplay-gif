#include "freertos/FreeRTOS.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_st7789.h"
#include "esp_lcd_io_spi.h"
#include "font5x7.h"
#include "lcd_panel.h"

static const char *TAG = "lcd";

// T-Display wiring, per TFT_eSPI's Setup25_TTGO_T_Display.h.
#define PIN_MOSI 19
#define PIN_SCK  18
#define PIN_CS   5
#define PIN_DC   16
#define PIN_RST  23
#define PIN_BL   4

#define LCD_CMD_NORON   0x13
#define LCD_CMD_DISPOFF 0x28
#define LCD_CMD_SLPIN   0x10
#define LCD_CMD_RAMWR   0x2C
#define ST7789_PORCTRL  0xB2
#define ST7789_GCTRL    0xB7
#define ST7789_VCOMS    0xBB
#define ST7789_LCMCTRL  0xC0
#define ST7789_VDVVRHEN 0xC2
#define ST7789_VRHS     0xC3
#define ST7789_VDVS     0xC4
#define ST7789_FRCTRL2  0xC6
#define ST7789_PWCTRL1  0xD0

static esp_lcd_panel_io_handle_t s_io; // kept for the DISPOFF/SLPIN sleep sequence

// The panel takes 16-bit pixels MSB-first on the wire; esp_lcd sends buffer
// bytes in memory order, so every color must be byte-swapped before drawing.
static inline uint16_t wire(uint16_t rgb565)
{
    return __builtin_bswap16(rgb565);
}

esp_err_t lcd_init(esp_lcd_panel_handle_t *panel_out)
{
    spi_bus_config_t bus = {
        .mosi_io_num = PIN_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = PIN_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_W * LCD_H * 2, // full frame in one SPI transfer
    };
    // T-Display wires SCK=18 and CS=5 to VSPI (SPI3_HOST) IOMUX pins.
    ESP_RETURN_ON_ERROR(spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO), TAG, "spi bus");

    esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num = PIN_CS,
        .dc_gpio_num = PIN_DC,
        .spi_mode = 0,
        .pclk_hz = 26 * 1000 * 1000, // within ESP32 GPIO-matrix limit (MOSI=19 is not VSPI native 23)
        .trans_queue_depth = 10,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI3_HOST, &io_cfg, &s_io),
                        TAG, "panel io");

    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = PIN_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR,
        .bits_per_pixel = 16,
    };
    esp_lcd_panel_handle_t panel;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_st7789(s_io, &panel_cfg, &panel), TAG, "st7789");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(panel), TAG, "reset");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(panel), TAG, "init");

    // Panel power/porch/timing registers from TFT_eSPI's ST7789_Init.h
    // (esp_lcd_new_panel_st7789 only sends SLPOUT, MADCTL, COLMOD, RAMCTRL).
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(s_io, ST7789_PORCTRL, (uint8_t[]){0x0C, 0x0C, 0x00, 0x33, 0x33}, 5), TAG, "porctrl");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(s_io, ST7789_GCTRL, (uint8_t[]){0x35}, 1), TAG, "gctrl");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(s_io, ST7789_VCOMS, (uint8_t[]){0x28}, 1), TAG, "vcoms");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(s_io, ST7789_LCMCTRL, (uint8_t[]){0x0C}, 1), TAG, "lcmctrl");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(s_io, ST7789_VDVVRHEN, (uint8_t[]){0x01, 0xFF}, 2), TAG, "vdvvrhen");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(s_io, ST7789_VRHS, (uint8_t[]){0x10}, 1), TAG, "vrhs");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(s_io, ST7789_VDVS, (uint8_t[]){0x20}, 1), TAG, "vdvs");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(s_io, ST7789_FRCTRL2, (uint8_t[]){0x0F}, 1), TAG, "frctrl2");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(s_io, ST7789_PWCTRL1, (uint8_t[]){0xA4, 0xA1}, 2), TAG, "pwctrl1");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(s_io, LCD_CMD_NORON, NULL, 0), TAG, "noron");

    // The vendor init wakes the panel (SLPOUT) but never turns the display on;
    // TFT_eSPI's ST7789_Init.h ends with DISPON, and without it the glass stays dark.
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(panel, true), TAG, "disp on");

    // Rotation-1 recipe matching TFT_eSPI Setup25 + setRotation(1) on the
    // 135x240 glass: swap axes, mirror X, apply the 40/53 column/row offset,
    // and invert (ST7789_Init.h sends INVON unconditionally).
    ESP_RETURN_ON_ERROR(esp_lcd_panel_swap_xy(panel, true), TAG, "swap_xy");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_mirror(panel, true, false), TAG, "mirror");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_set_gap(panel, 40, 53), TAG, "gap");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_invert_color(panel, true), TAG, "invert");

    gpio_config_t bl = { .pin_bit_mask = 1ULL << PIN_BL, .mode = GPIO_MODE_OUTPUT };
    ESP_RETURN_ON_ERROR(gpio_config(&bl), TAG, "backlight gpio");
    gpio_set_level(PIN_BL, 1);

    *panel_out = panel;
    return ESP_OK;
}

// tx_color hands the pixel buffer to DMA and returns immediately, so a shared
// row buffer may be overwritten while the previous row is still on the wire.
// Any command transaction first drains the in-flight queue (blocking), so this
// no-op RAMWR is the esp_lcd equivalent of TFT_eSPI's dmaWait(): call it before
// refilling a buffer a previous draw_bitmap is still reading.
void lcd_sync(void)
{
    esp_lcd_panel_io_tx_param(s_io, LCD_CMD_RAMWR, NULL, 0);
}

void lcd_fill(esp_lcd_panel_handle_t panel, uint16_t rgb565)
{
    static uint16_t row[LCD_W];
    for (int i = 0; i < LCD_W; i++)
        row[i] = wire(rgb565);
    for (int y = 0; y < LCD_H; y++)
        esp_lcd_panel_draw_bitmap(panel, 0, y, LCD_W, y + 1, row);
}

void lcd_draw_text(esp_lcd_panel_handle_t panel, int x, int y, uint16_t rgb565, const char *s)
{
    static uint16_t cell[5 * 7]; // row-major, unlit pixels stay black
    uint16_t fg = wire(rgb565);
    for (; *s; s++, x += 6) {
        unsigned c = (unsigned char)*s;
        if (c < 32 || c > 126)
            continue;
        lcd_sync(); // cell[] is reused per glyph while its DMA may still run
        for (int row = 0; row < 7; row++)
            for (int col = 0; col < 5; col++)
                cell[row * 5 + col] = (font5x7[c - 32][col] >> row & 1) ? fg : 0;
        esp_lcd_panel_draw_bitmap(panel, x, y, x + 5, y + 7, cell);
    }
}

void lcd_backlight(bool on)
{
    gpio_set_level(PIN_BL, on ? 1 : 0);
}

void lcd_deep_sleep(void)
{
    esp_lcd_panel_io_tx_param(s_io, LCD_CMD_DISPOFF, NULL, 0);
    esp_lcd_panel_io_tx_param(s_io, LCD_CMD_SLPIN, NULL, 0);
}