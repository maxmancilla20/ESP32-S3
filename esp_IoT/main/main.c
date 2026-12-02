#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "board_pins.h"
#include "mqtt_server.h"
#include "st7735_display.h"
#include "dht.h"

#define SENSOR_TASK_PERIOD_MS 500
#define DHT_TASK_PERIOD_MS 2000
/* Both tasks render the dashboard (localtime_r, printf); size in bytes. */
#define TASK_STACK_BYTES 4096
#define MQTT_PUBLISH_PERIOD_MS 2000
#define SNTP_SERVER "pool.ntp.org"
/* Light samples are spread over 20 ms (two mains cycles at 100 Hz, 2.4 at
 * 120 Hz) so that lamp flicker averages out instead of adding noise. */
#define LIGHT_SAMPLE_COUNT 20
#define LIGHT_SAMPLE_INTERVAL_US 1000
#define SOIL_SAMPLE_COUNT 8
/* Sensor values are logged every N sensor periods (10 x 500 ms = 5 s). */
#define SENSOR_LOG_EVERY_N_PERIODS 10

/* Fan: humidity hysteresis. Single DHT11 read errors are common, so the
 * reading is only considered lost (and the fan forced off) after several
 * consecutive failures. */
#define FAN_ON_HUMIDITY_PERCENT 75.0f
#define FAN_OFF_HUMIDITY_PERCENT 65.0f
#define DHT_MAX_CONSECUTIVE_FAILURES 3

/* FC-28 resistive probe (LM393 module, AO output): the ADC value rises as
 * the soil dries. Provisional values; measure the probe in dry soil and in
 * saturated soil (see the "Soil sensor" log line) and update them. */
#define SOIL_ADC_DRY 4095
#define SOIL_ADC_WET 1500
#define SOIL_PUMP_ON_PERCENT 35
#define SOIL_PUMP_OFF_PERCENT 55

/* Pump: each run is time-limited. If the soil does not reach the OFF
 * threshold, the pump waits for the water to soak in before retrying. After
 * too many unsuccessful runs it locks until the BOOT button is pressed or the
 * soil reaches the OFF threshold. */
#define PUMP_PWM_DUTY_PERCENT 100
#define PUMP_MAX_RUNTIME_MS 10000
#define PUMP_SOAK_TIME_MS (5 * 60 * 1000)
#define PUMP_MAX_UNSUCCESSFUL_RUNS 3

/* Float switch closes to GND when there is enough water (internal pull-up),
 * so a disconnected switch reads as low water. Low water is applied
 * immediately; returning to OK requires several consecutive readings. */
#define WATER_FLOAT_SUFFICIENT_LEVEL 0
#define WATER_OK_DEBOUNCE_SAMPLES 4

/* Light output: linear in the estimated ambient lux, 100% at or below
 * LIGHT_LOW_LUX down to 0% at or above LIGHT_SUFFICIENT_LUX. Keep
 * LIGHT_SUFFICIENT_LUX within the calibration table so it can be reached. */
#define LIGHT_LOW_LUX 5000
#define LIGHT_SUFFICIENT_LUX 30000
/* Below LIGHT_MIN_DUTY_PERCENT the light switches fully off ("enough light")
 * and only turns back on once the computed duty reaches
 * LIGHT_RESTART_DUTY_PERCENT. The hysteresis keeps sensor noise near the top
 * of the range from holding the lamp at a low duty. */
#define LIGHT_MIN_DUTY_PERCENT 15
#define LIGHT_RESTART_DUTY_PERCENT 25
/* Low-pass filter weight of each new light ADC sample, in percent. Filtering
 * the ADC (not the lux) keeps the over-range clamp from biasing the result. */
#define LIGHT_FILTER_PERCENT 25
/* Maximum duty change per sensor period (0-100% in 10 s). Damps the loop
 * formed when the grow light shines on its own sensor. */
#define LIGHT_MAX_STEP_PERCENT 5
/* Photoperiod [ON, OFF) in local hours; only applied once the clock is set
 * (e.g. via SNTP). Without a valid clock the light follows the lux only. */
