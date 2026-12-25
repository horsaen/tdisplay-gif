#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "lcd_panel.h"
#include "gif_task.h"
#include "wifi_ap.h"
#include "button_task.h"

static const char *TAG = "button";

#define S1_GPIO    GPIO_NUM_35
#define S2_GPIO    GPIO_NUM_0
#define BTN_PRESSED 0

#define COLOR_GREEN 0x07E0
#define COLOR_RED   0xF800

static void button_task(void *arg)
{
    (void)arg;
    EventGroupHandle_t events = gif_event_group();

    gpio_config_t s1_io = {
        .pin_bit_mask = 1ULL << S1_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE, // board has its own pull-up
    };
    ESP_ERROR_CHECK(gpio_config(&s1_io));

    gpio_config_t s2_io = {
        .pin_bit_mask = 1ULL << S2_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&s2_io));

    // Boot guard (like the .ino's 3 s wait): if S1 is held at power-on, do not
    // sleep again until the user lets go.
    while (gpio_get_level(S1_GPIO) == BTN_PRESSED) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(20));

        if (gpio_get_level(S2_GPIO) == BTN_PRESSED) {
            vTaskDelay(pdMS_TO_TICKS(40));
            if (gpio_get_level(S2_GPIO) == BTN_PRESSED) {
                if (gif_is_qr_visible()) {
                    gif_set_qr_visible(false);
                    while (gpio_get_level(S2_GPIO) == BTN_PRESSED) {
                        vTaskDelay(pdMS_TO_TICKS(20));
                    }
                    continue;
                }
                int held_ms = 40;
                bool long_press = false;
                while (gpio_get_level(S2_GPIO) == BTN_PRESSED) {
                    vTaskDelay(pdMS_TO_TICKS(20));
                    held_ms += 20;
                    if (held_ms >= 700) {
                        long_press = true;
                        gif_set_qr_visible(true);
                        break;
                    }
                }
                if (long_press) {
                    while (gpio_get_level(S2_GPIO) == BTN_PRESSED) {
                        vTaskDelay(pdMS_TO_TICKS(20));
                    }
                } else {
                    bool on = wifi_ap_toggle();
                    if (on) {
                        gif_show_banner("AP ON", COLOR_GREEN, 3000);
                    } else {
                        gif_show_banner("AP OFF", COLOR_RED, 3000);
                    }
                }
            }
            continue;
        }

        if (gpio_get_level(S1_GPIO) != BTN_PRESSED)
            continue;

        // Short debounce so quick taps register reliably (matches .ino).
        vTaskDelay(pdMS_TO_TICKS(40));
        if (gpio_get_level(S1_GPIO) != BTN_PRESSED)
            continue;
        ESP_LOGI(TAG, "S1 pressed -> deep sleep");

        // Wait for release so the press does not immediately re-trigger after wake.
        while (gpio_get_level(S1_GPIO) == BTN_PRESSED) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }

        // Quiesce SPI before sleeping.
        xEventGroupSetBits(events, GIF_BIT_STOP);
        xEventGroupWaitBits(events, GIF_BIT_STOPPED, pdFALSE, pdTRUE, pdMS_TO_TICKS(2000));

        lcd_deep_sleep();
        lcd_backlight(false);
        ESP_ERROR_CHECK(esp_sleep_enable_ext1_wakeup_io(1ULL << S1_GPIO, ESP_EXT1_WAKEUP_ALL_LOW));
        // ESP32 has no ANY_LOW enum; with a single pin, ALL_LOW == ANY_LOW.
        vTaskDelay(pdMS_TO_TICKS(10));
        esp_deep_sleep_start();
    }
}

void button_task_start(esp_lcd_panel_handle_t panel)
{
    xTaskCreatePinnedToCore(button_task, "button", 3072, panel, 4, NULL, 0);
}
