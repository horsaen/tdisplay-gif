idf_component_register(SRCS "main.c" "lcd_panel.c" "gif_store.c" "gif_task.cpp" "button_task.c" "wifi_ap.c" "web_server.c"
                       INCLUDE_DIRS "."
                       REQUIRES animatedgif esp_lcd esp_driver_spi esp_driver_gpio esp_wifi esp_netif esp_event esp_http_server esp_partition nvs_flash esp_hw_support)