#define LIGHT_ON_HOUR 6
#define LIGHT_OFF_HOUR 22

#define OUTPUT_PWM_FREQUENCY_HZ 20000
#define OUTPUT_PWM_RESOLUTION LEDC_TIMER_10_BIT
#define FAN_PWM_CHANNEL LEDC_CHANNEL_0
#define PUMP_PWM_CHANNEL LEDC_CHANNEL_1
#define LIGHT_PWM_CHANNEL LEDC_CHANNEL_2

static const struct {
    int adc;
    int lux;
} light_calibration[] = {
    {2878, 9},
    {2336, 24},
    {1750, 50},
    {1559, 62},
    {1550, 100},
    {900, 500},
    {650, 1000},
    {300, 5000},
    {215, 15000},
    {170, 20000},
    /* Extrapolated with the LDR power law of the previous segment; replace
     * with the ADC logged when a lux meter reads 30,000 lux. */
    {122, 30000},
};
#define LIGHT_CALIBRATION_COUNT \
    (sizeof(light_calibration) / sizeof(light_calibration[0]))
/* Readings at or below this ADC value are beyond the calibrated range. */
#define LIGHT_ADC_OVER_RANGE light_calibration[LIGHT_CALIBRATION_COUNT - 1].adc
#define LIGHT_MAX_LUX light_calibration[LIGHT_CALIBRATION_COUNT - 1].lux

typedef enum {
    PUMP_IDLE = 0,
    PUMP_RUNNING,
    PUMP_SOAKING,
    PUMP_LOCKED,
} pump_state_t;

typedef struct {
    bool dht_valid;
    float temperature_c;
    float humidity;
    bool soil_valid;
    int soil_adc_raw;
    int soil_percent;
    bool light_valid;
    int light_adc_raw;
    int light_lux;
    bool light_over_range;
    bool light_enough;
    uint8_t light_percent;
    bool fan_on;
    bool pump_on;
    bool pump_locked;
    bool pump_lockout;
    bool water_low;
} sensor_readings_t;

static const char *TAG = "esp32c3_supermini";
static adc_oneshot_unit_handle_t sensor_adc_handle;
static adc_channel_t light_adc_channel;
static adc_channel_t soil_adc_channel;
static SemaphoreHandle_t readings_mutex;
static sensor_readings_t readings;
static bool display_ready;
static esp_err_t last_display_error = ESP_OK;

/* Owned by dht11_task. */
static bool fan_is_on;

/* Owned by sensor_task. */
static pump_state_t pump_state = PUMP_IDLE;
static TickType_t pump_state_tick;
static unsigned int pump_unsuccessful_runs;
static bool pump_is_on;
static bool water_low = true;
static unsigned int water_ok_samples;
static bool boot_button_was_pressed;
static float light_adc_filtered;
static bool light_filter_ready;
static bool light_enough;
static uint32_t light_percent;
static unsigned int sensor_log_counter;

static int light_adc_to_lux(int adc_raw)
{
    if (adc_raw >= light_calibration[0].adc) {
        return light_calibration[0].lux;
    }
    if (adc_raw <= LIGHT_ADC_OVER_RANGE) {
        return LIGHT_MAX_LUX;
    }

    for (size_t i = 0; i + 1 < LIGHT_CALIBRATION_COUNT; ++i) {
        if (adc_raw <= light_calibration[i].adc
            && adc_raw >= light_calibration[i + 1].adc) {
            float lux = light_calibration[i].lux
                + ((float)adc_raw - light_calibration[i].adc)
                  * (light_calibration[i + 1].lux - light_calibration[i].lux)
                  / (light_calibration[i + 1].adc
                     - light_calibration[i].adc);
            return (int)(lux + 0.5f);
        }
    }
    return LIGHT_MAX_LUX;
}

static int soil_adc_to_percent(int adc_raw)
{
    int percent = (SOIL_ADC_DRY - adc_raw) * 100
                  / (SOIL_ADC_DRY - SOIL_ADC_WET);
    if (percent < 0) {
        return 0;
    }
    if (percent > 100) {
        return 100;
    }
    return percent;
}

