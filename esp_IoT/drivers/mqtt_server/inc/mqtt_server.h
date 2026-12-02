#ifndef MQTT_SERVER_H
#define MQTT_SERVER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

/* Snapshot published as JSON on the telemetry topic. */
typedef struct {
    bool dht_valid;
    float temperature_c;
    float humidity;
    bool soil_valid;
    int soil_percent;
    bool light_valid;
    int light_lux;
    bool light_over_range;
    uint8_t light_percent;
    bool light_enough;
    bool water_low;
    bool fan_on;
    bool pump_on;
    bool pump_locked;
    bool pump_lockout;
} mqtt_server_telemetry_t;

/* Called from the publish task; must fill *out with the current state. */
typedef void (*mqtt_server_telemetry_cb_t)(mqtt_server_telemetry_t *out);

/* The strings must stay valid while the server runs (e.g. CONFIG_ literals). */
typedef struct {
    const char *wifi_ssid;          /* 2.4 GHz network */
    const char *wifi_password;
    int8_t wifi_max_tx_power;       /* 0.25 dBm units (8..84); 0 = driver default */
    const char *username;           /* Required by the broker for every client */
    const char *password;
    uint16_t port;                  /* Broker TCP port, usually 1883 */
    const char *telemetry_topic;
    uint32_t publish_period_ms;
    const char *sntp_server;        /* NULL disables SNTP */
    mqtt_server_telemetry_cb_t get_telemetry;
} mqtt_server_config_t;

/*
 * Validates the configuration and starts a background task that connects to
 * Wi-Fi, starts SNTP, runs the local Mosquitto broker on 0.0.0.0:port and
 * publishes retained telemetry through a local MQTT 3.1.1 client. Returns without
 * waiting for Wi-Fi. Must be called only once.
 */
esp_err_t mqtt_server_start(const mqtt_server_config_t *config);

/*
 * Returns true while the station has an IP address and copies it to ip
 * (dotted quad, at least 16 bytes); otherwise returns false and ip = "".
 */
bool mqtt_server_get_wifi_ip(char *ip, size_t ip_size);

#endif
