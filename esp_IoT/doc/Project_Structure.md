# Project Structure and Drivers

This document describes the ESP-IDF application structure and the GPIO assignments for the ESP32-C3 SuperMini.

![ESP32-C3 SuperMini pinout](ESP32-C3-pinout.png)

## High-level structure

```text
esp_IoT/
├── CMakeLists.txt                 # Project build setup and component search paths
├── dependencies.lock              # Resolved ESP-IDF component versions
├── sdkconfig                      # ESP-IDF project configuration
├── main/
│   ├── main.c                     # Application startup and FreeRTOS tasks
│   ├── CMakeLists.txt             # Registers main.c and its driver dependencies
│   └── idf_component.yml          # Managed component requirements
├── drivers/                       # Project-specific hardware drivers
│   ├── board_config/              # Shared ESP32-C3 SuperMini GPIO assignments
│   ├── bmp180/
│   ├── buzzer/
│   ├── ir_nec/
│   ├── oled_display/
│   ├── rgb_led/
│   └── st7735_display/
├── esp-idf-lib/                   # External esp-idf-lib components (including DHT)
├── managed_components/            # Components downloaded from the ESP Component Registry
└── build/                         # Generated build output; not application source
```

Peripheral drivers use this layout; `board_config` is a header-only component:

```text
drivers/<driver>/
├── CMakeLists.txt
├── inc/                           # Public headers included by other components
└── src/                           # Driver implementation
```

## Application flow

`main/main.c` coordinates the active peripherals:

1. Initializes the ST7735 TFT using the SPI pins in the board map.
2. Reads the light sensor's analog output on GPIO 0 and soil sensor's analog output on GPIO 1 (both ADC1), averages eight samples per sensor, and updates readings every 500 ms. Light ADC raw counts are shown along with an approximate lux estimate interpolated from measured points; GPIO 10 controls lighting proportionally against the 5,000-20,000 lux thresholds. Soil ADC counts are provisionally scaled linearly from 0-4095 to 0-100%.
3. Reads the DHT11 on GPIO 20 every 2,000 ms and displays temperature/humidity or a sensor error alongside the light and soil readings.
4. Controls the fan on GPIO 5 with humidity hysteresis: turns on at 75% or higher and turns off at 65% or lower; a failed DHT11 read turns it off. Controls the pump on GPIO 9 at 100% PWM when soil moisture is below the provisional 35% threshold and the float switch on GPIO 2 indicates sufficient water; stops at 55%, low water, or a 10-second maximum runtime. Controls light output on GPIO 10 proportionally from estimated lux: full duty at or below 5,000 lux, about 33% at 15,000 lux, and off at or above 20,000 lux.

The BMP180, OLED, NEC transceiver, buzzer, and RGB LED drivers are not started by this board configuration; their previous pin assignments are not used.

## Local drivers

