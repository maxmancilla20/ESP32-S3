idf_component_register(SRCS "main.c"
                    INCLUDE_DIRS "."
                    REQUIRES board_config dht esp_adc esp_driver_gpio
                             esp_driver_ledc esp_event esp_netif esp_wifi
                             mqtt mosquitto nvs_flash st7735_display)