/* True once the system clock has been set (e.g. via SNTP). */
static bool clock_get(struct tm *out)
{
    time_t now = time(NULL);
    return localtime_r(&now, out) != NULL && out->tm_year >= (2024 - 1900);
}

static uint32_t pwm_duty_for_percent(uint32_t percent)
{
    return ((1U << OUTPUT_PWM_RESOLUTION) - 1U) * percent / 100U;
}

/* Runtime PWM errors are logged instead of rebooting the controller. */
static esp_err_t pwm_set_percent(ledc_channel_t channel, uint32_t percent)
{
    esp_err_t err = ledc_set_duty(LEDC_LOW_SPEED_MODE, channel,
                                  pwm_duty_for_percent(percent));
    if (err == ESP_OK) {
        err = ledc_update_duty(LEDC_LOW_SPEED_MODE, channel);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PWM channel %d update failed: %s", (int)channel,
                 esp_err_to_name(err));
    }
    return err;
}

static void configure_pwm_output(gpio_num_t gpio_num, ledc_timer_t timer_num,
                                 ledc_channel_t channel_num)
{
    const ledc_timer_config_t timer_config = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = OUTPUT_PWM_RESOLUTION,
        .timer_num = timer_num,
        .freq_hz = OUTPUT_PWM_FREQUENCY_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&timer_config));

    const ledc_channel_config_t channel_config = {
        .gpio_num = gpio_num,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = channel_num,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = timer_num,
        .duty = 0,
        .hpoint = 0,
    };
    ESP_ERROR_CHECK(ledc_channel_config(&channel_config));
}

static void outputs_init(void)
{
    configure_pwm_output(BOARD_PIN_FAN_PWM, LEDC_TIMER_0, FAN_PWM_CHANNEL);
    configure_pwm_output(BOARD_PIN_PUMP_PWM, LEDC_TIMER_1, PUMP_PWM_CHANNEL);
    configure_pwm_output(BOARD_PIN_LIGHT_PWM, LEDC_TIMER_2, LIGHT_PWM_CHANNEL);

    const gpio_config_t input_config = {
        .pin_bit_mask = (1ULL << BOARD_PIN_WATER_FLOAT)
                        | (1ULL << BOARD_PIN_BOOT_BUTTON),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&input_config));
    water_low = gpio_get_level(BOARD_PIN_WATER_FLOAT)
                != WATER_FLOAT_SUFFICIENT_LEVEL;

    ESP_LOGI(TAG, "Fan hysteresis %d%%/%d%%, pump %d%%/%d%% (max %d ms, "
             "soak %d s, lock after %d runs), light %d-%d lux, %02d-%02d h",
             (int)FAN_ON_HUMIDITY_PERCENT, (int)FAN_OFF_HUMIDITY_PERCENT,
             SOIL_PUMP_ON_PERCENT, SOIL_PUMP_OFF_PERCENT, PUMP_MAX_RUNTIME_MS,
             PUMP_SOAK_TIME_MS / 1000, PUMP_MAX_UNSUCCESSFUL_RUNS,
             LIGHT_LOW_LUX, LIGHT_SUFFICIENT_LUX, LIGHT_ON_HOUR,
             LIGHT_OFF_HOUR);
}

static void fan_update(float humidity, bool humidity_valid)
{
    bool next_state = fan_is_on;
    if (!humidity_valid) {
        next_state = false;
    } else if (humidity >= FAN_ON_HUMIDITY_PERCENT) {
        next_state = true;
    } else if (humidity <= FAN_OFF_HUMIDITY_PERCENT) {
        next_state = false;
    }

    if (next_state != fan_is_on
        && pwm_set_percent(FAN_PWM_CHANNEL, next_state ? 100 : 0) == ESP_OK) {
        fan_is_on = next_state;
        ESP_LOGI(TAG, "Fan %s (humidity %.1f%%%s)",
                 fan_is_on ? "ON" : "OFF", (double)humidity,
                 humidity_valid ? "" : ", DHT11 lost");
    }
}

