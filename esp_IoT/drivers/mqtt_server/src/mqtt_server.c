#include "mqtt_server.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_ip_addr.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mosq_broker.h"
#include "mqtt_client.h"
#include "nvs_flash.h"

#define NETWORK_TASK_STACK_BYTES 6144
#define BROKER_TASK_STACK_BYTES 8192
#define PUBLISH_TASK_STACK_BYTES 4096
#define NETWORK_TASK_PRIORITY 5
/* Below the application control tasks (5) so MQTT traffic never delays them. */
#define BROKER_TASK_PRIORITY 4
#define PUBLISH_TASK_PRIORITY 4
#define BROKER_RETRY_DELAY_MS 5000
#define BROKER_WAIT_POLL_MS 250
#define BROKER_WAIT_TIMEOUT_MS 15000
#define CLIENT_RECONNECT_MS 1000
#define PAYLOAD_SIZE 512
#define LOCAL_CLIENT_ID "greenhouse-telemetry"

#define WIFI_CONNECTED_BIT BIT0
#define MQTT_CONNECTED_BIT BIT1

static const char *TAG = "mqtt_server";

static mqtt_server_config_t server_config;
static EventGroupHandle_t network_events;
static SemaphoreHandle_t state_mutex;
static esp_mqtt_client_handle_t mqtt_client;
static bool wifi_connected;
static char wifi_ip[16];

static void wifi_state_update(bool connected, const esp_ip4_addr_t *ip)
{
    if (connected) {
        xEventGroupSetBits(network_events, WIFI_CONNECTED_BIT);
    } else {
        xEventGroupClearBits(network_events, WIFI_CONNECTED_BIT);
    }

    xSemaphoreTake(state_mutex, portMAX_DELAY);
    wifi_connected = connected && ip != NULL;
    if (wifi_connected) {
        snprintf(wifi_ip, sizeof(wifi_ip), IPSTR, IP2STR(ip));
    } else {
        wifi_ip[0] = '\0';
    }
    xSemaphoreGive(state_mutex);
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)arg;

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Wi-Fi connect request failed: %s",
                     esp_err_to_name(err));
        }
    } else if (event_base == WIFI_EVENT
               && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *event = event_data;
        ESP_LOGW(TAG, "Wi-Fi disconnected (reason %d); reconnecting",
                 event->reason);
        wifi_state_update(false, NULL);
        esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Wi-Fi reconnect request failed: %s",
                     esp_err_to_name(err));
        }
    } else if (event_base == IP_EVENT
               && event_id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = event_data;
        ESP_LOGI(TAG, "Wi-Fi connected, broker host IP: " IPSTR,
                 IP2STR(&event->ip_info.ip));
        wifi_state_update(true, &event->ip_info.ip);
    }
}

static esp_err_t nvs_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES
        || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS partition needs erasing (%s)", esp_err_to_name(err));
        ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "NVS erase failed");
        err = nvs_flash_init();
    }
    return err;
}

static esp_err_t wifi_start_and_wait(void)
{
    ESP_RETURN_ON_ERROR(nvs_init(), TAG, "NVS init failed");
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "Network interface init failed");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG,
                        "Default event loop init failed");
    ESP_RETURN_ON_FALSE(esp_netif_create_default_wifi_sta() != NULL,
                        ESP_ERR_NO_MEM, TAG,
                        "Wi-Fi station interface creation failed");

    const wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init_config), TAG, "Wi-Fi init failed");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(
                            WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler,
                            NULL),
                        TAG, "Wi-Fi event registration failed");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(
                            IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler,
                            NULL),
                        TAG, "IP event registration failed");

    /* Lengths were validated in mqtt_server_start(). */
    wifi_config_t wifi_config = {0};
    memcpy(wifi_config.sta.ssid, server_config.wifi_ssid,
           strlen(server_config.wifi_ssid));
    memcpy(wifi_config.sta.password, server_config.wifi_password,
           strlen(server_config.wifi_password));
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG,
                        "Wi-Fi station mode setup failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &wifi_config), TAG,
                        "Wi-Fi credentials setup failed");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "Wi-Fi start failed");
    if (server_config.wifi_max_tx_power != 0) {
        /* ESP32-C3 SuperMini boards lose association (reason 2/205) at full
         * TX power; a lower limit keeps the RF stage stable. */
        esp_err_t err = esp_wifi_set_max_tx_power(server_config.wifi_max_tx_power);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Wi-Fi TX power %d (x0.25 dBm) rejected: %s",
                     server_config.wifi_max_tx_power, esp_err_to_name(err));
        }
    }
    /* The ESP is a broker: modem sleep would delay incoming client packets. */
    ESP_RETURN_ON_ERROR(esp_wifi_set_ps(WIFI_PS_NONE), TAG,
                        "Wi-Fi power save setup failed");

    xEventGroupWaitBits(network_events, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE,
                        portMAX_DELAY);
    return ESP_OK;
}

