#ifndef BOARD_PINS_H
#define BOARD_PINS_H

#include "driver/gpio.h"

#define BOARD_PIN_SOIL_ADC GPIO_NUM_1
#define BOARD_PIN_DHT11 GPIO_NUM_20
#define BOARD_PIN_WATER_FLOAT GPIO_NUM_3
#define BOARD_PIN_FAN_PWM GPIO_NUM_5
#define BOARD_PIN_TFT_SCLK GPIO_NUM_4
/* TFT RESET is tied to 3.3 V (or EN through an RC); the driver issues a
 * software reset instead. */
#define BOARD_PIN_TFT_RESET GPIO_NUM_NC
#define BOARD_PIN_TFT_MOSI GPIO_NUM_6
/* TFT CS is tied to GND; the display is the only device on the SPI bus. */
#define BOARD_PIN_TFT_CS GPIO_NUM_NC
#define BOARD_PIN_TFT_DC GPIO_NUM_8
#define BOARD_PIN_PUMP_PWM GPIO_NUM_7
#define BOARD_PIN_LIGHT_PWM GPIO_NUM_10
#define BOARD_PIN_LIGHT_ADC GPIO_NUM_0
#define BOARD_PIN_UART0_TX GPIO_NUM_21
/* On-board BOOT button (strapping pin, active low). Used at runtime to clear
 * the pump safety lock; nothing external may pull it low during reset. */
#define BOARD_PIN_BOOT_BUTTON GPIO_NUM_9
/* Strapping pin, left free: must stay high during reset. */
#define BOARD_PIN_FREE GPIO_NUM_2

#endif
