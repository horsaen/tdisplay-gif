#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "esp_lcd_types.h"

#ifdef __cplusplus
extern "C" {
#endif

// Event-group bits shared by the GIF render task, the upload handler and
// the button task.
#define GIF_BIT_RELOAD  (1 << 0)  // a new GIF is on raw flash -> (re)open and play
#define GIF_BIT_STOP    (1 << 1)  // deep sleep requested -> quiesce the SPI bus
#define GIF_BIT_STOPPED (1 << 2)  // render task acknowledged the stop
#define GIF_BIT_UPLOAD  (1 << 3)  // upload started -> wake idle wait to draw overlay
#define GIF_BIT_BANNER  (1 << 4)  // transient banner requested -> wake idle wait
#define GIF_BIT_QR      (1 << 5)  // QR screen toggled -> wake idle wait

EventGroupHandle_t gif_event_group(void);

// Report HTTP upload progress so the render task draws an overlay on the LCD
// without another task touching the SPI bus. Call with active=false when done.
void gif_set_upload_progress(bool active, uint32_t done, uint32_t total);

// Show a centered status banner (e.g. "AP ON" / "AP OFF") overlaid on the LCD
// for duration_ms milliseconds, drawn safely by the render task.
void gif_show_banner(const char *text, uint16_t rgb565, uint32_t duration_ms);

// Show/hide the static WiFi join QR code screen (drawn safely by gif_task).
void gif_set_qr_visible(bool visible);
bool gif_is_qr_visible(void);

// Start the GIF render task (core 1, priority 5). With no GIF stored in the
// raw "gifdata" partition it shows a setup message screen and burns no CPU.
void gif_task_start(esp_lcd_panel_handle_t panel);

#ifdef __cplusplus
}
#endif