static void water_level_update(void)
{
    bool reading_low = gpio_get_level(BOARD_PIN_WATER_FLOAT)
                       != WATER_FLOAT_SUFFICIENT_LEVEL;
    if (reading_low) {
        water_ok_samples = 0;
        if (!water_low) {
            water_low = true;
            ESP_LOGW(TAG, "Water level LOW: pump blocked");
        }
    } else if (water_low
               && ++water_ok_samples >= WATER_OK_DEBOUNCE_SAMPLES) {
        water_low = false;
        water_ok_samples = 0;
        ESP_LOGI(TAG, "Water level OK");
    }
}

static bool boot_button_pressed(void)
{
    bool pressed = gpio_get_level(BOARD_PIN_BOOT_BUTTON) == 0;
    bool new_press = pressed && !boot_button_was_pressed;
    boot_button_was_pressed = pressed;
    return new_press;
}

static void pump_set(bool enabled)
{
    if (pwm_set_percent(PUMP_PWM_CHANNEL,
                        enabled ? PUMP_PWM_DUTY_PERCENT : 0) == ESP_OK) {
        pump_is_on = enabled;
    }
}

static void pump_enter(pump_state_t state)
{
    pump_state = state;
    pump_state_tick = xTaskGetTickCount();
}

static void pump_control_update(bool soil_valid, int soil_percent,
                                bool unlock_requested)
{
    bool soil_wet = soil_valid && soil_percent >= SOIL_PUMP_OFF_PERCENT;

    if (pump_state == PUMP_LOCKED) {
        if (!unlock_requested && !soil_wet) {
            return;
        }
        ESP_LOGI(TAG, "Pump lock cleared (%s)",
                 unlock_requested ? "BOOT button" : "soil wet");
        pump_unsuccessful_runs = 0;
        pump_enter(PUMP_IDLE);
    }

    /* Interlocks: stop immediately and wait a soak period before retrying,
     * without counting it as an unsuccessful run. */
    if (water_low || !soil_valid) {
        if (pump_state == PUMP_RUNNING) {
            pump_set(false);
            pump_enter(PUMP_SOAKING);
            ESP_LOGW(TAG, "Pump stopped: %s",
                     water_low ? "low water" : "soil sensor error");
        }
        return;
    }

    TickType_t elapsed = xTaskGetTickCount() - pump_state_tick;
    switch (pump_state) {
    case PUMP_IDLE:
        if (soil_percent < SOIL_PUMP_ON_PERCENT) {
            pump_enter(PUMP_RUNNING);
            pump_set(true);
            ESP_LOGI(TAG, "Pump ON (soil %d%%)", soil_percent);
        }
        break;
    case PUMP_RUNNING:
        if (soil_wet) {
            pump_set(false);
            pump_unsuccessful_runs = 0;
            pump_enter(PUMP_IDLE);
            ESP_LOGI(TAG, "Pump OFF (soil %d%%)", soil_percent);
        } else if (elapsed >= pdMS_TO_TICKS(PUMP_MAX_RUNTIME_MS)) {
            pump_set(false);
            if (++pump_unsuccessful_runs >= PUMP_MAX_UNSUCCESSFUL_RUNS) {
                pump_enter(PUMP_LOCKED);
                ESP_LOGW(TAG, "Pump LOCKED after %u runs without reaching "
                         "%d%%; press BOOT to unlock",
                         pump_unsuccessful_runs, SOIL_PUMP_OFF_PERCENT);
            } else {
                pump_enter(PUMP_SOAKING);
                ESP_LOGW(TAG, "Pump max run time reached (run %u/%d), "
                         "soaking %d s", pump_unsuccessful_runs,
                         PUMP_MAX_UNSUCCESSFUL_RUNS, PUMP_SOAK_TIME_MS / 1000);
            }
        }
        break;
    case PUMP_SOAKING:
        if (soil_wet) {
            pump_unsuccessful_runs = 0;
            pump_enter(PUMP_IDLE);
        } else if (elapsed >= pdMS_TO_TICKS(PUMP_SOAK_TIME_MS)) {
            pump_enter(PUMP_IDLE);
        }
        break;
    case PUMP_LOCKED:
        break;
    }
}

