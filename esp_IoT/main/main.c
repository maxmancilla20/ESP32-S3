#include <stddef.h>
#include <stdint.h>
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_adc/adc_oneshot.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "board_pins.h"
#include "st7735_display.h"
#include "dht.h"

#define LIGHT_SAMPLE_COUNT 8
#define LIGHT_TASK_PERIOD_MS 500
#define SOIL_SAMPLE_COUNT 8
#define FAN_ON_HUMIDITY_PERCENT 75.0f
#define FAN_OFF_HUMIDITY_PERCENT 65.0f
#define SOIL_PUMP_ON_PERCENT 35
#define SOIL_PUMP_OFF_PERCENT 55
#define PUMP_MAX_RUNTIME_MS 10000
#define OUTPUT_PWM_FREQUENCY_HZ 20000
#define OUTPUT_PWM_RESOLUTION LEDC_TIMER_10_BIT
#define PUMP_PWM_DUTY_PERCENT 100
#define LIGHT_LOW_LUX 5000
#define LIGHT_TARGET_LUX 15000
#define LIGHT_SUFFICIENT_LUX 20000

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
};

static const char *TAG = "esp32c3_supermini";
static adc_oneshot_unit_handle_t sensor_adc_handle;
static adc_channel_t light_adc_channel;
static adc_channel_t soil_adc_channel;
static SemaphoreHandle_t readings_mutex;
static bool pump_is_on;
static bool pump_timeout_latched;
static bool fan_is_on;
static TickType_t pump_started_tick;
static unsigned int light_log_counter;

typedef struct {
    bool dht_valid;
    float temperature_c;
    float humidity;
    bool soil_valid;
    int soil_adc_raw;
    bool light_valid;
    int light_adc_raw;
    int light_lux;
    bool pump_on;
    bool pump_locked;
} sensor_readings_t;

static sensor_readings_t readings;

static int light_adc_to_lux(int adc_raw)
{
    const size_t calibration_count =
        sizeof(light_calibration) / sizeof(light_calibration[0]);
    if (adc_raw >= light_calibration[0].adc) {
        return light_calibration[0].lux;
    }
    if (adc_raw <= light_calibration[calibration_count - 1].adc) {
        return light_calibration[calibration_count - 1].lux;
    }

    for (size_t i = 0; i + 1 < calibration_count; ++i) {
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
    return light_calibration[calibration_count - 1].lux;
}

static uint32_t output_pwm_duty(void)
{
    return (1U << OUTPUT_PWM_RESOLUTION) - 1U;
}

static uint32_t pwm_duty_for_percent(uint32_t percent)
{
    return ((1U << OUTPUT_PWM_RESOLUTION) - 1U) * percent / 100U;
}

static void configure_pwm_output(gpio_num_t gpio_num, ledc_timer_t timer_num,
                                 ledc_channel_t channel_num,
                                 uint32_t initial_duty)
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
        .duty = initial_duty,
        .hpoint = 0,
    };
    ESP_ERROR_CHECK(ledc_channel_config(&channel_config));
}

static void outputs_init(void)
{
    configure_pwm_output(BOARD_PIN_FAN_PWM, LEDC_TIMER_0, LEDC_CHANNEL_0, 0);
    configure_pwm_output(BOARD_PIN_PUMP_PWM, LEDC_TIMER_1, LEDC_CHANNEL_1,
                         0);
    configure_pwm_output(BOARD_PIN_LIGHT_PWM, LEDC_TIMER_2, LEDC_CHANNEL_2, 0);

    const gpio_config_t water_float_config = {
        .pin_bit_mask = 1ULL << BOARD_PIN_WATER_FLOAT,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&water_float_config));
    ESP_LOGI(TAG, "Fan hysteresis ready (%d%% on, %d%% off); pump and calibrated light automation ready",
             (int)FAN_ON_HUMIDITY_PERCENT, (int)FAN_OFF_HUMIDITY_PERCENT);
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

    if (next_state != fan_is_on) {
        uint32_t duty = next_state ? output_pwm_duty() : 0;
        ESP_ERROR_CHECK(ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0,
                                      duty));
        ESP_ERROR_CHECK(ledc_update_duty(LEDC_LOW_SPEED_MODE,
                                         LEDC_CHANNEL_0));
        fan_is_on = next_state;
        ESP_LOGI(TAG, "Fan %s (humidity %.1f%%)",
                 fan_is_on ? "ON" : "OFF", (double)humidity);
    }
}

static int soil_adc_to_percent(int adc_raw)
{
    if (adc_raw < 0) {
        adc_raw = 0;
    } else if (adc_raw > 4095) {
        adc_raw = 4095;
    }
    return adc_raw * 100 / 4095;
}