| Driver | Location | What it does | GPIO / interface |
|---|---|---|---|
| **Board GPIO map** | `drivers/board_config/inc/board_pins.h` | Central pin assignments for the ESP32-C3 SuperMini wiring. | GPIO assignments are listed below. |
| **DHT11** | External `esp-idf-lib/components/dht` component | Reads temperature and humidity. | Single-wire data: GPIO 20. |
| **ST7735 display** | `drivers/st7735_display/` | Displays DHT11, soil moisture, and raw light-sensor ADC counts for calibration, refreshing sensor readings every 500 ms. The sprinkler icon reflects whether the pump PWM is enabled; other actuator icons are previews. The MQTT status indicator remains red/`OFFLINE` until connectivity is implemented. | TFT `RESET` GPIO 3, `A0` GPIO 8, `CS` GPIO 7, `SDA` GPIO 6, `SCK` GPIO 4. TFT `LED` backlight is not assigned to an MCU GPIO. |
| **Soil sensor** | `main/main.c` | Averages eight ADC samples and provisionally maps the ADC range 0-4095 to 0-100%; sensor-specific dry/wet calibration is pending. | Analog output (`AO`/`AOUT`): GPIO 1, ADC1. |
| **Light sensor** | `main/main.c` | Averages eight ADC samples and estimates lux using piecewise linear interpolation across measured points from 9 to 20,000 lux. High-range readings were collected with a flashlight and are approximate. | Analog output (`AO`/`AOUT`) on GPIO 0, ADC1. |
| **Water-level switch** | `main/main.c` | LOW means sufficient water; HIGH means low water and blocks the pump. | Digital input: GPIO 2 (internal pull-up). |
| **Fan** | `main/main.c` | 20 kHz PWM; turns fully on at humidity >=75% and fully off at <=65%, retaining state between thresholds. DHT read failure turns it off. | PWM: GPIO 5. |
| **Light output** | `main/main.c` | 20 kHz PWM proportional to estimated lux: 100% at <=5,000 lux, about 33% at 15,000 lux, and 0% at >=20,000 lux. The calibration is approximate and should be refined with stable lux-meter readings. | PWM: GPIO 10. |
| **UART console** | ESP-IDF UART0 | Application logs and ROM bootloader flashing use the USB-UART bridge. | TX GPIO 21. RX GPIO 20 is repurposed for DHT11 after application startup. |
| **Pump** | `main/main.c` | 20 kHz PWM at 100% while soil is below 35% and water is sufficient; stops at 55%, low water, or after 10 seconds. Soil thresholds remain provisional until calibrated. | PWM: GPIO 9. |

The managed `waveshare/esp_lcd_st7735` component provides the TFT driver. The DHT implementation and helper components are supplied by `esp-idf-lib`. The project `sdkconfig` already targets `esp32c3`.

## ESP32-C3 SuperMini connections

The diagram follows the physical pin order in the image above (USB-C at the
top, viewed from the component side). <span style="color: green">Green means
free</span> and <span style="color: red">red means assigned/used</span>.

<pre>
                                USB-C
                           +------------+
<span style="color: red">GPIO5  Fan PWM</span>  -----------|            |----------- (power) 5V
<span style="color: red">GPIO6  TFT SDA</span> ------------|            |----------- (power) GND
<span style="color: red">GPIO7  TFT CS</span>  ------------| ESP32-C3   |----------- (power) 3.3V
<span style="color: red">GPIO8  TFT A0</span>  ------------| SuperMini  |----------- <span style="color: red">GPIO4  TFT SCK</span>
<span style="color: red">GPIO9  Pump PWM</span> -----------|            |----------- <span style="color: red">GPIO3  TFT RESET</span>
<span style="color: red">GPIO10 Light PWM</span>-----------|            |----------- <span style="color: red">GPIO2  Water float</span>
<span style="color: red">GPIO20 DHT11 / UART0 RX</span> ---|            |----------- <span style="color: red">GPIO1  Soil ADC</span>
<span style="color: red">GPIO21 UART0 TX LOGS</span> ------|            |----------- <span style="color: red">GPIO0  Light ADC</span>
                           +------------+
</pre>

GPIO 8 is connected to the TFT's `A0` pin; GPIO 2 is connected to the water
float switch, GPIO 9 drives the pump MOSFET, and GPIO 10 is reserved for light
PWM. On the board pinout, GPIO 8/9 also have alternate I2C
labels SDA/SCL, but those alternate functions are not used here. GPIO 2 and
GPIO 9 are strapping pins, so the planned float-switch and pump-driver wiring
must preserve the required boot levels. The float switch is currently
disconnected and bypassed in firmware. Note that
the TFT connector's `SDA` pin is a separate signal connected to GPIO 6 and is
SPI data, not I2C. GPIO 8 is also a strapping pin, so make sure the TFT `A0`
input does not pull it low during reset.

