idf_component_register(SRCS "main.c"
                    INCLUDE_DIRS "."
                    REQUIRES board_config dht esp_adc esp_driver_gpio
                             esp_driver_ledc mqtt_server st7735_display)
