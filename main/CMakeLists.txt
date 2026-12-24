idf_component_register(SRCS "mic_oled.c" 
                    INCLUDE_DIRS "."
                    REQUIRES driver esp_driver_i2s esp_driver_i2c usb_device_uac u8g2)