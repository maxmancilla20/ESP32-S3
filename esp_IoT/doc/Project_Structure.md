# Project Structure and Drivers

This document describes the ESP-IDF application structure and the GPIO assignments for the ESP32-C3 SuperMini.

![ESP32-C3 SuperMini pinout](ESP32-C3-pinout.png)

## High-level structure

```text
esp_IoT/
├── CMakeLists.txt                 # Project build setup and component search paths
├── dependencies.lock              # Resolved ESP-IDF component versions
├── sdkconfig                      # ESP-IDF project configuration
├── sdkconfig.defaults             # esp32c3 target, 4 MB flash, large app partition, lwIP sockets
├── doc/
│   ├── Project_Structure.md       # This document
│   ├── MQTT_Guide.md              # MQTT setup, dashboard panels, tests and troubleshooting
│   └── MQTT_Architecture.svg      # Diagram used by MQTT_Guide.md
├── main/
│   ├── main.c                     # Application startup and FreeRTOS tasks
│   ├── CMakeLists.txt             # Registers main.c and its driver dependencies
│   ├── Kconfig.projbuild          # Greenhouse Network menuconfig options
│   └── idf_component.yml          # Managed component requirements
├── drivers/                       # Project-specific hardware drivers
│   ├── board_config/              # Shared ESP32-C3 SuperMini GPIO assignments
│   ├── bmp180/
│   ├── buzzer/
│   ├── ir_nec/
│   ├── mqtt_server/               # Wi-Fi, SNTP, local Mosquitto broker and telemetry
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

1. Initializes the outputs (all off), the float switch and BOOT button inputs, and the ST7735 TFT. If the display fails to initialize, the control loop keeps running without it.
2. Every 500 ms the sensor task averages 20 ADC samples of the light sensor (GPIO 0, spread over 20 ms to cancel 100/120 Hz lamp flicker) and eight of the soil sensor (GPIO 1), reads the float switch (GPIO 3) and the BOOT button (GPIO 9), runs the pump and light control, and logs the raw ADC values every 5 s for calibration.
3. Every 2,000 ms the DHT11 task reads GPIO 20 and runs the fan control. The last valid reading is kept until 3 consecutive reads fail.
4. Both sensor tasks build an `st7735_dashboard_t` (`display_refresh_locked()`) and redraw the dashboard while holding the readings mutex. The actuator tiles show the real fan, light (duty %), pump, and float-switch states; the Wi-Fi icon reflects the station connection. The status banner shows, in priority order: low water, soil-sensor error, pump locked, DHT11 error, light-sensor error, `LUZ SUFICIENTE` (grow light off because ambient light is enough), or `SISTEMA OK`.
5. `main.c` calls `mqtt_server_start()` (`drivers/mqtt_server/`) with the **Greenhouse Network** values and a callback that copies the readings under the mutex; a configuration error is logged and the greenhouse keeps running without network. After connecting to 2.4 GHz Wi-Fi (power save disabled so the broker answers immediately; TX power capped by `GREENHOUSE_WIFI_MAX_TX_POWER`, default 8.5 dBm, because SuperMini boards drop the link with reasons 2/205 at full power), the ESP32-C3 starts SNTP (`pool.ntp.org`, time zone `GREENHOUSE_TIMEZONE`, default `CST6`), the Espressif Mosquitto broker on TCP port 1883, and, once the broker port accepts connections, a local MQTT 3.1.1 client that publishes a retained JSON telemetry snapshot every 2 s to `greenhouse/esp32c3/telemetry`. The broker task runs below the control tasks' priority, so network traffic cannot delay the pump or light control. While Wi-Fi is connected and there are no alerts, the banner shows `OK <IP>` (the address to use in MQTT apps). The device currently has no MQTT command subscription, so MQTT cannot operate the actuators. Once SNTP sets the clock the dashboard shows the local time and the 06:00-22:00 light photoperiod becomes active.

Configure the Wi-Fi SSID/password and MQTT username/password under **Greenhouse Network** in `idf.py menuconfig`; these values are stored in the ignored local `sdkconfig`. `sdkconfig.defaults` selects the `esp32c3` target, 4 MB flash, the large single-app partition (the Wi-Fi + MQTT + broker image does not fit the default 1 MB partition), and 16 lwIP sockets; these defaults only apply when `sdkconfig` is created, so delete an existing `sdkconfig` (or set the same options in `menuconfig`) after updating. In MyMQTT, connect to the IP shown on the display banner (also logged as `broker host IP`) on port `1883` with the configured username/password, select MQTT 3.1.1 (MQTT 5 also works), leave SSL/TLS disabled for this LAN-only setup, and subscribe to `greenhouse/esp32c3/telemetry`. Reserve the ESP32's DHCP address in the router if you want the host IP to remain stable. Do not forward port 1883 to the Internet. The step-by-step setup, dashboard JSON paths, test checklist and troubleshooting are in [MQTT_Guide.md](MQTT_Guide.md).

Runtime errors (PWM updates, display refresh) are logged instead of rebooting the controller. All thresholds are `#define`s at the top of `main.c`.

