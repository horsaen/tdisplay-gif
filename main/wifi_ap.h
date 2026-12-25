#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WIFI_AP_SSID "tdisplay-setup"

void wifi_ap_start(void);

bool wifi_ap_toggle(void);

bool wifi_ap_is_enabled(void);

#ifdef __cplusplus
}
#endif