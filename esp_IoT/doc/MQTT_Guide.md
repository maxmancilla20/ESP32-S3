# 🌱 GreenHouse ESP32-C3 · MQTT Guide

**How to bring up and test the local MQTT server**

![MQTT architecture](MQTT_Architecture.svg)

> 📁 Keep `MQTT_Architecture.svg` in the same folder as this guide so the image renders.
> In VS Code, open the preview with `Ctrl+Shift+V`.

---

## 📑 Contents

1. [How it works](#1--how-it-works)
2. [What you need](#2--what-you-need)
3. [Step-by-step setup](#3--step-by-step-setup)
4. [The JSON message](#4--the-json-message)
5. [Dashboard panels (IoT MQTT Panel)](#5--dashboard-panels-iot-mqtt-panel)
6. [Test guide](#6--test-guide)
7. [Troubleshooting](#7--troubleshooting)
8. [Security](#8--security)

---

## 1. 🧠 How it works

The ESP32-C3 does **two jobs at the same time**:

| 🌿 Greenhouse control | 📡 MQTT server |
|---|---|
| Sensors, pump, light and fan | Runs a **Mosquitto broker** inside the ESP itself |
| Always wins (priority 5) | Network tasks run at lower priority (4) and never delay the control |
| Works **even without Wi-Fi** | Publishes a JSON snapshot of the whole state **every 2 s** |

No Raspberry Pi or Internet is required: your phone connects **directly to the ESP** through your router.

### ⏱️ Boot sequence

```text
 🔌 Power on
   │
   ├─► 1. Greenhouse control starts (always, with or without network)
   │
   ├─► 2. mqtt_server_start() validates the configuration
   │        └─ ❌ missing SSID or MQTT user/password?  →  log "MQTT server disabled"
   │                                                    (the greenhouse keeps running)
   │
   ├─► 3. 📶 Joins 2.4 GHz Wi-Fi (TX power capped) ...  log: Wi-Fi connected, broker host IP: 192.168.x.x
   ├─► 4. 🕒 SNTP sets the real time .................  log: SNTP started (pool.ntp.org)
   ├─► 5. 🟠 Mosquitto starts listening on port 1883 ..  log: mosquitto ... running
   ├─► 6. ⏳ The driver waits until port 1883 accepts connections
   ├─► 7. 🔵 Internal client connects (MQTT 3.1.1) ....  log: Telemetry client connected to local broker
   └─► 8. 📤 Every 2 s the JSON is published (retained)  ──►  📱 your MQTT app receives it
```

> 💡 **Why an "internal client"?** A broker only forwards messages. To *publish*, the ESP connects to
> itself (127.0.0.1) as one more client and sends the JSON to the broker, which delivers it to every
> subscriber (phone, PC…).

> 💡 **Retained** means the broker keeps the last message. As soon as you subscribe you get the current
> state without waiting 2 s.

> ⚠️ For now it is **read-only**: MQTT lets you *see* the greenhouse, but there are no command topics yet.

---

## 2. 🧰 What you need

- [ ] **ESP32-C3 SuperMini** board (4 MB flash) with the greenhouse hardware
- [ ] A **2.4 GHz** Wi-Fi network (the C3 **cannot** join 5 GHz networks)
- [ ] VS Code with the **ESP-IDF** extension (v5.5.x)
- [ ] Code from branch `espc3mini_greenhouse_mqtt` (includes `drivers/mqtt_server/`)
- [ ] A phone on the **same network** as the ESP with an MQTT app: **IoT MQTT Panel** (dashboards) or **MyMQTT**
- [ ] *(Optional)* A PC with **MQTT Explorer** or `mosquitto_sub`

---

## 3. 🚀 Step-by-step setup

### Step 1 · Check the files

```text
esp_IoT/
├── sdkconfig.defaults              ◄── esp32c3 target, 4 MB flash, large partition, 16 sockets
├── main/
│   ├── main.c
│   ├── CMakeLists.txt              ◄── REQUIRES ... mqtt_server ...
│   └── Kconfig.projbuild           ◄── "Greenhouse Network" menu
└── drivers/
    └── mqtt_server/
        ├── CMakeLists.txt
        ├── inc/mqtt_server.h
        └── src/mqtt_server.c
```

### Step 2 · Regenerate `sdkconfig` (⚠️ required the first time)

`sdkconfig.defaults` is **only applied when a new `sdkconfig` is created**. If you keep an old one the
build fails on size (`app partition is too small ... overflow 0x16720`).

| # | In VS Code (`Ctrl+Shift+P`) | What it does |
|:-:|---|---|
| 1 | **ESP-IDF: Set Espressif Device Target** → `esp32c3` → *ESP32-C3 chip (via builtin USB-JTAG)* | Cleans `build/` and creates a fresh `sdkconfig` from the defaults |
| 2 | If it was not regenerated: delete `esp_IoT/sdkconfig` and `esp_IoT/build/` manually and repeat 1 | — |

> ℹ️ New project options (such as *Wi-Fi max TX power*) take their default value automatically, even
> with an existing `sdkconfig`. Only the flash/partition/socket defaults need the regeneration.

### Step 3 · Configure the **Greenhouse Network** menu

`Ctrl+Shift+P` → **ESP-IDF: SDK Configuration Editor (menuconfig)** → search *Greenhouse Network*

| Field | Value | Example |
|---|---|---|
| 📶 2.4 GHz Wi-Fi SSID | Your Wi-Fi network name | `MyHome_2G` |
| 🔑 Wi-Fi password | Wi-Fi password | `********` |
| 📡 Wi-Fi max TX power (0.25 dBm units) | `34` = 8.5 dBm (recommended for the SuperMini); `0` = driver maximum | `34` |
| 👤 MQTT username | User for the apps | `greenhouse` |
| 🔒 MQTT password | MQTT password (**required**) | `*********` |
| 🔌 Local MQTT broker port | Broker port | `1883` |
| 🏷️ Telemetry topic | Topic the ESP publishes to | `greenhouse/esp32c3/telemetry` |
| 🕒 POSIX time zone | Time zone | `CST6` (Mexico central time) |

Also confirm these two options (they should come from the defaults):

| Section | Option | Correct value |
|---|---|---|
| Serial flasher config | Flash size | ✅ **4 MB** |
| Partition Table | Partition Table | ✅ **Single factory app (large), no OTA** |

Click **Save** when done.

> 🔐 Passwords are stored in `sdkconfig`, which is in `.gitignore`, so they are **never committed**.
> Configure them on every computer you build on.

### Step 4 · Build, flash and monitor

| # | Command (`Ctrl+Shift+P`) | Notes |
|:-:|---|---|
| 1 | **ESP-IDF: Select Port to Use** | Pick the SuperMini COM port |
| 2 | **ESP-IDF: Full Clean Project** | First time only, or after changing the partition table |
| 3 | **ESP-IDF: Build your Project** | Check the size message below |
| 4 | **ESP-IDF: Flash your Project** | **UART** method |
| 5 | **ESP-IDF: Monitor Device** | To see the logs |

> 🔥 Shortcut: **ESP-IDF: Build, Flash and Start a Monitor on your Device** (flame icon in the status bar).

✅ A good build ends with something like:

```text
Binary size 0x10xxxx bytes. Smallest app partition is 0x180000 bytes. 0x6xxxx bytes (2x%) free.
```

❌ If it says `Smallest app partition is 0x100000`, the partition did not change: go back to **Step 2**.

> 🔧 If the port does not show up: hold **BOOT**, plug the USB cable, release BOOT.

### Step 5 · Check the log

You should see these lines, roughly in this order, **without errors in between**:

```text
I (xxxx) mqtt_server: Wi-Fi connected, broker host IP: 192.168.1.50   ◄── 📝 write down this IP
I (xxxx) mqtt_server: SNTP started (pool.ntp.org)
         mosquitto ... running
I (xxxx) mqtt_server: MQTT client 'greenhouse-telemetry' connected
I (xxxx) mqtt_server: Telemetry client connected to local broker
```

> ℹ️ Mosquitto may print one `Client <unknown> closed its connection` line: that is the driver's
> port probe (step 6 of the boot sequence) and is expected.

### Step 6 · Check the display

```text
┌────────────────────────────────────────┐
│ 📶 (no red slash)           28/11 22:05 │  ◄── real time from SNTP
│  SUELO   HUMEDAD   LUZ     TEMP          │
│  42%     60%       1.2K    24.5°         │
│  ...                                     │
│ ┌────────────────────────────────────┐ │
│ │         OK 192.168.1.50            │ │  ◄── green banner with the broker IP
│ └────────────────────────────────────┘ │
└────────────────────────────────────────┘
```

> ℹ️ When there is an alert (low water, sensor error, pump locked…) the banner shows the alert instead
> of the IP. The IP is always in the log.

> 💡 Recommended: **reserve the ESP's IP** in your router (static DHCP lease) so it never changes.

### Step 7 · Connect the phone app 📱

**A) Broker connection** (IoT MQTT Panel: *Add connection* · MyMQTT: ☰ → *Settings*):

| Field | Value |
|---|---|
| Broker / Host | The IP on the display, e.g. `192.168.1.50` |
| Port | `1883` |
| Protocol | `TCP` |
| Username | The menuconfig user, e.g. `greenhouse` |
| Password | The menuconfig MQTT password |
| Client ID | Anything unique, **but not** `greenhouse-telemetry` (that one belongs to the ESP) |
| SSL / TLS | ❌ **Off** |
| MQTT version | 3.1.1 (5 also works) |

**B) Quick check:** add a **Text Log** panel with topic `#` and *Payload is JSON data* **off**. The full
JSON must appear **immediately** (retained) and then **every ~2 s**.

**C) Build your dashboard:** see [section 5](#5--dashboard-panels-iot-mqtt-panel).

### Step 8 · *(Optional)* From a PC 💻

**MQTT Explorer** (Windows/Mac/Linux): *New connection* → Protocol `mqtt://` → Host = IP → Port `1883`
→ user/password → *Encryption* **off** → **Connect**. Open the tree `greenhouse > esp32c3 > telemetry`.

**Command line** (with Mosquitto installed on the PC):

```bash
mosquitto_sub -h 192.168.1.50 -p 1883 -u greenhouse -P "greenhouse123" -t "greenhouse/#" -v
```

---

## 4. 📦 The JSON message

Topic: `greenhouse/esp32c3/telemetry` · every 2 s · QoS 0 · retained

```json
{
  "temperature_c": 24.5,   "humidity_pct": 60.0,   "dht_valid": true,
  "soil_pct": 42,          "soil_valid": true,
  "light_lux": 1200,       "light_valid": true,    "light_over_range": false,
  "light_pct": 95,         "light_enough": false,
  "water_low": false,
  "fan_on": false,         "pump_on": false,
  "pump_locked": false,    "pump_lockout": false
}
```

> The ESP sends the JSON on a single line; it is formatted here for readability.

| Field | Meaning | |
|---|---|:-:|
| `temperature_c` / `humidity_pct` | DHT11 air temperature (°C) and humidity (%) | 🌡️💨 |
| `dht_valid` | `false` after 3 consecutive failed DHT11 reads | ⚠️ |
| `soil_pct` / `soil_valid` | Soil moisture (%) and whether the sensor responds | 🪴 |
| `light_lux` | Estimated light (lux); `30000` when over range | ☀️ |
| `light_over_range` | `true` = more than 30 000 lux (display shows `30K+`) | 🔆 |
| `light_pct` | Grow-lamp PWM (0–100 %) | 💡 |
| `light_enough` | `true` = enough natural light, lamp off (`LUZ SUFICIENTE`) | 🌤️ |
| `water_low` | `true` = float switch reports low level | 🚱 |
| `fan_on` / `pump_on` | Actual fan and pump state | 🌀🚿 |
| `pump_locked` | Pump blocked **by low water** (released automatically when water returns) | 🔒 |
| `pump_lockout` | Pump blocked **after 3 failed attempts** (released with **BOOT**) | ⛔ |

---

## 5. 📊 Dashboard panels (IoT MQTT Panel)

Every panel uses the same settings; only the JSON path changes:

| Setting | Value |
|---|---|
| **Topic** | `greenhouse/esp32c3/telemetry` (exactly; watch out for auto-capitalization and trailing spaces) |
| **Payload is JSON data** | ✅ **On** |
| **JSON path** | From the table below |
| **QoS** | `0` |

| JSON path | Type | Suggested panel | Settings |
|---|---|---|---|
| `$.temperature_c` | number | Gauge / Line graph | 0–50 °C |
| `$.humidity_pct` | number | Gauge / Line graph | 0–100 % |
| `$.dht_valid` | bool | LED indicator | On `true` (green) |
| `$.soil_pct` | number | Gauge / Progress | 0–100 % |
| `$.soil_valid` | bool | LED indicator | On `true` |
| `$.light_lux` | number | Gauge | 0–30000 lux |
| `$.light_valid` | bool | LED indicator | On `true` |
| `$.light_over_range` | bool | LED indicator | On `true` = above 30k lux |
| `$.light_pct` | number | Progress | 0–100 % (lamp PWM) |
| `$.light_enough` | bool | LED indicator | On `true` = enough light |
| `$.water_low` | bool | LED indicator | On `true` (red) = tank low |
| `$.fan_on` | bool | LED indicator | On `true` |
| `$.pump_on` | bool | LED indicator | On `true` |
| `$.pump_locked` | bool | LED indicator | On `true` (red) = pump blocked |
| `$.pump_lockout` | bool | LED indicator | On `true` (orange) = pump lockout |

For LED indicators: **Payload On** = `true`, **Payload Off** = `false` (lowercase, no quotes).

> ⚠️ Button, Switch, Slider and Text Input panels *publish*; the ESP does not subscribe to any topic
> yet, so they have no effect.

---

## 6. 🧪 Test guide

Tick each test as you complete it.

### 6.1 Boot

| ✓ | Test | Expected result |
|:-:|---|---|
| ☐ | Power on with Wi-Fi configured | Log `Wi-Fi connected, broker host IP: …` |
| ☐ | Wait ~10 s | Log `Telemetry client connected to local broker`, no `transport_base` / `Telemetry client error` lines |
| ☐ | Look at the display | Wi-Fi icon without slash, `OK <IP>` banner, real time |

### 6.2 Reception in the app

| ✓ | Test | Expected result |
|:-:|---|---|
| ☐ | Subscribe from the app | One message arrives **immediately** (retained) |
| ☐ | Wait 10 s | ~5 messages (one every 2 s) |
| ☐ | Check the serial monitor | Log `MQTT client '<app id>' connected` |
| ☐ | Connect the PC as well | **Both** receive the same messages |

### 6.3 Data follows reality

| ✓ | Action | Field that must change |
|:-:|---|---|
| ☐ | 🖐️ Cover the light sensor | `light_lux` ↓ and `light_pct` ↑ up to 100 |
| ☐ | 🔦 Lamp very close to the sensor | `light_over_range: true`; then `light_enough: true` and `light_pct: 0` |
| ☐ | 🪴 Pull the soil sensor out of the soil | `soil_pct` ↓; with water available → `pump_on: true` |
| ☐ | 🚱 Lower / open the float switch | `water_low: true`, `pump_locked: true` |
| ☐ | 😮‍💨 Breathe on the DHT11 | `humidity_pct` ↑; above 75 % → `fan_on: true` |
| ☐ | 🔌 Unplug the DHT11 | After ~6 s → `dht_valid: false` |

### 6.4 Failures and recovery

| ✓ | Test | Expected result |
|:-:|---|---|
| ☐ | Wrong MQTT password in the app | App rejected; log `Rejected MQTT client … bad credentials` |
| ☐ | Empty SSID in menuconfig | Log `MQTT server disabled (ESP_ERR_INVALID_ARG)…`; **the greenhouse keeps running** |
| ☐ | 📴 Switch the router off | Log `Wi-Fi disconnected (reason N); reconnecting`; slashed icon; `SISTEMA OK` banner; **pump and light keep working** |
| ☐ | 📶 Switch the router back on | Reconnects by itself; IP and app messages return |
| ☐ | Reset the ESP with the app open | The app reconnects and receives again |

### 6.5 Stability

| ✓ | Test | Expected result |
|:-:|---|---|
| ☐ | 2–3 clients at the same time | All receive (each client uses ~4 KB RAM; keep the count low) |
| ☐ | Leave it running for hours | No resets in the monitor (no `rst:` or `Guru Meditation`) |
| ☐ | After hours | Time still correct and the light photoperiod (06:00–22:00) works |

---

## 7. 🛠️ Troubleshooting

### Build

| Symptom | Cause | Fix |
|---|---|---|
| `app partition is too small … overflow 0x…` | Old `sdkconfig` with the 1 MB partition | **Step 2**: regenerate `sdkconfig` or select the *large* partition |
| `Failed to resolve component 'mqtt_server'` | `drivers/mqtt_server/` is missing | Copy it and run **Full Clean** |
| `mosquitto` not found | Managed components not downloaded | **Full Clean** + **Build** (downloaded automatically) |

### Wi-Fi (`reason` number in the log)

| `reason` | Probable meaning | Fix |
|:-:|---|---|
| **2 / 205** | Auth expired / connection failed: weak or distorted RF (typical on the SuperMini) | Keep *Wi-Fi max TX power* at `34`; move closer to the router; use a good 5 V supply; a 31 mm wire antenna helps |
| **201** | Network not found | Wrong SSID or 5 GHz-only network |
| **202 / 15 / 204** | Authentication / handshake failure | Wrong Wi-Fi password; use WPA2-Personal (avoid WPA3-only) |
| **8** | The ESP left / was disconnected | Normally recovers by itself |

### MQTT

| Symptom | Check |
|---|---|
| `Please first enable MQTT protocol 5 feature in menuconfig` | Old driver code: the internal client must use `MQTT_PROTOCOL_V_3_1_1` (current version) |
| `transport_base: Failed to open a new connection: 32772` at boot | Old driver code that started the client before the broker; current version waits for the port |
| App cannot connect but the ESP has an IP | ① Phone on the same network (not guest) ② Correct IP ③ SSL **off** ④ Port 1883 |
| Connected but no data | Topic must match exactly (or use `#`); check the **Text Log** test in Step 7B |
| Text Log works but a gauge stays empty | JSON path typo (must start with `$.`) or *Payload is JSON data* off |
| ESP keeps logging `Telemetry client disconnected` after an app connects | The app is using Client ID `greenhouse-telemetry`; change it |
| `Rejected MQTT client` in the log | User or password differ from menuconfig |
| `MQTT server disabled` | SSID or MQTT user/password missing in **Greenhouse Network** |
| IP changes every boot | Reserve the IP in the router (static DHCP) |
| Wrong time | Check `POSIX time zone` (`CST6` = Mexico central time) |

---

## 8. 🔐 Security

- 🏠 The connection is **not encrypted** (no TLS). Use it **only inside your local network**.
- 🚫 **Do not forward port 1883** on the router to the Internet.
- 🔑 Use an MQTT password different from your Wi-Fi password.
- 📵 For remote access, add a bridge to a cloud broker or a VPN later (or move the broker to a Raspberry Pi with Home Assistant).