### Control logic

| Output | Behavior |
|---|---|
| **Fan** (GPIO 5) | On at humidity >= 75%, off at <= 65%, keeps its state in between. Forced off after 3 consecutive DHT11 failures (about 6 s). |
| **Pump** (GPIO 7) | Starts when soil < 35% and water is sufficient; stops at >= 55%. Each run is limited to 10 s; if the soil has not reached 55%, it waits 5 min for the water to soak in and retries. After 3 runs without reaching 55% it locks (`BLOQ` / `BOMBA BLOQUEADA`) until the BOOT button is pressed or the soil reaches 55%. Low water or a soil-sensor error stop it immediately and start a soak period without counting a run. |
| **Light** (GPIO 10) | Duty linear in the filtered lux: 100% at <= 5,000 lux, 50% at 17,500 lux, 0% at >= 30,000 lux. The raw ADC is low-pass filtered (25% per sample) before converting to lux, so over-range readings (clamped at 30,000 lux) do not bias the average. Hysteresis: when the computed duty falls below 15% (about 26,250 lux) the light switches fully OFF (`Enough light` log, `LUZ SUFICIENTE` banner) and only restarts when the duty reaches 25% (about 23,750 lux). The duty ramps at most 5% per 500 ms (0-100% in 10 s), which damps the loop formed when the lamp shines on its own sensor. The log reports when the output reaches OFF or 100% and when it leaves those states. Once SNTP sets the clock the light is off outside the 06:00-22:00 photoperiod; without a valid clock it follows the lux only. |
| **Water level** (GPIO 3) | Low water is applied immediately; returning to OK requires 4 consecutive readings (2 s). |

The BMP180, OLED, NEC transceiver, buzzer, and RGB LED drivers are not started by this board configuration; their previous pin assignments are not used.

## Local drivers