static uint32_t light_percent_for_lux(int lux)
{
    if (lux <= LIGHT_LOW_LUX) {
        return 100U;
    }
    if (lux >= LIGHT_SUFFICIENT_LUX) {
        return 0U;
    }

    const uint32_t span = LIGHT_SUFFICIENT_LUX - LIGHT_LOW_LUX;
    return ((uint32_t)(LIGHT_SUFFICIENT_LUX - lux) * 100U + span / 2U) / span;
}

static int light_filter_adc(int adc_raw)
{
    if (!light_filter_ready) {
        light_adc_filtered = (float)adc_raw;
        light_filter_ready = true;
    } else {
        light_adc_filtered += ((float)adc_raw - light_adc_filtered)
                              * LIGHT_FILTER_PERCENT / 100.0f;
    }
    return (int)(light_adc_filtered + 0.5f);
}

static bool light_in_dark_period(void)
{
    struct tm now;
    if (!clock_get(&now)) {
        return false;
    }
    return now.tm_hour < LIGHT_ON_HOUR || now.tm_hour >= LIGHT_OFF_HOUR;
}

static void light_output_update(bool light_valid, int light_lux)
{
    uint32_t target = 0;
    if (light_valid && !light_in_dark_period()) {
        uint32_t duty = light_percent_for_lux(light_lux);
        if (light_enough && duty >= LIGHT_RESTART_DUTY_PERCENT) {
            light_enough = false;
            ESP_LOGI(TAG, "Light needed again (%d lux)", light_lux);
        } else if (!light_enough && duty < LIGHT_MIN_DUTY_PERCENT) {
            light_enough = true;
            ESP_LOGI(TAG, "Enough light (%d lux): grow light OFF", light_lux);
        }
        target = light_enough ? 0U : duty;
    }

    uint32_t next = light_percent;
    if (target > next) {
        next = target - next > LIGHT_MAX_STEP_PERCENT
             ? next + LIGHT_MAX_STEP_PERCENT : target;
    } else if (target < next) {
        next = next - target > LIGHT_MAX_STEP_PERCENT
             ? next - LIGHT_MAX_STEP_PERCENT : target;
    }
    if (next == light_percent
        || pwm_set_percent(LIGHT_PWM_CHANNEL, next) != ESP_OK) {
        return;
    }
    if (next == 0U) {
        ESP_LOGI(TAG, "Light output OFF (%d lux)", light_lux);
    } else if (next == 100U) {
        ESP_LOGI(TAG, "Light output 100%% (%d lux)", light_lux);
    } else if (light_percent == 0U || light_percent == 100U) {
        ESP_LOGI(TAG, "Light output adjusting toward %u%% (%d lux)",
                 (unsigned int)target, light_lux);
    }
    light_percent = next;
}

