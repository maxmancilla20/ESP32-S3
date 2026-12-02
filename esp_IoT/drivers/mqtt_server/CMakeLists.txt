idf_component_register(
    SRCS "src/mqtt_server.c"
    INCLUDE_DIRS "inc"
    PRIV_REQUIRES esp_event esp_netif esp_wifi lwip mqtt mosquitto nvs_flash
)