static void pump_pwm_set(bool enabled)
{
    uint32_t duty = enabled ? pwm_duty_for_percent(PUMP_PWM_DUTY_PERCENT) : 0;
    ESP_ERROR_CHECK(ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1, duty));
    ESP_ERROR_CHECK(ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1));
    pump_is_on = enabled;
}

static void pump_control_update(bool soil_valid, int soil_adc_raw,
                                bool water_sufficient)
{
    if (!water_sufficient) {
        pump_pwm_set(false);
        return;
    }
    if (!soil_valid) {
        pump_pwm_set(false);
        pump_timeout_latched = true;
        return;
    }

    int soil_percent = soil_adc_to_percent(soil_adc_raw);
    if (pump_timeout_latched) {
        if (soil_percent >= SOIL_PUMP_OFF_PERCENT) {
            pump_timeout_latched = false;
        }
        return;
    }

    if (pump_is_on) {
        TickType_t elapsed = xTaskGetTickCount() - pump_started_tick;
        if (soil_percent >= SOIL_PUMP_OFF_PERCENT
            || elapsed >= pdMS_TO_TICKS(PUMP_MAX_RUNTIME_MS)) {
            pump_pwm_set(false);
            if (elapsed >= pdMS_TO_TICKS(PUMP_MAX_RUNTIME_MS)) {
                pump_timeout_latched = true;
                ESP_LOGW(TAG, "Pump stopped at maximum run time");
            }
        }
    } else if (soil_percent < SOIL_PUMP_ON_PERCENT) {
        pump_started_tick = xTaskGetTickCount();
        pump_pwm_set(true);
    }
}

static uint32_t light_pwm_duty_for_lux(int lux)
{
    if (lux <= LIGHT_LOW_LUX) {
        return pwm_duty_for_percent(100);
    }
    if (lux >= LIGHT_SUFFICIENT_LUX) {
        return 0;
    }

    uint32_t target_duty_percent =
        (LIGHT_SUFFICIENT_LUX - LIGHT_TARGET_LUX) * 100U
        / (LIGHT_SUFFICIENT_LUX - LIGHT_LOW_LUX);
    uint32_t duty_percent;
    if (lux <= LIGHT_TARGET_LUX) {
        duty_percent = 100U
            - (uint32_t)(lux - LIGHT_LOW_LUX)
              * (100U - target_duty_percent)
              / (LIGHT_TARGET_LUX - LIGHT_LOW_LUX);
    } else {
        duty_percent = target_duty_percent
            * (LIGHT_SUFFICIENT_LUX - lux)
            / (LIGHT_SUFFICIENT_LUX - LIGHT_TARGET_LUX);
    }
    return pwm_duty_for_percent(duty_percent);
}

static void light_output_update(bool light_valid, int light_lux)
{
    uint32_t duty = light_valid
                  ? light_pwm_duty_for_lux(light_lux) : 0;
    ESP_ERROR_CHECK(ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_2, duty));
    ESP_ERROR_CHECK(ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_2));
}