/* Must be called with readings_mutex held. */
static void display_refresh_locked(void)
{
    if (!display_ready) {
        return;
    }

    st7735_dashboard_t dashboard = {
        .dht_valid = readings.dht_valid,
        .temperature_c = readings.temperature_c,
        .humidity = readings.humidity,
        .soil_valid = readings.soil_valid,
        .soil_percent = readings.soil_percent,
        .light_valid = readings.light_valid,
        .light_lux = readings.light_over_range ? LIGHT_MAX_LUX
                                               : readings.light_lux,
        .light_over_range = readings.light_over_range,
        .fan_on = readings.fan_on,
        .light_percent = readings.light_percent,
        .pump_on = readings.pump_on,
        .pump_locked = readings.pump_locked,
        .water_level = readings.water_low ? ST7735_WATER_LEVEL_LOW
                                          : ST7735_WATER_LEVEL_OK,
        .status_level = ST7735_STATUS_OK,
        .status_text = "SISTEMA OK",
    };
    dashboard.clock_valid = clock_get(&dashboard.clock);

    /* With Wi-Fi up, the OK banner shows the broker IP for MQTT apps. */
    char wifi_ip[16];
    char ok_text[24];
    dashboard.wifi_connected = mqtt_server_get_wifi_ip(wifi_ip,
                                                       sizeof(wifi_ip));
    if (dashboard.wifi_connected) {
        snprintf(ok_text, sizeof(ok_text), "OK %s", wifi_ip);
        dashboard.status_text = ok_text;
    }

    if (readings.water_low) {
        dashboard.status_level = ST7735_STATUS_ALARM;
        dashboard.status_text = "NIVEL DE AGUA BAJO";
    } else if (!readings.soil_valid) {
        dashboard.status_level = ST7735_STATUS_WARNING;
        dashboard.status_text = "ERROR SENSOR SUELO";
    } else if (readings.pump_lockout) {
        dashboard.status_level = ST7735_STATUS_ALARM;
        dashboard.status_text = "BOMBA BLOQUEADA";
    } else if (!readings.dht_valid) {
        dashboard.status_level = ST7735_STATUS_WARNING;
        dashboard.status_text = "ERROR SENSOR DHT11";
    } else if (!readings.light_valid) {
        dashboard.status_level = ST7735_STATUS_WARNING;
        dashboard.status_text = "ERROR SENSOR LUZ";
    } else if (readings.light_enough) {
        dashboard.status_text = "LUZ SUFICIENTE";
    }

    /* A display failure must not stop the greenhouse control; log only when
     * the error state changes to avoid flooding the console. */
    esp_err_t err = st7735_display_show_dashboard(&dashboard);
    if (err != last_display_error) {
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Display update failed: %s", esp_err_to_name(err));
        } else {
            ESP_LOGI(TAG, "Display update recovered");
        }
        last_display_error = err;
    }
}

static void dht11_task(void *arg)
{
    /* Invalid until the first successful read. */
    unsigned int failures = DHT_MAX_CONSECUTIVE_FAILURES;
    float humidity = 0.0f;
    float temperature_c = 0.0f;

    while (1) {
        float sample_humidity = 0.0f;
        float sample_temperature_c = 0.0f;
        esp_err_t result = dht_read_float_data(DHT_TYPE_DHT11, BOARD_PIN_DHT11,
                                               &sample_humidity,
                                               &sample_temperature_c);
        if (result == ESP_OK) {
            failures = 0;
            humidity = sample_humidity;
            temperature_c = sample_temperature_c;
            ESP_LOGI(TAG, "DHT11: %.1f C, %.1f %%", (double)temperature_c,
                     (double)humidity);
        } else {
            if (failures < DHT_MAX_CONSECUTIVE_FAILURES) {
                ++failures;
            }
            ESP_LOGW(TAG, "DHT11 read failed: %s (%u/%d)",
                     esp_err_to_name(result), failures,
                     DHT_MAX_CONSECUTIVE_FAILURES);
        }

        bool dht_valid = failures < DHT_MAX_CONSECUTIVE_FAILURES;
        fan_update(humidity, dht_valid);

        xSemaphoreTake(readings_mutex, portMAX_DELAY);
        readings.dht_valid = dht_valid;
        readings.temperature_c = temperature_c;
        readings.humidity = humidity;
        readings.fan_on = fan_is_on;
        display_refresh_locked();
        xSemaphoreGive(readings_mutex);

        vTaskDelay(pdMS_TO_TICKS(DHT_TASK_PERIOD_MS));
    }
}

static esp_err_t adc_read_average(adc_channel_t channel, int sample_count,
                                  uint32_t interval_us, int *average)
{
    int sum = 0;
    for (int i = 0; i < sample_count; ++i) {
        if (i > 0 && interval_us > 0) {
            esp_rom_delay_us(interval_us);
        }
        int sample = 0;
        esp_err_t err = adc_oneshot_read(sensor_adc_handle, channel, &sample);
        if (err != ESP_OK) {
            return err;
        }
        sum += sample;
    }
    *average = (sum + sample_count / 2) / sample_count;
    return ESP_OK;
}