static void sntp_start(void)
{
    if (server_config.sntp_server == NULL) {
        return;
    }

    esp_sntp_config_t config =
        ESP_NETIF_SNTP_DEFAULT_CONFIG(server_config.sntp_server);
    esp_err_t err = esp_netif_sntp_init(&config);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SNTP start failed: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "SNTP started (%s)", server_config.sntp_server);
    }
}

static int broker_authenticate(const char *client_id, const char *username,
                               const char *password, int password_len)
{
    const size_t expected_password_len = strlen(server_config.password);
    if (username == NULL || password == NULL || password_len < 0
        || strcmp(username, server_config.username) != 0
        || (size_t)password_len != expected_password_len
        || memcmp(password, server_config.password,
                  expected_password_len) != 0) {
        ESP_LOGW(TAG, "Rejected MQTT client '%s' (user '%s'): bad credentials",
                 client_id ? client_id : "", username ? username : "");
        return 1;
    }
    ESP_LOGI(TAG, "MQTT client '%s' connected", client_id ? client_id : "");
    return 0;
}

static void broker_task(void *arg)
{
    (void)arg;

    struct mosq_broker_config config = {
        .host = "0.0.0.0",
        .port = server_config.port,
        .tls_cfg = NULL,
        .handle_message_cb = NULL,
        .handle_connect_cb = broker_authenticate,
    };

    for (;;) {
        int result = mosq_broker_run(&config);
        ESP_LOGE(TAG, "MQTT broker stopped with code %d; retrying", result);
        vTaskDelay(pdMS_TO_TICKS(BROKER_RETRY_DELAY_MS));
    }
}

/* mosq_broker_run() has no "listening" notification, so probe the local port;
 * otherwise the client's first connect races the broker startup. */
static bool broker_wait_listening(void)
{
    const struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_port = htons(server_config.port),
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };

    for (uint32_t waited_ms = 0; waited_ms < BROKER_WAIT_TIMEOUT_MS;
         waited_ms += BROKER_WAIT_POLL_MS) {
        int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sock >= 0) {
            int result = connect(sock, (const struct sockaddr *)&address,
                                 sizeof(address));
            close(sock);
            if (result == 0) {
                return true;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(BROKER_WAIT_POLL_MS));
    }
    return false;
}

static void client_event_handler(void *handler_args, esp_event_base_t base,
                                 int32_t event_id, void *event_data)
{
    (void)handler_args;
    (void)base;
    (void)event_data;

    if (event_id == MQTT_EVENT_CONNECTED) {
        ESP_LOGI(TAG, "Telemetry client connected to local broker");
        xEventGroupSetBits(network_events, MQTT_CONNECTED_BIT);
    } else if (event_id == MQTT_EVENT_DISCONNECTED) {
        xEventGroupClearBits(network_events, MQTT_CONNECTED_BIT);
        ESP_LOGW(TAG, "Telemetry client disconnected from local broker");
    } else if (event_id == MQTT_EVENT_ERROR) {
        /* Not every error disconnects; DISCONNECTED follows when it does. */
        ESP_LOGW(TAG, "Telemetry client error");
    }
}

static esp_err_t client_start(void)
{
    const esp_mqtt_client_config_t config = {
        .broker.address.hostname = "127.0.0.1",
        .broker.address.transport = MQTT_TRANSPORT_OVER_TCP,
        .broker.address.port = server_config.port,
        .credentials.client_id = LOCAL_CLIENT_ID,
        .credentials.username = server_config.username,
        .credentials.authentication.password = server_config.password,
        /* MQTT 5 would need CONFIG_MQTT_PROTOCOL_5; no v5 feature is used. */
        .session.protocol_ver = MQTT_PROTOCOL_V_3_1_1,
        .network.reconnect_timeout_ms = CLIENT_RECONNECT_MS,
    };

    mqtt_client = esp_mqtt_client_init(&config);
    ESP_RETURN_ON_FALSE(mqtt_client != NULL, ESP_ERR_NO_MEM, TAG,
                        "MQTT client creation failed");
    ESP_RETURN_ON_ERROR(esp_mqtt_client_register_event(
                            mqtt_client, ESP_EVENT_ANY_ID,
                            client_event_handler, NULL),
                        TAG, "MQTT event registration failed");
    return esp_mqtt_client_start(mqtt_client);
}

static const char *json_bool(bool value)
{
    return value ? "true" : "false";
}