static void dht11_task(void *arg)
{
    while (1) {
        float humidity = 0.0f;
        float temperature_c = 0.0f;
        esp_err_t result = dht_read_float_data(DHT_TYPE_DHT11, BOARD_PIN_DHT11,
                                               &humidity, &temperature_c);
        fan_update(humidity, result == ESP_OK);
        if (result == ESP_OK) {
            ESP_LOGI(TAG, "DHT11: %.1f C, %.1f %%", (double)temperature_c,
                     (double)humidity);
            ESP_ERROR_CHECK(xSemaphoreTake(readings_mutex, portMAX_DELAY) == pdTRUE
                                ? ESP_OK : ESP_FAIL);
            readings.dht_valid = true;
            readings.temperature_c = temperature_c;
            readings.humidity = humidity;
            esp_err_t display_result = st7735_display_show_readings(
                readings.dht_valid, readings.temperature_c, readings.humidity,
                readings.soil_valid, readings.soil_adc_raw,
                readings.light_valid, readings.light_adc_raw,
                readings.light_lux,
                readings.pump_on, readings.pump_locked);
            xSemaphoreGive(readings_mutex);
            ESP_ERROR_CHECK(display_result);
        } else {
            ESP_LOGE(TAG, "DHT11 read failed: %s", esp_err_to_name(result));
            ESP_ERROR_CHECK(xSemaphoreTake(readings_mutex, portMAX_DELAY) == pdTRUE
                                ? ESP_OK : ESP_FAIL);
            readings.dht_valid = false;
            esp_err_t display_result = st7735_display_show_readings(
                readings.dht_valid, readings.temperature_c, readings.humidity,
                readings.soil_valid, readings.soil_adc_raw,
                readings.light_valid, readings.light_adc_raw,
                readings.light_lux,
                readings.pump_on, readings.pump_locked);
            xSemaphoreGive(readings_mutex);
            ESP_ERROR_CHECK(display_result);
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

static void sensor_task(void *arg)
{
    TickType_t last_wake_time = xTaskGetTickCount();
    while (1) {
        int raw_sum = 0;
        esp_err_t light_result = ESP_OK;
        for (int i = 0; i < LIGHT_SAMPLE_COUNT; ++i) {
            int sample = 0;
            light_result = adc_oneshot_read(sensor_adc_handle, light_adc_channel,
                                            &sample);
            if (light_result != ESP_OK) {
                break;
            }
            raw_sum += sample;
        }

        int soil_raw_sum = 0;
        esp_err_t soil_result = ESP_OK;
        for (int i = 0; i < SOIL_SAMPLE_COUNT; ++i) {
            int sample = 0;
            soil_result = adc_oneshot_read(sensor_adc_handle, soil_adc_channel,
                                           &sample);
            if (soil_result != ESP_OK) {
                break;
            }
            soil_raw_sum += sample;
        }

        bool soil_valid = soil_result == ESP_OK;
        int soil_adc_raw = 0;
        if (soil_valid) {
            soil_adc_raw = (soil_raw_sum + SOIL_SAMPLE_COUNT / 2)
                           / SOIL_SAMPLE_COUNT;
        }
        bool water_sufficient = gpio_get_level(BOARD_PIN_WATER_FLOAT) == 0;
        pump_control_update(soil_valid, soil_adc_raw, water_sufficient);

        int light_raw = 0;
        int light_lux = 0;
        if (light_result == ESP_OK) {
            light_raw = (raw_sum + LIGHT_SAMPLE_COUNT / 2) / LIGHT_SAMPLE_COUNT;
            light_lux = light_adc_to_lux(light_raw);
            light_output_update(true, light_lux);
            if (++light_log_counter >= 10) {
                ESP_LOGI(TAG, "Light sensor: ADC=%d, estimated=%d lux%s",
                         light_raw, light_lux,
                         " (approximate calibration)");
                light_log_counter = 0;
            }
        } else {
            light_output_update(false, 0);
        }

        ESP_ERROR_CHECK(xSemaphoreTake(readings_mutex, portMAX_DELAY) == pdTRUE
                            ? ESP_OK : ESP_FAIL);
        if (light_result == ESP_OK) {
            readings.light_valid = true;
            readings.light_adc_raw = light_raw;
            readings.light_lux = light_lux;
        } else {
            readings.light_valid = false;
            ESP_LOGE(TAG, "Light sensor ADC read failed: %s",
                     esp_err_to_name(light_result));
        }
        if (soil_valid) {
            readings.soil_valid = true;
            readings.soil_adc_raw = soil_adc_raw;
            //ESP_LOGI(TAG, "Soil sensor ADC raw: %d", readings.soil_adc_raw);
        } else {
            readings.soil_valid = false;
            ESP_LOGE(TAG, "Soil sensor ADC read failed: %s",
                     esp_err_to_name(soil_result));
        }
        readings.pump_on = pump_is_on;
        readings.pump_locked = !water_sufficient || pump_timeout_latched;
        esp_err_t display_result = st7735_display_show_readings(
            readings.dht_valid, readings.temperature_c, readings.humidity,
            readings.soil_valid, readings.soil_adc_raw,
            readings.light_valid, readings.light_adc_raw,
            readings.light_lux,
            readings.pump_on, readings.pump_locked);
        xSemaphoreGive(readings_mutex);
        ESP_ERROR_CHECK(display_result);

        vTaskDelayUntil(&last_wake_time, pdMS_TO_TICKS(LIGHT_TASK_PERIOD_MS));
    }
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
    outputs_init();
    ESP_ERROR_CHECK(st7735_display_init());
    readings_mutex = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(readings_mutex != NULL ? ESP_OK : ESP_ERR_NO_MEM);
    sensor_adc_init();

    BaseType_t task_created = xTaskCreate(dht11_task, "dht11",
                                          configMINIMAL_STACK_SIZE * 20,
                                          NULL, 5, NULL);
    ESP_ERROR_CHECK(task_created == pdPASS ? ESP_OK : ESP_FAIL);

    task_created = xTaskCreate(sensor_task, "sensors",
                               configMINIMAL_STACK_SIZE * 4,
                               NULL, 5, NULL);
    ESP_ERROR_CHECK(task_created == pdPASS ? ESP_OK : ESP_FAIL);
}