static void sensor_task(void *arg)
{
    TickType_t last_wake_time = xTaskGetTickCount();
    while (1) {
        int light_raw = 0;
        esp_err_t light_result = adc_read_average(light_adc_channel,
                                                  LIGHT_SAMPLE_COUNT,
                                                  LIGHT_SAMPLE_INTERVAL_US,
                                                  &light_raw);
        int soil_raw = 0;
        esp_err_t soil_result = adc_read_average(soil_adc_channel,
                                                 SOIL_SAMPLE_COUNT, 0,
                                                 &soil_raw);
        bool light_valid = light_result == ESP_OK;
        bool soil_valid = soil_result == ESP_OK;
        int soil_percent = soil_valid ? soil_adc_to_percent(soil_raw) : 0;

        water_level_update();
        pump_control_update(soil_valid, soil_percent, boot_button_pressed());

        int light_adc = 0;
        int light_lux = 0;
        if (light_valid) {
            light_adc = light_filter_adc(light_raw);
            light_lux = light_adc_to_lux(light_adc);
        }
        bool light_over_range = light_valid
                                && light_adc <= LIGHT_ADC_OVER_RANGE;
        light_output_update(light_valid, light_lux);

        if (!light_valid) {
            ESP_LOGE(TAG, "Light sensor ADC read failed: %s",
                     esp_err_to_name(light_result));
        }
        if (!soil_valid) {
            ESP_LOGE(TAG, "Soil sensor ADC read failed: %s",
                     esp_err_to_name(soil_result));
        }
        if (++sensor_log_counter >= SENSOR_LOG_EVERY_N_PERIODS) {
            sensor_log_counter = 0;
            ESP_LOGI(TAG, "Light sensor: ADC=%d (filtered %d), ~%d lux%s, "
                     "output %u%%%s", light_raw, light_adc, light_lux,
                     light_over_range ? " (over range)" : "",
                     (unsigned int)light_percent,
                     light_enough ? " (enough light)" : "");
            ESP_LOGI(TAG, "Soil sensor: ADC=%d (dry=%d, wet=%d) -> %d%%",
                     soil_raw, SOIL_ADC_DRY, SOIL_ADC_WET, soil_percent);
        }

        xSemaphoreTake(readings_mutex, portMAX_DELAY);
        readings.light_valid = light_valid;
        if (light_valid) {
            readings.light_adc_raw = light_raw;
            readings.light_lux = light_lux;
            readings.light_over_range = light_over_range;
        }
        readings.light_enough = light_enough;
        readings.soil_valid = soil_valid;
        if (soil_valid) {
            readings.soil_adc_raw = soil_raw;
            readings.soil_percent = soil_percent;
        }
        readings.light_percent = (uint8_t)light_percent;
        readings.pump_on = pump_is_on;
        readings.water_low = water_low;
        readings.pump_lockout = pump_state == PUMP_LOCKED;
        readings.pump_locked = water_low || pump_state == PUMP_LOCKED;
        display_refresh_locked();
        xSemaphoreGive(readings_mutex);

        vTaskDelayUntil(&last_wake_time, pdMS_TO_TICKS(SENSOR_TASK_PERIOD_MS));
    }
}

/* Called by the MQTT server's publish task. */
static void mqtt_telemetry_get(mqtt_server_telemetry_t *out)
{
    xSemaphoreTake(readings_mutex, portMAX_DELAY);
    *out = (mqtt_server_telemetry_t){
        .dht_valid = readings.dht_valid,
        .temperature_c = readings.temperature_c,
        .humidity = readings.humidity,
        .soil_valid = readings.soil_valid,
        .soil_percent = readings.soil_percent,
        .light_valid = readings.light_valid,
        .light_lux = readings.light_over_range ? LIGHT_MAX_LUX
                                               : readings.light_lux,
        .light_over_range = readings.light_over_range,
        .light_percent = readings.light_percent,
        .light_enough = readings.light_enough,
        .water_low = readings.water_low,
        .fan_on = readings.fan_on,
        .pump_on = readings.pump_on,
        .pump_locked = readings.pump_locked,
        .pump_lockout = readings.pump_lockout,
    };
    xSemaphoreGive(readings_mutex);
}