GPIO 20 is the DHT11 data pin and UART0 RX. The application reconfigures
GPIO 20 for the DHT11 after startup, so UART0 input/console commands are not
available while the sensor task is active; serial output remains on GPIO 21.
When re-enabled, the float switch should connect GPIO 2 to GND when water is
sufficient; the internal pull-up reads HIGH when the switch is open/indicating
low water. GPIO 21 remains UART0 TX for logging and flashing. Connect the light module's analog output
(`AO`/`AOUT`) to GPIO 0 and the soil sensor's analog output (`AO`/`AOUT`) to
GPIO 1. Use a
shared ground, and ensure neither sensor's output exceeds 3.3 V. Lux is currently
estimated with piecewise linear interpolation from three phone-meter
comparisons: 9 lux at ADC 2878, 24 lux at ADC 2335.5, and 62 lux at ADC
1558.6 (average of nine samples, ranging from 1483 to 1611). The latest
high-light measurement replaces the earlier inconsistent 61-lux point. This
is an approximate, module-specific calibration, not a traceable
lux measurement; LDR response is nonlinear, so collect additional reference
points or use a calibrated digital lux sensor for reliable readings. Values
outside the measured range are extrapolated using the nearest segment.

### TFT wiring by the labels on its connector

Use the actual labels printed on the TFT. `SDA` is the TFT's SPI data input;
the display driver calls that signal MOSI internally. Likewise, the TFT's
`A0` pin is the data/command select signal called DC in the driver. Neither
label means this display is connected over I2C.

| TFT pin label | Connect to C3 | Meaning in the project |
|---|---:|---|
| `SCK` | GPIO 4 | SPI clock (`LCD_GPIO_SCLK`) |
| `SDA` | GPIO 6 | SPI data to TFT / MOSI (`LCD_GPIO_MOSI`) |
| `A0` | GPIO 8 | Data/command select / DC (`LCD_GPIO_DC`) |
| `RESET` | GPIO 3 | Display reset (`LCD_GPIO_RST`) |
| `CS` | GPIO 7 | SPI chip select (`LCD_GPIO_CS`) |
| `LED` | 3.3 V supply, if supported by the TFT module | Backlight power; not an MCU GPIO |

This table intentionally omits the TFT's power pins (`GND` and `VCC`).
**Important:** the TFT's `LED` pin is currently disconnected, so the
backlight stays off even though the firmware initializes the display. Connect
`LED` to the backlight supply specified for your TFT module (commonly 3.3 V
for a 3.3 V breakout). Do not connect it to an ESP32 GPIO, and do not use 5 V
unless the module documentation explicitly allows it. Check whether the
module includes a backlight current-limiting resistor before wiring it.

## Pin and voltage notes

- GPIO 2 and GPIO 9 are in use and are strapping pins on the ESP32-C3. The float switch and pump-driver circuit must not disturb their required levels during reset/boot; verify normal boot with the actual wiring before connecting pump power.
- GPIO 8 is assigned to the TFT's `A0` pin (data/command select), not I2C SDA; keep it from being pulled low during reset. GPIO 10 is assigned to light PWM.
- Use the board's 3.3 V logic for GPIO signals. The 5 V and GND connections shown are power connections, not GPIO signals.
- The TFT `LED` backlight requires a separate supply; follow the TFT module's voltage and current-limiting requirements.
- Do not drive the pump or fan directly from an ESP32 GPIO; use suitable power drivers and a shared ground. The pump driver must keep the pump off while the ESP32 is resetting or unpowered, without pulling GPIO 9 into the wrong boot-strapping state.
- Fan, pump, and lighting outputs use automatic control. Soil moisture percentage still maps ADC 0 to 0% and ADC 4095 to 100%; this remains provisional and not calibrated to dry/wet soil. The light-sensor interpolation includes measured approximate pairs (lux/ADC): 9/2878, 24/2336, 50/1750, 62/1559, 100/1550, 500/900, 1,000/650, 5,000/300, 15,000/215, and 20,000/170. The high-illumination points were measured with a flashlight and fluctuate; repeat them with a stable source and lux meter before relying on precise lux regulation.
