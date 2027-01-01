# ESP32 Radio

A DIY ESP32 Wi-Fi internet radio with I2S DAC output, physical push-button controls, and full **Home Assistant** integration over **MQTT** (with MQTT Auto-Discovery and persistent NVS settings).

Originally based on pgiacalo's [ESP32 I2S WiFi Radio](https://github.com/pgiacalo/ESP32_I2S_WiFi_Radio/tree/main).

---

## :open_book: Features

- **Dual-Mode Operation (Wi-Fi Radio / Bluetooth Speaker):** Always boots in **Wi-Fi Radio Mode** on power-on (resuming the last selected radio channel saved in NVS) with offline voice prompts (*"Radio mode"*, *"Bluetooth mode"*, and *"One"*–*"Eight"* on channel change, stored in `PROGMEM`) and non-blocking Wi-Fi connect so the physical **Mode** button (GPIO 5) works immediately even without Wi-Fi. In Bluetooth Mode (`ESP32 Radio`), plays an ascending two-tone blip on connect and a descending blip on disconnect.
- **Internet Radio Streaming:** Supports HTTP/HTTPS MP3, AAC, and `.pls` streams via `ESP32-audioI2S`.
- **Home Assistant MQTT Auto-Discovery:** Automatically registers an **ESP32 Radio** device with:
  - **Controls:** Playback switch, Volume slider (`0–100%`), dynamic Station selector, Next/Previous Station buttons, **Bluetooth Mode** button, and one-off Custom Stream URL input.
  - **Configuration (saved in ESP32 NVS flash):** Initial boot volume and **8 customizable radio station slots** (`Name` + `URL`) editable straight from Home Assistant — survives power cycles with zero hardcoded stations in firmware.
  - **Diagnostics:** Wi-Fi RSSI (dBm), Free Heap (bytes), and MQTT LWT online/offline availability.
- **Unified Home Assistant Media Player:** Includes a ready-to-use package ([homeassistant/esp32_radio.yaml](homeassistant/esp32_radio.yaml)) exposing `media_player.esp32_radio` for HA's Media Control card, voice assistants, and schedule automations.
- **Physical Controls:** 4 debounced push buttons unified across both modes: `Vol− / Prev` (hold ≥600 ms), `Vol+ / Next` (hold ≥600 ms), `Play / Pause`, and `Mode` (Radio ↔ Bluetooth).
- **Dropout & Reconnect Hardening:** Tuned for non-PSRAM `ESP-WROOM-32` boards with a 36 KB RAM input buffer (plus BT controller RAM release in Radio Mode), Wi-Fi modem sleep disabled (`WiFi.setSleep(false)`), generous HTTP/SSL timeouts (`1.5s / 5s`), and an automatic exponential-backoff reconnect watchdog on EOF, Wi-Fi drops, or persistent slow streams.

---

## :computer: Hardware

### Tested Components
- **MCU:** ESP32 DevKit (`ESP-WROOM-32D`, 4 MB Flash, no PSRAM)
  > **Note:** If using an **ESP32-WROVER** (with PSRAM), avoid GPIO 16 & 17 for buttons as they are internally reserved for PSRAM.
- **Audio DAC:** External I2S DAC (e.g., PCM5102A or MAX98357A)
- **Buttons:** 4 momentary tactile switches wired between each GPIO and `GND` (internal pull-ups enabled)

### Pinout

| Function | ESP32 GPIO | Connection |
| :--- | :---: | :--- |
| I2S Data Out (`I2S_DOUT`) | `25` | DAC `DIN` |
| I2S Bit Clock (`I2S_BCLK`) | `26` | DAC `BCK` |
| I2S Word Select (`I2S_LRC`) | `27` | DAC `LCK` / `WS` |
| Volume Down / Prev (`VOL_DOWN_PIN`) | `4` | Button 1 → `GND` (short: Vol− · hold ≥600 ms: prev station / BT prev track) |
| Volume Up / Next (`VOL_UP_PIN`) | `16` | Button 2 → `GND` (short: Vol+ · hold ≥600 ms: next station / BT next track) |
| Play / Pause (`PLAY_PAUSE_PIN`) | `17` | Button 3 → `GND` (Play / Pause toggle in both modes) |
| Mode Toggle (`MODE_BTN_PIN`) | `5` | Button 4 → `GND` (switches Radio ↔ Bluetooth mode) |
| Status LED (`STATUS_LED_PIN`) | `2` | Onboard blue LED (blinks while connecting, solid when steady, off when idle) |

---

## :file_folder: Project Structure

```text
.
├── esp32-radio.ino                  # Main ESP32 firmware (I2S audio, buttons, NVS, MQTT)
├── src/
│   ├── config.example.h             # Template for Wi-Fi and MQTT credentials
│   ├── config.h                     # Local credentials (gitignored via src/.gitignore)
│   └── .gitignore
├── homeassistant/
│   ├── esp32_radio.yaml             # Optional HA package exposing media_player.esp32_radio
│   └── dashboard_card.yaml          # Ready-to-paste Lovelace card YAML
└── LICENSE
```

---

## :gear: Setup

### 1. Clone the repository

```bash
git clone https://github.com/dmitreiro/esp32-radio.git
cd esp32-radio
```

### 2. Install dependencies

Using `arduino-cli` (or the Arduino IDE Library / Board Manager):

