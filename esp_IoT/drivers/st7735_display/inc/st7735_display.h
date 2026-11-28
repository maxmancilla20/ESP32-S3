#ifndef ST7735_DISPLAY_H
#define ST7735_DISPLAY_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include "esp_err.h"

typedef enum {
    ST7735_WATER_LEVEL_UNKNOWN = 0,
    ST7735_WATER_LEVEL_OK,
    ST7735_WATER_LEVEL_LOW,
} st7735_water_level_t;

typedef enum {
    ST7735_STATUS_OK = 0,
    ST7735_STATUS_WARNING,
    ST7735_STATUS_ALARM,
} st7735_status_level_t;

typedef struct {
    bool dht_valid;
    float temperature_c;
    float humidity;
    bool soil_valid;
    int soil_percent;
    bool light_valid;
    int light_lux;
    /* Lux above the sensor's calibrated range; shown as "NNK+". */
    bool light_over_range;
    bool fan_on;
    /* Grow-light PWM duty: 0 = OFF, 100 = ON, otherwise shown as "NN%". */
    uint8_t light_percent;
    bool pump_on;
    /* Pump blocked by a safety interlock (low water or run-time timeout). */
    bool pump_locked;
    st7735_water_level_t water_level;

    bool wifi_connected;
    /* When false, the header shows the uptime instead of the date/time. */
    bool clock_valid;
    struct tm clock;

    st7735_status_level_t status_level;
    const char *status_text;
} st7735_dashboard_t;

esp_err_t st7735_display_init(void);
esp_err_t st7735_display_fill_color(uint8_t red, uint8_t green, uint8_t blue);
esp_err_t st7735_display_show_dashboard(const st7735_dashboard_t *dashboard);

#endif