static int telemetry_format(const mqtt_server_telemetry_t *t, char *payload,
                            size_t size)
{
    return snprintf(
        payload, size,
        "{\"temperature_c\":%.1f,\"humidity_pct\":%.1f,"
        "\"dht_valid\":%s,\"soil_pct\":%d,\"soil_valid\":%s,"
        "\"light_lux\":%d,\"light_valid\":%s,\"light_over_range\":%s,"
        "\"light_pct\":%u,\"light_enough\":%s,"
        "\"water_low\":%s,\"fan_on\":%s,\"pump_on\":%s,"
        "\"pump_locked\":%s,\"pump_lockout\":%s}",
        (double)t->temperature_c, (double)t->humidity,
        json_bool(t->dht_valid), t->soil_percent, json_bool(t->soil_valid),
        t->light_lux, json_bool(t->light_valid),
        json_bool(t->light_over_range), (unsigned int)t->light_percent,
        json_bool(t->light_enough), json_bool(t->water_low),
        json_bool(t->fan_on), json_bool(t->pump_on),
        json_bool(t->pump_locked), json_bool(t->pump_lockout));
}

static void publish_task(void *arg)
{
    (void)arg;

    for (;;) {
        xEventGroupWaitBits(network_events, MQTT_CONNECTED_BIT, pdFALSE,
                            pdTRUE, portMAX_DELAY);
        vTaskDelay(pdMS_TO_TICKS(server_config.publish_period_ms));
        if ((xEventGroupGetBits(network_events) & MQTT_CONNECTED_BIT) == 0) {
            continue;
        }

        mqtt_server_telemetry_t telemetry = {0};
        server_config.get_telemetry(&telemetry);

        char payload[PAYLOAD_SIZE];
        int length = telemetry_format(&telemetry, payload, sizeof(payload));
        if (length < 0 || (size_t)length >= sizeof(payload)) {
            ESP_LOGE(TAG, "Telemetry payload formatting failed");
            continue;
        }

        if (esp_mqtt_client_publish(mqtt_client, server_config.telemetry_topic,
                                    payload, length, 0, 1) < 0) {
            ESP_LOGW(TAG, "Telemetry publish failed");
        }
    }
}

static void network_task(void *arg)
{
    (void)arg;

    esp_err_t err = wifi_start_and_wait();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi setup failed: %s", esp_err_to_name(err));
        vTaskDelete(NULL);
        return;
    }
    sntp_start();

    if (xTaskCreate(broker_task, "mqtt_broker", BROKER_TASK_STACK_BYTES, NULL,
                    BROKER_TASK_PRIORITY, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Could not create MQTT broker task");
        vTaskDelete(NULL);
        return;
    }

    if (!broker_wait_listening()) {
        ESP_LOGW(TAG, "Broker not listening after %d ms; client will retry",
                 BROKER_WAIT_TIMEOUT_MS);
    }
    err = client_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Telemetry client start failed: %s",
                 esp_err_to_name(err));
        vTaskDelete(NULL);
        return;
    }
    if (xTaskCreate(publish_task, "mqtt_publish", PUBLISH_TASK_STACK_BYTES,
                    NULL, PUBLISH_TASK_PRIORITY, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Could not create MQTT telemetry task");
    }
    vTaskDelete(NULL);
}

static bool string_set(const char *value)
{
    return value != NULL && value[0] != '\0';
}

esp_err_t mqtt_server_start(const mqtt_server_config_t *config)
{
    ESP_RETURN_ON_FALSE(network_events == NULL, ESP_ERR_INVALID_STATE, TAG,
                        "MQTT server already started");
    ESP_RETURN_ON_FALSE(config != NULL && config->get_telemetry != NULL
                            && config->port != 0
                            && config->publish_period_ms != 0
                            && string_set(config->telemetry_topic),
                        ESP_ERR_INVALID_ARG, TAG, "Invalid MQTT configuration");

    wifi_config_t limits;
    ESP_RETURN_ON_FALSE(string_set(config->wifi_ssid)
                            && config->wifi_password != NULL
                            && strlen(config->wifi_ssid)
                                   <= sizeof(limits.sta.ssid)
                            && strlen(config->wifi_password)
                                   <= sizeof(limits.sta.password),
                        ESP_ERR_INVALID_ARG, TAG,
                        "Wi-Fi SSID is empty or credentials are too long");
    ESP_RETURN_ON_FALSE(string_set(config->username)
                            && string_set(config->password),
                        ESP_ERR_INVALID_ARG, TAG,
                        "MQTT username and password are required");

    server_config = *config;
    state_mutex = xSemaphoreCreateMutex();
    network_events = xEventGroupCreate();
    if (state_mutex == NULL || network_events == NULL) {
        ESP_LOGE(TAG, "Could not create MQTT server sync objects");
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreate(network_task, "mqtt_network", NETWORK_TASK_STACK_BYTES,
                    NULL, NETWORK_TASK_PRIORITY, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Could not create MQTT network task");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool mqtt_server_get_wifi_ip(char *ip, size_t ip_size)
{
    if (ip == NULL || ip_size == 0) {
        return false;
    }
    ip[0] = '\0';
    if (state_mutex == NULL) {
        return false;
    }

    xSemaphoreTake(state_mutex, portMAX_DELAY);
    bool connected = wifi_connected;
    if (connected) {
        snprintf(ip, ip_size, "%s", wifi_ip);
    }
    xSemaphoreGive(state_mutex);
    return connected;
}