static void sensor_adc_init(void)
{
    adc_unit_t light_unit;
    adc_unit_t soil_unit;
    ESP_ERROR_CHECK(adc_oneshot_io_to_channel(BOARD_PIN_LIGHT_ADC, &light_unit,
                                              &light_adc_channel));
    ESP_ERROR_CHECK(adc_oneshot_io_to_channel(BOARD_PIN_SOIL_ADC, &soil_unit,
                                              &soil_adc_channel));
    ESP_ERROR_CHECK(light_unit == ADC_UNIT_1 && soil_unit == light_unit
                        ? ESP_OK : ESP_ERR_INVALID_ARG);

    const adc_oneshot_unit_init_cfg_t unit_config = {
        .unit_id = light_unit,
    };
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&unit_config, &sensor_adc_handle));

    const adc_oneshot_chan_cfg_t channel_config = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(sensor_adc_handle,
                                               light_adc_channel,
                                               &channel_config));
    ESP_ERROR_CHECK(adc_oneshot_config_channel(sensor_adc_handle,
                                               soil_adc_channel,
                                               &channel_config));
    ESP_LOGI(TAG, "Light ADC ready on GPIO %d (ADC1 channel %d)",
             BOARD_PIN_LIGHT_ADC, light_adc_channel);
    ESP_LOGI(TAG, "Soil ADC ready on GPIO %d (ADC1 channel %d)",
             BOARD_PIN_SOIL_ADC, soil_adc_channel);
}

void app_main(void)
{
    /* Set before any task calls localtime_r(). */
    setenv("TZ", CONFIG_GREENHOUSE_TIMEZONE, 1);
    tzset();

    outputs_init();
    readings_mutex = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(readings_mutex != NULL ? ESP_OK : ESP_ERR_NO_MEM);
    readings.water_low = water_low;
    readings.pump_locked = water_low;

    /* The greenhouse control keeps running even without a display. */
    esp_err_t display_result = st7735_display_init();
    display_ready = display_result == ESP_OK;
    if (!display_ready) {
        ESP_LOGE(TAG, "Display init failed (%s); continuing without display",
                 esp_err_to_name(display_result));
    }
    sensor_adc_init();

    BaseType_t task_created = xTaskCreate(dht11_task, "dht11",
                                          TASK_STACK_BYTES,
                                          NULL, 5, NULL);
    ESP_ERROR_CHECK(task_created == pdPASS ? ESP_OK : ESP_FAIL);

    task_created = xTaskCreate(sensor_task, "sensors",
                               TASK_STACK_BYTES,
                               NULL, 5, NULL);
    ESP_ERROR_CHECK(task_created == pdPASS ? ESP_OK : ESP_FAIL);

    const mqtt_server_config_t mqtt_config = {
        .wifi_ssid = CONFIG_GREENHOUSE_WIFI_SSID,
        .wifi_password = CONFIG_GREENHOUSE_WIFI_PASSWORD,
        .wifi_max_tx_power = CONFIG_GREENHOUSE_WIFI_MAX_TX_POWER,
        .username = CONFIG_GREENHOUSE_MQTT_USERNAME,
        .password = CONFIG_GREENHOUSE_MQTT_PASSWORD,
        .port = CONFIG_GREENHOUSE_MQTT_PORT,
        .telemetry_topic = CONFIG_GREENHOUSE_MQTT_TOPIC,
        .publish_period_ms = MQTT_PUBLISH_PERIOD_MS,
        .sntp_server = SNTP_SERVER,
        .get_telemetry = mqtt_telemetry_get,
    };
    /* Network problems must not stop the greenhouse control. */
    esp_err_t mqtt_result = mqtt_server_start(&mqtt_config);
    if (mqtt_result != ESP_OK) {
        ESP_LOGE(TAG, "MQTT server disabled (%s); set Greenhouse Network "
                 "in idf.py menuconfig", esp_err_to_name(mqtt_result));
    }
}
