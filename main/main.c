#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "gif_store.h"
#include "lcd_panel.h"
#include "gif_task.h"
#include "button_task.h"
#include "wifi_ap.h"
#include "web_server.h"

static const char *TAG = "main";

void app_main(void)
{
    ESP_LOGI(TAG, "boot, reset reason: %d", esp_reset_reason());

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    } else {
        ESP_ERROR_CHECK(err);
    }

    ESP_ERROR_CHECK(gif_store_init());

    esp_lcd_panel_handle_t panel;
    ESP_ERROR_CHECK(lcd_init(&panel));

    gif_task_start(panel);
    wifi_ap_start();
    gif_show_banner("AP OFF", 0xF800, 3000);
    web_server_start();
    button_task_start(panel);
}