- **Board core:** `esp32:esp32` v2.0.x (`2.0.17` tested — required for standalone legacy I2S in `ESP32-A2DP`)
- **Libraries:**
  - [ESP32-audioI2S](https://github.com/schreibfaul1/ESP32-audioI2S) (`Audio.h`) — install into your Arduino `libraries/` folder
  - [ESP32-A2DP](https://github.com/pschatzmann/ESP32-A2DP) (`BluetoothA2DPSink.h`) — `ARDUINO_LIBRARY_ENABLE_UNSAFE_INSTALL=true arduino-cli lib install --git-url https://github.com/pschatzmann/ESP32-A2DP.git`
  - `PubSubClient` — `arduino-cli lib install PubSubClient`
  - `ezButton` — `arduino-cli lib install ezButton`
  - Built-in ESP32 core libraries: `WiFi`, `Preferences`

### 3. Configure Wi-Fi and MQTT credentials

Copy `src/config.example.h` to `src/config.h` (which is gitignored) and fill in your Wi-Fi and MQTT broker details:

```bash
cp src/config.example.h src/config.h
```

```cpp
// src/config.h
const char* ssid = "YOUR_WIFI_SSID";
const char* password = "YOUR_WIFI_PASSWORD";

const char* mqtt_host = "192.168.1.100"; // IP or hostname of your Mosquitto broker
const int mqtt_port = 1883;
const char* mqtt_user = "mqttuser";
const char* mqtt_password = "YOUR_MQTT_PASSWORD";
```

*(Radio station names/URLs and initial boot volume are configured in Home Assistant and stored in the ESP32's NVS flash — they do not belong in `src/config.h`.)*

### 4. Compile and upload

> **Important:** Because both Wi-Fi audio and Classic Bluetooth A2DP are compiled into the binary (~1.95 MB), use the **`huge_app` (3 MB)** partition scheme. NVS stays at `0x9000`, so your saved stations and volume are preserved across flashes.

Check the connected serial port:
```bash
arduino-cli board list
```

Compile only:
```bash
arduino-cli compile --fqbn esp32:esp32:esp32:PartitionScheme=huge_app .
```

Compile and flash to the ESP32 (replace `/dev/ttyUSB0` if your port differs):
```bash
arduino-cli compile --upload -p /dev/ttyUSB0 --fqbn esp32:esp32:esp32:PartitionScheme=huge_app .
```

Monitor serial logs (`115200` baud):
```bash
arduino-cli monitor -p /dev/ttyUSB0 -c baudrate=115200
```

---

## :house: Home Assistant & MQTT Integration

### Prerequisites
1. An MQTT broker (e.g., **Eclipse Mosquitto** running in Docker on your Home Assistant server on port `1883`).
2. The **MQTT** integration enabled in Home Assistant (**Settings → Devices & Services → MQTT**).

### Auto-Discovered Device (Zero YAML)
Once the ESP32 boots and connects to your broker, **ESP32 Radio** appears automatically under **Settings → Devices & Services → MQTT → Devices**. From there you can set **Initial Volume** and **Station 1–8 Name & URL**; all settings persist in NVS flash across reboots.

### Optional: Unified `media_player.esp32_radio` & Dashboard Cards
Home Assistant MQTT Auto-Discovery does not natively create `media_player` entities. To also expose a standard `media_player.esp32_radio` entity:

1. Copy [homeassistant/esp32_radio.yaml](homeassistant/esp32_radio.yaml) to `<ha-config>/packages/esp32_radio.yaml`.
2. Enable packages in `<ha-config>/configuration.yaml`:
   ```yaml
   homeassistant:
     packages: !include_dir_named packages
   ```
3. Restart Home Assistant (**Developer Tools → YAML → Check Configuration → Restart**).
4. *(Optional)* Add a **Manual** Lovelace card to your dashboard using [homeassistant/dashboard_card.yaml](homeassistant/dashboard_card.yaml).

### MQTT Topics Reference

| Topic | Direction | Payload / Description |
| :--- | :---: | :--- |
| `esp32_radio/availability` | ESP32 → Broker | `online` / `offline` (LWT, retained) |
| `esp32_radio/state` | ESP32 → Broker | Retained JSON (`playing`, `state`, `volume`, `volume_level`, `initial_volume`, `channel`, `station`, `stations`, `stream`, `ip`, `rssi`, `free_heap`) |
| `esp32_radio/cmd/playback` | HA → ESP32 | `play`, `stop`, `toggle`, `next`, `prev` |
| `esp32_radio/cmd/volume` | HA → ESP32 | Integer `0`–`100` |
| `esp32_radio/cmd/station` | HA → ESP32 | Configured station name (or `1`–`8` / `radio1`–`radio8`) |
| `esp32_radio/cmd/stream` | HA → ESP32 | Custom stream URL (`http://...` / `https://...`) |
| `esp32_radio/cmd/mode` | HA → ESP32 | `bluetooth` / `bt` / `toggle` (reboots into Bluetooth speaker mode) |
| `esp32_radio/cmd/config/initial_volume` | HA → ESP32 | Integer `0`–`100` (saved to NVS) |
| `esp32_radio/cmd/config/station/<1-8>/name` | HA → ESP32 | Station display name (saved to NVS, updates dropdown) |
| `esp32_radio/cmd/config/station/<1-8>/url` | HA → ESP32 | Station stream URL (saved to NVS) |
| `esp32_radio/config/...` | ESP32 → Broker | Retained mirror of persisted NVS configuration values |

---

## :balance_scale: License

This project is licensed under the MIT License, which allows anyone to use, modify, and distribute this software for free, as long as the original copyright and license notice are included. See the [LICENSE](LICENSE) file for more details.
