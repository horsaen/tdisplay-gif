#pragma once

#include "esp_lcd_types.h"

#ifdef __cplusplus
extern "C" {
#endif

// Starts button task (core 0): S1 (GPIO35) sleeps, S2 (GPIO0) toggles AP / QR.
void button_task_start(esp_lcd_panel_handle_t panel);

#ifdef __cplusplus
}
#endif