| Driver | Location | What it does | GPIO / interface |
|---|---|---|---|
| **Board GPIO map** | `drivers/board_config/inc/board_pins.h` | Central pin assignments for the ESP32-C3 SuperMini wiring. | GPIO assignments are listed below. |
| **MQTT server** | `drivers/mqtt_server/` | `mqtt_server_start()` initializes NVS and Wi-Fi STA (power save off, automatic reconnect), starts SNTP, runs the Espressif Mosquitto broker on `0.0.0.0:<port>` with username/password authentication, and publishes a retained JSON snapshot (filled by the application's callback) through a local MQTT 3.1.1 client started after the broker port is listening. `mqtt_server_get_wifi_ip()` returns the station IP for the dashboard banner. | Wi-Fi 2.4 GHz; MQTT TCP port 1883 by default. |
| **DHT11** | External `esp-idf-lib/components/dht` component | Reads temperature and humidity. | Single-wire data: GPIO 20. |
| **ST7735 display** | `drivers/st7735_display/` | Renders a landscape 160x128 dashboard (`st7735_display_show_dashboard()`): header with WiFi icon (red slash when offline) and date/time (uptime until the system clock is set, e.g. by SNTP), four sensor cards (soil, humidity, lux, temperature) with progress bars, an actuator panel (fan ON/OFF, light OFF/NN%/ON, pump ON/OFF/BLOQ, water tank OK/BAJO/N/D), and a status banner. Colors use RGB element order. If the image appears mirrored or upside down, adjust `LCD_MIRROR_X`/`LCD_MIRROR_Y` in `st7735_display.c`. | `A0` GPIO 8, `SDA` GPIO 6, `SCK` GPIO 4. `RESET` tied to 3.3 V (software reset), `CS` tied to GND. TFT `LED` backlight is not assigned to an MCU GPIO. |
| **Soil sensor** | `main/main.c` | FC-28 resistive probe with LM393 module (analog output). The ADC value rises as the soil dries, so the percentage is `(SOIL_ADC_DRY - adc) / (SOIL_ADC_DRY - SOIL_ADC_WET)`. The provisional values (dry 4095, wet 1500) must be calibrated with the `Soil sensor: ADC=...` log line in dry and saturated soil. | Analog output (`AO`): GPIO 1, ADC1. |
| **Light sensor** | `main/main.c` | Averages 20 ADC samples taken 1 ms apart and estimates lux using piecewise linear interpolation across calibration points from 9 to 30,000 lux. Readings beyond the last point are over range: the dashboard shows `30K+` with a full bar. High-range readings were collected with a flashlight and are approximate. | Analog output (`AO`/`AOUT`) on GPIO 0, ADC1. |
| **Water-level switch** | `main/main.c` | Closed to GND = sufficient water; open (HIGH through the internal pull-up) = low water, which blocks the pump. A disconnected switch therefore reads as low water. | Digital input: GPIO 3 (internal pull-up). |
| **BOOT button** | `main/main.c` | On-board button, read at runtime to clear the pump lock. | GPIO 9 (active low). |
| **Fan** | `main/main.c` | 20 kHz PWM, fully on or off (see control logic). | PWM: GPIO 5. |
| **Light output** | `main/main.c` | 20 kHz PWM, 0-100% (see control logic). | PWM: GPIO 10. |
| **Pump** | `main/main.c` | 20 kHz PWM at 100% (see control logic). | PWM: GPIO 7. |
| **UART console** | ESP-IDF UART0 | Application logs and ROM bootloader flashing use the USB-UART bridge. | TX GPIO 21. RX GPIO 20 is repurposed for DHT11 after application startup. |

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
<span style="color: red">GPIO7  Pump PWM</span> -----------| ESP32-C3   |----------- (power) 3.3V
<span style="color: red">GPIO8  TFT A0</span>  ------------| SuperMini  |----------- <span style="color: red">GPIO4  TFT SCK</span>
<span style="color: green">GPIO9  BOOT button</span> -------|            |----------- <span style="color: red">GPIO3  Water float</span>
<span style="color: red">GPIO10 Light PWM</span>-----------|            |----------- <span style="color: green">GPIO2  FREE (strapping)</span>
<span style="color: red">GPIO20 DHT11 / UART0 RX</span> ---|            |----------- <span style="color: red">GPIO1  Soil ADC</span>
<span style="color: red">GPIO21 UART0 TX LOGS</span> ------|            |----------- <span style="color: red">GPIO0  Light ADC</span>
                           +------------+
</pre>

The pump and float switch were moved off the strapping pins: GPIO 3 (float
switch) and GPIO 7 (pump) were freed by tying the TFT `RESET` pin to 3.3 V
and the TFT `CS` pin to GND. GPIO 9 is left to the on-board BOOT button, which
the firmware reads at runtime to clear the pump lock, and GPIO 2 is free.
GPIO 2, GPIO 8, and GPIO 9 are strapping pins: nothing external may pull them
low during reset. On the board pinout, GPIO 8/9 also have alternate I2C labels
SDA/SCL, but those alternate functions are not used here. The TFT connector's
`SDA` pin is a separate signal connected to GPIO 6 and is SPI data, not I2C.

GPIO 20 is the DHT11 data pin and UART0 RX. The application reconfigures
GPIO 20 for the DHT11 after startup, so UART0 input/console commands are not
available while the sensor task is active; serial output remains on GPIO 21.
The float switch must connect GPIO 3 to GND when water is sufficient. Connect
the light module's analog output (`AO`/`AOUT`) to GPIO 0 and the FC-28
module's analog output (`AO`) to GPIO 1. Power the FC-28 module from 3.3 V so
that `AO` never exceeds 3.3 V. Use a shared ground. Lux is estimated with
piecewise linear interpolation from measured points (see below). This is an
approximate, module-specific calibration, not a traceable lux measurement;
LDR response is nonlinear, so collect additional reference points or use a
calibrated digital lux sensor for reliable readings. Values outside the
measured range are clamped to the nearest point.

### TFT wiring by the labels on its connector

Use the actual labels printed on the TFT. `SDA` is the TFT's SPI data input;
the display driver calls that signal MOSI internally. Likewise, the TFT's
`A0` pin is the data/command select signal called DC in the driver. Neither
label means this display is connected over I2C.

| TFT pin label | Connect to | Meaning in the project |
|---|---:|---|
| `SCK` | GPIO 4 | SPI clock (`LCD_GPIO_SCLK`) |
| `SDA` | GPIO 6 | SPI data to TFT / MOSI (`LCD_GPIO_MOSI`) |
| `A0` | GPIO 8 | Data/command select / DC (`LCD_GPIO_DC`) |
| `RESET` | 3.3 V (directly, or to `EN` through an RC) | Not an MCU GPIO; the driver sends a software reset (`SWRESET`) |
| `CS` | GND | Always selected; the TFT is the only device on the SPI bus |
| `LED` | 3.3 V supply, if supported by the TFT module | Backlight power; not an MCU GPIO |

This table intentionally omits the TFT's power pins (`GND` and `VCC`). With
`CS` permanently low, the TFT cannot resynchronize its SPI byte boundary on
its own: if the ESP32 is reset in the middle of a transfer (e.g. a panic or
watchdog reset) and the image is corrupted afterwards, power-cycle the board.
**Important:** the TFT's `LED` pin is currently disconnected, so the
backlight stays off even though the firmware initializes the display. Connect
`LED` to the backlight supply specified for your TFT module (commonly 3.3 V
for a 3.3 V breakout). Do not connect it to an ESP32 GPIO, and do not use 5 V
unless the module documentation explicitly allows it. Check whether the
module includes a backlight current-limiting resistor before wiring it.

## Pin and voltage notes

- GPIO 2, GPIO 8, and GPIO 9 are strapping pins on the ESP32-C3 and must not be pulled low during reset. GPIO 2 is free; GPIO 8 drives the TFT `A0`; GPIO 9 is the on-board BOOT button.
- Use the board's 3.3 V logic for GPIO signals. The 5 V and GND connections shown are power connections, not GPIO signals.
- The TFT `LED` backlight requires a separate supply; follow the TFT module's voltage and current-limiting requirements.
- Do not drive the pump, fan, or lamp directly from an ESP32 GPIO; use suitable power drivers and a shared ground. Add a gate pull-down (e.g. 10 kΩ) on the pump MOSFET so that the pump stays off while the ESP32 is resetting or unpowered.
- The FC-28 probe corrodes when it is powered continuously; replace it when the readings drift, or power it only while measuring if a spare GPIO becomes available.
- The light-sensor interpolation uses measured approximate pairs (lux/ADC): 9/2878, 24/2336, 50/1750, 62/1559, 100/1550, 500/900, 1,000/650, 5,000/300, 15,000/215, and 20,000/170, plus 30,000/122, which is extrapolated from the LDR power law of the last segment. The high-illumination points were measured with a flashlight and fluctuate; repeat them with a stable source and lux meter before relying on precise lux regulation, and replace the 30,000-lux point with the ADC value logged at that illuminance. Shield the light sensor from the grow lamp where possible.
