#pragma once

#include <stdbool.h>
#include "esp_lcd_types.h"
#include "esp_lcd_panel_ops.h"

#ifdef __cplusplus
extern "C" {
#endif

// Logical landscape size of the T-Display glass after rotation 1 + offsets.
#define LCD_W 240
#define LCD_H 135

// Bring up SPI3 + ST7789 (BGR, inverted, MX|MV, 40/53 offset) and backlight.
esp_err_t lcd_init(esp_lcd_panel_handle_t *panel_out);

// Natural RGB565 input; byte order for the panel is handled internally.
void lcd_fill(esp_lcd_panel_handle_t panel, uint16_t rgb565);

// 5x7 ASCII font (6 px advance), drawn opaque on a black background.
void lcd_draw_text(esp_lcd_panel_handle_t panel, int x, int y, uint16_t rgb565, const char *s);

// Drain queued DMA transfers before refilling a shared pixel buffer.
void lcd_sync(void);

void lcd_backlight(bool on);

// Call after the GIF task has stopped touching the SPI bus.
void lcd_deep_sleep(void);

#ifdef __cplusplus
}
#endif