idf_component_register(SRCS "wifi_manager.c" "oled_config.c" "mic_oled.c" "web_server.c"
                    INCLUDE_DIRS "."
                    REQUIRES driver esp_driver_i2s esp_driver_i2c usb_device_uac u8g2
                             esp_wifi esp_netif esp_http_server esp_hw_support nvs_flash json mdns)
