#include <string.h>
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "wifi_ap.h"

static const char *TAG = "wifi_ap";
static bool s_ap_enabled = false;

void wifi_ap_start(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    wifi_config_t wifi_config = {
        .ap = {
            .ssid = WIFI_AP_SSID,
            .ssid_len = strlen(WIFI_AP_SSID),
            .channel = 1,
            .authmode = WIFI_AUTH_OPEN, // open AP: join via QR code
            .ssid_hidden = 1,
            .max_connection = 4,
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_config));
    s_ap_enabled = false;

    ESP_LOGI(TAG, "AP \"%s\" configured (default OFF)", WIFI_AP_SSID);
}

bool wifi_ap_toggle(void)
{
    if (s_ap_enabled) {
        ESP_LOGI(TAG, "AP -> OFF");
        esp_err_t err = esp_wifi_stop();
        if (err == ESP_OK)
            s_ap_enabled = false;
        else
            ESP_LOGE(TAG, "esp_wifi_stop failed: %d", (int)err);
    } else {
        ESP_LOGI(TAG, "AP -> ON");
        esp_err_t err = esp_wifi_start();
        if (err == ESP_OK) {
            esp_wifi_set_ps(WIFI_PS_NONE);
            s_ap_enabled = true;
        } else {
            ESP_LOGE(TAG, "esp_wifi_start failed: %d", (int)err);
        }
    }
    return s_ap_enabled;
}

bool wifi_ap_is_enabled(void)
{
    return s_ap_enabled;
}