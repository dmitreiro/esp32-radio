#include <Arduino.h>
#include <math.h>
#include <WiFi.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <Audio.h>
#include <BluetoothA2DPSink.h>
#include <driver/i2s.h>
#include <esp_bt.h>
#include <esp_system.h>
#include <ezButton.h>
#include "src/config.h"
#include "src/voice_prompts.h"

// network hostname, Bluetooth name, & MQTT topics
#define HOSTNAME                     "esp32-radio"
#define BT_DEVICE_NAME               "ESP32 Radio"
#define MQTT_BASE_TOPIC              "esp32_radio"
#define MQTT_AVAIL_TOPIC             MQTT_BASE_TOPIC "/availability"
#define MQTT_STATE_TOPIC             MQTT_BASE_TOPIC "/state"
#define MQTT_CMD_PLAYBACK_TOPIC      MQTT_BASE_TOPIC "/cmd/playback"
#define MQTT_CMD_VOLUME_TOPIC        MQTT_BASE_TOPIC "/cmd/volume"
#define MQTT_CMD_STATION_TOPIC       MQTT_BASE_TOPIC "/cmd/station"
#define MQTT_CMD_STREAM_TOPIC        MQTT_BASE_TOPIC "/cmd/stream"
#define MQTT_CMD_MODE_TOPIC          MQTT_BASE_TOPIC "/cmd/mode"
#define MQTT_CMD_CONFIG_WILDCARD     MQTT_BASE_TOPIC "/cmd/config/#"
#define MQTT_CMD_INIT_VOL_TOPIC      MQTT_BASE_TOPIC "/cmd/config/initial_volume"
#define MQTT_CFG_INIT_VOL_TOPIC      MQTT_BASE_TOPIC "/config/initial_volume"
#define MQTT_BUFFER_SIZE             1536
#define MQTT_SOCKET_TIMEOUT_S        2
#define MQTT_RECONNECT_MS            5000
#define STATUS_HEARTBEAT_MS          60000

// NVS storage namespace
#define NVS_NAMESPACE                "radio_cfg"

// audio pins
#define I2S_DOUT                     25  // connect to DAC pin DIN
#define I2S_BCLK                     26  // connect to DAC pin BCK
#define I2S_LRC                      27  // connect to DAC pin LCK

// volume control
#define VOLUME_CONTROL_STEPS         100
#define DEFAULT_INITIAL_VOLUME       20
#define VOLUME_BUTTON_STEP           3
#define BT_VOLUME_MAX                127
#define BT_VOLUME_BUTTON_STEP        5

// audio buffering & reconnect tuning (tuned for non-PSRAM ESP32-WROOM with dual-mode BT linked)
#define AUDIO_RAM_BUFFER_SIZE        36864  // 36 KB (2.3x default 16 KB; leaves safe headroom for HTTPS TLS)
#define HTTP_CONNECT_TIMEOUT_MS      1500   // default 250 ms is too aggressive
#define SSL_CONNECT_TIMEOUT_MS       5000   // allow slower TLS handshakes
#define STREAM_WATCHDOG_INTERVAL_MS  250
#define STREAM_RECONNECT_INITIAL_MS  3000
#define STREAM_RECONNECT_MAX_MS      15000
#define STREAM_STABLE_RESET_MS       15000
#define SLOW_STREAM_WINDOW_MS        15000
#define SLOW_STREAM_THRESHOLD        5      // reconnect if >=5 slow warnings within window
#define WIFI_RECONNECT_INTERVAL_MS   10000

// define pins for buttons & onboard status LED
#define STATUS_LED_PIN               2   // onboard blue LED on ESP32 DevKit
#define LED_BLINK_INTERVAL_MS        300
#define MODE_BTN_PIN                 5   // Button 4: switches Radio <-> Bluetooth mode
#define PLAY_PAUSE_PIN               17  // Button 3: Play / Pause toggle (both modes)
#define VOL_UP_PIN                   16  // Button 2: short=Vol+, hold=Next station/track
#define VOL_DOWN_PIN                 4   // Button 1: short=Vol-, hold=Prev station/track
#define DEBOUNCE_TIME                50  // button debounce time
#define LONG_PRESS_MS                600 // continuous hold threshold for next/prev

// stream channels
#define NUMBER_OF_CHANNELS           8
#define START_CHAN                   1
#define MAX_STATION_NAME_LEN         40
#define MAX_STATION_URL_LEN          255

enum DeviceMode : uint8_t {
  MODE_RADIO = 0,
  MODE_BLUETOOTH = 1
};

enum LedPattern : uint8_t {
  LED_OFF = 0,
  LED_SOLID,
  LED_BLINK
};

enum ButtonEvent : uint8_t {
  BTN_NONE = 0,
  BTN_SHORT_PRESS,
  BTN_LONG_PRESS
};

struct HoldButtonState {
  bool isDown = false;
  bool longFired = false;
  unsigned long pressedAtMs = 0;
};

struct RadioStation {
  String name;
  String url;
};

// create buttons
ezButton modeBtn(MODE_BTN_PIN);
ezButton playPauseBtn(PLAY_PAUSE_PIN);
ezButton upVolBtn(VOL_UP_PIN);
ezButton downVolBtn(VOL_DOWN_PIN);
HoldButtonState upVolHoldState;
HoldButtonState downVolHoldState;

// storage & network objects (Audio and BluetoothA2DPSink allocated exclusively per mode)
Preferences prefs;
WiFiClient mqttNetClient;
PubSubClient mqttClient(mqttNetClient);
Audio* audio = nullptr;
BluetoothA2DPSink* a2dpSink = nullptr;

enum PlaybackCommand {
  CMD_NONE = 0,
  CMD_PLAY,
  CMD_STOP,
  CMD_TOGGLE,
  CMD_NEXT,
  CMD_PREV
};

// Persistent settings (loaded from NVS on boot, editable via Home Assistant MQTT)
DeviceMode deviceMode = MODE_RADIO;
int initialVolume = DEFAULT_INITIAL_VOLUME;
int lastChannel = START_CHAN;
RadioStation stations[NUMBER_OF_CHANNELS];

// Runtime playback state (all accessed from loop())
int currentVolume = DEFAULT_INITIAL_VOLUME;
int currentChannelNumber = START_CHAN;
String currentStream = "";
bool isPlaying = false;
bool switchModeRequested = false;
bool wifiStartedPlayback = false;

enum BtToneEvent : uint8_t {
  BT_TONE_NONE = 0,
  BT_TONE_CONNECT,
  BT_TONE_DISCONNECT
};

volatile BtToneEvent pendingBtTone = BT_TONE_NONE;
volatile unsigned long pendingBtToneAtMs = 0;
bool btWasConnected = false;

// Pending playback commands queued by mqttCallback() for execution in loop()
int pendingVolume = -1;
int pendingChannel = 0;
String pendingStream = "";
bool streamChangeRequested = false;
PlaybackCommand pendingCommand = CMD_NONE;
bool stateDirty = false;

// Pending config updates queued by mqttCallback() for NVS save + publish in loop()
int pendingInitVolume = -1;
bool hasPendingStationName[NUMBER_OF_CHANNELS] = {};
bool hasPendingStationUrl[NUMBER_OF_CHANNELS] = {};
String pendingStationName[NUMBER_OF_CHANNELS];
String pendingStationUrl[NUMBER_OF_CHANNELS];

// Stream health & reconnect watchdog state
volatile bool streamLost = false;
unsigned long lastWatchdogCheckMs = 0;
unsigned long lastReconnectAttemptMs = 0;
unsigned long reconnectDelayMs = STREAM_RECONNECT_INITIAL_MS;
unsigned long streamHealthySinceMs = 0;
unsigned long lastWifiReconnectMs = 0;
unsigned long lastMqttReconnectMs = 0;
unsigned long lastHeartbeatMs = 0;
unsigned long slowStreamWindowStartMs = 0;
uint8_t slowStreamCount = 0;

String defaultStationName(int channel) {
  return "Station " + String(channel);
}

String nvsNameKey(int channel) {
  return "s" + String(channel) + "_name";
}

String nvsUrlKey(int channel) {
  return "s" + String(channel) + "_url";
}

String stationConfigTopic(int channel, const char* field) {
  return String(MQTT_BASE_TOPIC "/config/station/") + String(channel) + "/" + field;
}

String stationCmdTopic(int channel, const char* field) {
  return String(MQTT_BASE_TOPIC "/cmd/config/station/") + String(channel) + "/" + field;
}

void loadSettingsFromNVS() {
  prefs.begin(NVS_NAMESPACE, false);
  uint8_t savedMode = prefs.getUChar("boot_mode", MODE_RADIO);
  if (savedMode != MODE_RADIO) {
    // Always clear pending Bluetooth boot flag so any power-cycle starts in Radio Mode
    prefs.putUChar("boot_mode", static_cast<uint8_t>(MODE_RADIO));
  }
  deviceMode = (savedMode == MODE_BLUETOOTH && esp_reset_reason() == ESP_RST_SW)
                   ? MODE_BLUETOOTH
                   : MODE_RADIO;
  initialVolume = constrain(prefs.getInt("init_vol", DEFAULT_INITIAL_VOLUME), 0, VOLUME_CONTROL_STEPS);
  lastChannel = constrain(prefs.getInt("last_ch", START_CHAN), 1, NUMBER_OF_CHANNELS);
  for (int i = 0; i < NUMBER_OF_CHANNELS; i++) {
    int ch = i + 1;
    String savedName = prefs.getString(nvsNameKey(ch).c_str(), defaultStationName(ch));
    savedName.trim();
    if (savedName.length() == 0) {
      savedName = defaultStationName(ch);
    }
    stations[i].name = savedName;
    stations[i].url = prefs.getString(nvsUrlKey(ch).c_str(), "");
    stations[i].url.trim();
  }
  prefs.end();

  currentVolume = initialVolume;
  currentChannelNumber = lastChannel;
  Serial.print("Boot mode: ");
  Serial.println(deviceMode == MODE_BLUETOOTH ? "BLUETOOTH" : "RADIO");
  Serial.print("Loaded initial volume from NVS: ");
  Serial.print(initialVolume);
  Serial.println("%");
  Serial.print("Loaded last radio channel from NVS: #");
  Serial.println(lastChannel);
}

void saveBootModeToNVS(DeviceMode mode) {
  prefs.begin(NVS_NAMESPACE, false);
  prefs.putUChar("boot_mode", static_cast<uint8_t>(mode));
  prefs.end();
}

void saveInitialVolumeToNVS(int val) {
  prefs.begin(NVS_NAMESPACE, false);
  prefs.putInt("init_vol", val);
  prefs.end();
}

void saveLastChannelToNVS(int channel) {
  if (channel < 1 || channel > NUMBER_OF_CHANNELS || channel == lastChannel) {
    return;
  }
  lastChannel = channel;
  prefs.begin(NVS_NAMESPACE, false);
  prefs.putInt("last_ch", channel);
  prefs.end();
}

void saveStationNameToNVS(int channel, const String& name) {
  prefs.begin(NVS_NAMESPACE, false);
  prefs.putString(nvsNameKey(channel).c_str(), name);
  prefs.end();
}

void saveStationUrlToNVS(int channel, const String& url) {
  prefs.begin(NVS_NAMESPACE, false);
  prefs.putString(nvsUrlKey(channel).c_str(), url);
  prefs.end();
}

void updateStatusLed(LedPattern pattern) {
  static unsigned long lastToggleMs = 0;
  static bool ledState = false;

  if (pattern == LED_OFF) {
    if (ledState) {
      ledState = false;
      digitalWrite(STATUS_LED_PIN, LOW);
    }
  } else if (pattern == LED_SOLID) {
    if (!ledState) {
      ledState = true;
      digitalWrite(STATUS_LED_PIN, HIGH);
    }
  } else {
    unsigned long now = millis();
    if (now - lastToggleMs >= LED_BLINK_INTERVAL_MS) {
      lastToggleMs = now;
      ledState = !ledState;
      digitalWrite(STATUS_LED_PIN, ledState ? HIGH : LOW);
    }
  }
}

void switchDeviceMode(DeviceMode nextMode) {
  Serial.print("Switching mode to: ");
  Serial.println(nextMode == MODE_BLUETOOTH ? "BLUETOOTH" : "RADIO");
  digitalWrite(STATUS_LED_PIN, LOW);

  if (deviceMode == MODE_RADIO) {
    if (audio != nullptr) {
      audio->stopSong();
    }
    if (mqttClient.connected()) {
      isPlaying = false;
      mqttClient.publish(MQTT_AVAIL_TOPIC, "offline", true);
      mqttClient.loop();
      delay(150);
      mqttClient.disconnect();
    }
  } else if (deviceMode == MODE_BLUETOOTH && a2dpSink != nullptr) {
    a2dpSink->end(true);
    delay(150);
  }

  saveBootModeToNVS(nextMode);
  Serial.println("Restarting into new mode...");
  Serial.flush();
  delay(100);
  ESP.restart();
}

// -------------------- Radio Mode helpers --------------------

const String& getChannelUrl(int channel) {
  static const String empty = "";
  if (channel < 1 || channel > NUMBER_OF_CHANNELS) {
    return empty;
  }
  return stations[channel - 1].url;
}

int parseStationSelection(const String& value) {
  for (int i = 0; i < NUMBER_OF_CHANNELS; i++) {
    if (stations[i].name.equalsIgnoreCase(value)) {
      return i + 1;
    }
  }
  for (int i = 1; i <= NUMBER_OF_CHANNELS; i++) {
    if (value == String(i) || value.equalsIgnoreCase("radio" + String(i))) {
      return i;
    }
  }
  return 0;
}

int findStationSlotByUrl(const String& streamUrl) {
  if (streamUrl.length() == 0) {
    return 0;
  }
  for (int i = 0; i < NUMBER_OF_CHANNELS; i++) {
    if (stations[i].url.length() > 0 && stations[i].url == streamUrl) {
      return i + 1;
    }
  }
  return 0;
}

int findNextConfiguredChannel(int fromChannel, int direction) {
  int ch = fromChannel;
  for (int step = 0; step < NUMBER_OF_CHANNELS; step++) {
    ch += direction;
    if (ch > NUMBER_OF_CHANNELS) ch = 1;
    if (ch < 1) ch = NUMBER_OF_CHANNELS;
    if (stations[ch - 1].url.length() > 0) {
      return ch;
    }
  }
  return 0;
}

ButtonEvent pollHoldButton(ezButton& btn, HoldButtonState& st) {
  if (btn.isPressed()) {
    st.isDown = true;
    st.longFired = false;
    st.pressedAtMs = millis();
  }
  if (st.isDown && !st.longFired && (millis() - st.pressedAtMs >= LONG_PRESS_MS)) {
    st.longFired = true;
    return BTN_LONG_PRESS;
  }
  if (btn.isReleased()) {
    bool wasShort = st.isDown && !st.longFired;
    st.isDown = false;
    st.longFired = false;
    if (wasShort) {
      return BTN_SHORT_PRESS;
    }
  }
  return BTN_NONE;
}

int findFirstConfiguredChannel() {
  if (stations[START_CHAN - 1].url.length() > 0) {
    return START_CHAN;
  }
  for (int i = 0; i < NUMBER_OF_CHANNELS; i++) {
    if (stations[i].url.length() > 0) {
      return i + 1;
    }
  }
  return 0;
}

int findStartupChannel() {
  if (lastChannel >= 1 && lastChannel <= NUMBER_OF_CHANNELS &&
      stations[lastChannel - 1].url.length() > 0) {
    return lastChannel;
  }
  return findFirstConfiguredChannel();
}

String escapeJson(const String& input) {
  String out;
  out.reserve(input.length() + 8);
  for (size_t i = 0; i < input.length(); i++) {
    char c = input.charAt(i);
    switch (c) {
      case '\\': out += "\\\\"; break;
      case '"':  out += "\\\""; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:   out += c; break;
    }
  }
  return out;
}

String buildStationsJsonArray() {
  String arr = "[";
  for (int i = 0; i < NUMBER_OF_CHANNELS; i++) {
    if (i > 0) arr += ",";
    arr += "\"" + escapeJson(stations[i].name) + "\"";
  }
  arr += "]";
  return arr;
}

void resetReconnectWatchdog() {
  streamLost = false;
  reconnectDelayMs = STREAM_RECONNECT_INITIAL_MS;
  lastReconnectAttemptMs = millis();
  streamHealthySinceMs = 0;
  slowStreamWindowStartMs = 0;
  slowStreamCount = 0;
}

void publishState() {
  if (!mqttClient.connected()) {
    return;
  }
  int matchedSlot = findStationSlotByUrl(currentStream);
  String stationName = (matchedSlot > 0) ? stations[matchedSlot - 1].name : "";

  String json = "{";
  json += "\"mode\":\"radio\",";
  json += "\"playing\":" + String(isPlaying ? "true" : "false") + ",";
  json += "\"state\":\"" + String(isPlaying ? "playing" : "idle") + "\",";
  json += "\"volume\":" + String(currentVolume) + ",";
  json += "\"volume_level\":" + String(currentVolume / 100.0f, 2) + ",";
  json += "\"initial_volume\":" + String(initialVolume) + ",";
  json += "\"channel\":" + String(currentChannelNumber) + ",";
  json += "\"station\":\"" + escapeJson(stationName) + "\",";
  json += "\"stations\":" + buildStationsJsonArray() + ",";
  json += "\"stream\":\"" + escapeJson(currentStream) + "\",";
  json += "\"ip\":\"" + WiFi.localIP().toString() + "\",";
  json += "\"rssi\":" + String(WiFi.RSSI()) + ",";
  json += "\"free_heap\":" + String(ESP.getFreeHeap());
  json += "}";

  mqttClient.publish(MQTT_STATE_TOPIC, json.c_str(), true);
  lastHeartbeatMs = millis();
  stateDirty = false;
}

void publishAllConfigValues() {
  if (!mqttClient.connected()) {
    return;
  }
  mqttClient.publish(MQTT_CFG_INIT_VOL_TOPIC, String(initialVolume).c_str(), true);
  for (int i = 0; i < NUMBER_OF_CHANNELS; i++) {
    int ch = i + 1;
    mqttClient.publish(stationConfigTopic(ch, "name").c_str(), stations[i].name.c_str(), true);
    mqttClient.publish(stationConfigTopic(ch, "url").c_str(), stations[i].url.c_str(), true);
  }
}

void publishDiscoveryConfig(const char* component, const char* objectId, const String& extraFields) {
  String topic = String("homeassistant/") + component + "/" + HOSTNAME + "_" + objectId + "/config";
  String payload = "{";
  payload += "\"uniq_id\":\"" HOSTNAME "_" + String(objectId) + "\",";
  payload += "\"avty_t\":\"" MQTT_AVAIL_TOPIC "\",";
  payload += extraFields + ",";
  payload += "\"dev\":{\"ids\":[\"" HOSTNAME "\"],\"name\":\"ESP32 Radio\",\"mdl\":\"ESP32 I2S Radio\",\"mf\":\"DIY\"}";
  payload += "}";
  mqttClient.publish(topic.c_str(), payload.c_str(), true);
}

void publishStationSelectDiscovery() {
  String fields =
    "\"name\":\"Station\","
    "\"stat_t\":\"" MQTT_STATE_TOPIC "\","
    "\"val_tpl\":\"{{ value_json.station }}\","
    "\"cmd_t\":\"" MQTT_CMD_STATION_TOPIC "\","
    "\"ops\":" + buildStationsJsonArray() + ","
    "\"ic\":\"mdi:radio-tower\"";
  publishDiscoveryConfig("select", "station", fields);
}

void publishHomeAssistantDiscovery() {
  publishDiscoveryConfig(
    "switch", "power",
    "\"name\":\"Playback\","
    "\"stat_t\":\"" MQTT_STATE_TOPIC "\","
    "\"val_tpl\":\"{{ 'ON' if value_json.playing else 'OFF' }}\","
    "\"cmd_t\":\"" MQTT_CMD_PLAYBACK_TOPIC "\","
    "\"pl_on\":\"play\",\"pl_off\":\"stop\",\"ic\":\"mdi:radio\""
  );

  publishDiscoveryConfig(
    "number", "volume",
    "\"name\":\"Volume\","
    "\"stat_t\":\"" MQTT_STATE_TOPIC "\","
    "\"val_tpl\":\"{{ value_json.volume }}\","
    "\"cmd_t\":\"" MQTT_CMD_VOLUME_TOPIC "\","
    "\"min\":0,\"max\":100,\"step\":1,\"unit_of_meas\":\"%\",\"ic\":\"mdi:volume-high\""
  );

  publishStationSelectDiscovery();

  publishDiscoveryConfig(
    "button", "next",
    "\"name\":\"Next Station\","
    "\"cmd_t\":\"" MQTT_CMD_PLAYBACK_TOPIC "\","
    "\"pl_prs\":\"next\",\"ic\":\"mdi:skip-next\""
  );

  publishDiscoveryConfig(
    "button", "prev",
    "\"name\":\"Previous Station\","
    "\"cmd_t\":\"" MQTT_CMD_PLAYBACK_TOPIC "\","
    "\"pl_prs\":\"prev\",\"ic\":\"mdi:skip-previous\""
  );

  publishDiscoveryConfig(
    "button", "bluetooth_mode",
    "\"name\":\"Bluetooth Mode\","
    "\"cmd_t\":\"" MQTT_CMD_MODE_TOPIC "\","
    "\"pl_prs\":\"bluetooth\",\"ic\":\"mdi:bluetooth-audio\""
  );

  publishDiscoveryConfig(
    "text", "custom_stream",
    "\"name\":\"Custom Stream URL\","
    "\"stat_t\":\"" MQTT_STATE_TOPIC "\","
    "\"val_tpl\":\"{{ value_json.stream }}\","
    "\"cmd_t\":\"" MQTT_CMD_STREAM_TOPIC "\","
    "\"max\":255,\"ic\":\"mdi:web\""
  );

  // Configuration entities (persisted in ESP32 NVS)
  publishDiscoveryConfig(
    "number", "initial_volume",
    "\"name\":\"Initial Volume\","
    "\"stat_t\":\"" MQTT_CFG_INIT_VOL_TOPIC "\","
    "\"cmd_t\":\"" MQTT_CMD_INIT_VOL_TOPIC "\","
    "\"min\":0,\"max\":100,\"step\":1,\"mode\":\"slider\","
    "\"unit_of_meas\":\"%\",\"ic\":\"mdi:volume-medium\",\"ent_cat\":\"config\""
  );

  for (int i = 1; i <= NUMBER_OF_CHANNELS; i++) {
    String nameId = "station_" + String(i) + "_name";
    String urlId = "station_" + String(i) + "_url";

    String nameFields =
      "\"name\":\"Station " + String(i) + " Name\","
      "\"stat_t\":\"" + stationConfigTopic(i, "name") + "\","
      "\"cmd_t\":\"" + stationCmdTopic(i, "name") + "\","
      "\"max\":" + String(MAX_STATION_NAME_LEN) + ","
      "\"ic\":\"mdi:tag-text\",\"ent_cat\":\"config\"";
    publishDiscoveryConfig("text", nameId.c_str(), nameFields);

    String urlFields =
      "\"name\":\"Station " + String(i) + " URL\","
      "\"stat_t\":\"" + stationConfigTopic(i, "url") + "\","
      "\"cmd_t\":\"" + stationCmdTopic(i, "url") + "\","
      "\"max\":" + String(MAX_STATION_URL_LEN) + ","
      "\"ic\":\"mdi:link-variant\",\"ent_cat\":\"config\"";
    publishDiscoveryConfig("text", urlId.c_str(), urlFields);
  }

  // Diagnostic entities
  publishDiscoveryConfig(
    "sensor", "rssi",
    "\"name\":\"WiFi Signal\","
    "\"stat_t\":\"" MQTT_STATE_TOPIC "\","
    "\"val_tpl\":\"{{ value_json.rssi }}\","
    "\"dev_cla\":\"signal_strength\",\"unit_of_meas\":\"dBm\",\"ent_cat\":\"diagnostic\""
  );

  publishDiscoveryConfig(
    "sensor", "free_heap",
    "\"name\":\"Free Heap\","
    "\"stat_t\":\"" MQTT_STATE_TOPIC "\","
    "\"val_tpl\":\"{{ value_json.free_heap }}\","
    "\"unit_of_meas\":\"B\",\"ic\":\"mdi:memory\",\"ent_cat\":\"diagnostic\""
  );
}

void mqttCallback(char* topic, byte* payload, unsigned int length) {
  String msg;
  msg.reserve(length + 1);
  for (unsigned int i = 0; i < length; i++) {
    msg += (char)payload[i];
  }
  msg.trim();

  if (strcmp(topic, MQTT_CMD_MODE_TOPIC) == 0) {
    String lower = msg;
    lower.toLowerCase();
    if (lower == "bluetooth" || lower == "bt" || lower == "toggle") {
      switchModeRequested = true;
    }
  } else if (strcmp(topic, MQTT_CMD_PLAYBACK_TOPIC) == 0) {
    String lower = msg;
    lower.toLowerCase();
    if (lower == "play" || lower == "on") {
      pendingCommand = CMD_PLAY;
    } else if (lower == "stop" || lower == "pause" || lower == "off") {
      streamChangeRequested = false;
      pendingCommand = CMD_STOP;
    } else if (lower == "toggle") {
      pendingCommand = CMD_TOGGLE;
    } else if (lower == "next") {
      pendingCommand = CMD_NEXT;
    } else if (lower == "prev" || lower == "previous") {
      pendingCommand = CMD_PREV;
    }
  } else if (strcmp(topic, MQTT_CMD_VOLUME_TOPIC) == 0) {
    if (msg.length() > 0) {
      pendingVolume = constrain(msg.toInt(), 0, VOLUME_CONTROL_STEPS);
    }
  } else if (strcmp(topic, MQTT_CMD_STATION_TOPIC) == 0) {
    int ch = parseStationSelection(msg);
    if (ch > 0 && getChannelUrl(ch).length() > 0) {
      pendingChannel = ch;
      pendingStream = getChannelUrl(ch);
      streamChangeRequested = true;
      pendingCommand = CMD_NONE;
    }
  } else if (strcmp(topic, MQTT_CMD_STREAM_TOPIC) == 0) {
    if (msg.length() > 0) {
      pendingChannel = findStationSlotByUrl(msg);
      pendingStream = msg;
      streamChangeRequested = true;
      pendingCommand = CMD_NONE;
    }
  } else if (strcmp(topic, MQTT_CMD_INIT_VOL_TOPIC) == 0) {
    if (msg.length() > 0) {
      pendingInitVolume = constrain(msg.toInt(), 0, VOLUME_CONTROL_STEPS);
    }
  } else {
    for (int ch = 1; ch <= NUMBER_OF_CHANNELS; ch++) {
      if (strcmp(topic, stationCmdTopic(ch, "name").c_str()) == 0) {
        String sanitized = msg;
        if (sanitized.length() > MAX_STATION_NAME_LEN) {
          sanitized = sanitized.substring(0, MAX_STATION_NAME_LEN);
          sanitized.trim();
        }
        if (sanitized.length() == 0) {
          sanitized = defaultStationName(ch);
        }
        pendingStationName[ch - 1] = sanitized;
        hasPendingStationName[ch - 1] = true;
        return;
      }
      if (strcmp(topic, stationCmdTopic(ch, "url").c_str()) == 0) {
        String sanitized = msg;
        if (sanitized.length() > MAX_STATION_URL_LEN) {
          sanitized = sanitized.substring(0, MAX_STATION_URL_LEN);
          sanitized.trim();
        }
        pendingStationUrl[ch - 1] = sanitized;
        hasPendingStationUrl[ch - 1] = true;
        return;
      }
    }
  }
}

bool connectMqtt() {
  Serial.print("Connecting to MQTT broker ");
  Serial.print(mqtt_host);
  Serial.print(":");
  Serial.println(mqtt_port);

  bool connected = false;
  if (mqtt_user != nullptr && strlen(mqtt_user) > 0) {
    connected = mqttClient.connect(
      HOSTNAME,
      mqtt_user,
      mqtt_password,
      MQTT_AVAIL_TOPIC,
      0,
      true,
      "offline"
    );
  } else {
    connected = mqttClient.connect(
      HOSTNAME,
      MQTT_AVAIL_TOPIC,
      0,
      true,
      "offline"
    );
  }

  if (connected) {
    Serial.println("MQTT connected");
    mqttClient.publish(MQTT_AVAIL_TOPIC, "online", true);
    mqttClient.subscribe(MQTT_CMD_PLAYBACK_TOPIC);
    mqttClient.subscribe(MQTT_CMD_VOLUME_TOPIC);
    mqttClient.subscribe(MQTT_CMD_STATION_TOPIC);
    mqttClient.subscribe(MQTT_CMD_STREAM_TOPIC);
    mqttClient.subscribe(MQTT_CMD_MODE_TOPIC);
    mqttClient.subscribe(MQTT_CMD_CONFIG_WILDCARD);
    publishHomeAssistantDiscovery();
    publishAllConfigValues();
    publishState();
  } else {
    Serial.print("MQTT connect failed, rc=");
    Serial.println(mqttClient.state());
  }
  return connected;
}

void setupAudio() {
  Serial.println("Setting I2S output pins, audio buffer, and initial volume level...");

  audio = new Audio();
  audio->setBufsize(AUDIO_RAM_BUFFER_SIZE, -1);
  audio->setConnectionTimeout(HTTP_CONNECT_TIMEOUT_MS, SSL_CONNECT_TIMEOUT_MS);
  audio->setPinout(I2S_BCLK, I2S_LRC, I2S_DOUT);

  currentVolume = constrain(initialVolume, 0, VOLUME_CONTROL_STEPS);
  audio->setVolumeSteps(VOLUME_CONTROL_STEPS);
  audio->setVolume(currentVolume);
  Serial.print("Initial volume set at ");
  Serial.print(currentVolume);
  Serial.println("%");
}

void playStreamUrl(const String& url) {
  if (url.length() == 0 || audio == nullptr) {
    return;
  }
  currentStream = url;
  isPlaying = true;
  resetReconnectWatchdog();
  Serial.println("Playing stream: " + url);
  audio->connecttohost(url.c_str());
  stateDirty = true;
}

void streamVoiceSamplesToI2s(const int16_t* samples, size_t sampleCount, int volumePercent) {
  // Keep announcement clearly audible even at low volume, without clipping
  float gain = (constrain(volumePercent, 25, 100) / 100.0f) * 0.65f;

  constexpr size_t CHUNK_FRAMES = 256;
  int16_t stereoBuf[CHUNK_FRAMES * 2];
  size_t bytesWritten = 0;

  // ~160 ms leading silence so external I2S DAC locks cleanly onto 16 kHz clock
  memset(stereoBuf, 0, sizeof(stereoBuf));
  for (int i = 0; i < 10; i++) {
    i2s_write(I2S_NUM_0, stereoBuf, sizeof(stereoBuf), &bytesWritten, portMAX_DELAY);
  }

  for (size_t offset = 0; offset < sampleCount; offset += CHUNK_FRAMES) {
    size_t frames = min(CHUNK_FRAMES, sampleCount - offset);
    for (size_t i = 0; i < frames; i++) {
      int16_t raw = static_cast<int16_t>(pgm_read_word(&samples[offset + i]));
      int16_t scaled = static_cast<int16_t>(raw * gain);
      stereoBuf[i * 2] = scaled;
      stereoBuf[i * 2 + 1] = scaled;
    }
    i2s_write(I2S_NUM_0, stereoBuf, frames * 2 * sizeof(int16_t), &bytesWritten, portMAX_DELAY);
  }

  // ~130 ms trailing silence so DMA finishes playing the entire final consonant
  memset(stereoBuf, 0, sizeof(stereoBuf));
  for (int i = 0; i < 8; i++) {
    i2s_write(I2S_NUM_0, stereoBuf, sizeof(stereoBuf), &bytesWritten, portMAX_DELAY);
  }
  i2s_zero_dma_buffer(I2S_NUM_0);
}

void playChannelVoicePrompt(int channel, int volumePercent) {
  if (channel < 1 || channel > NUMBER_OF_CHANNELS) {
    return;
  }
  Serial.print("Announcing channel #");
  Serial.println(channel);
  i2s_set_sample_rates(I2S_NUM_0, VOICE_PROMPT_SAMPLE_RATE);
  i2s_start(I2S_NUM_0);
  i2s_zero_dma_buffer(I2S_NUM_0);
  streamVoiceSamplesToI2s(voice_channel_clips[channel - 1], voice_channel_lens[channel - 1], volumePercent);
  i2s_set_sample_rates(I2S_NUM_0, 44100);
}

void connectChannel(int channel, bool announce) {
  const String& url = getChannelUrl(channel);
  if (url.length() == 0) {
    Serial.print("Channel #");
    Serial.print(channel);
    Serial.println(" has no URL configured");
    return;
  }
  currentChannelNumber = channel;
  saveLastChannelToNVS(channel);
  Serial.print("Playing Channel #");
  Serial.print(currentChannelNumber);
  Serial.print(" (");
  Serial.print(stations[channel - 1].name);
  Serial.println(")");
  if (announce && audio != nullptr) {
    audio->stopSong();
    playChannelVoicePrompt(channel, currentVolume);
  }
  playStreamUrl(url);
}

void stopPlayback() {
  Serial.println("Stopping playback");
  if (audio != nullptr) {
    audio->stopSong();
  }
  isPlaying = false;
  resetReconnectWatchdog();
  stateDirty = true;
}

void applyPendingConfigUpdates() {
  bool stationNamesChanged = false;

  if (pendingInitVolume >= 0) {
    initialVolume = pendingInitVolume;
    pendingInitVolume = -1;
    saveInitialVolumeToNVS(initialVolume);
    Serial.print("Saved initial volume to NVS: ");
    Serial.print(initialVolume);
    Serial.println("%");
    if (mqttClient.connected()) {
      mqttClient.publish(MQTT_CFG_INIT_VOL_TOPIC, String(initialVolume).c_str(), true);
    }
    stateDirty = true;
  }

  for (int i = 0; i < NUMBER_OF_CHANNELS; i++) {
    int ch = i + 1;
    if (hasPendingStationName[i]) {
      hasPendingStationName[i] = false;
      if (stations[i].name != pendingStationName[i]) {
        stations[i].name = pendingStationName[i];
        saveStationNameToNVS(ch, stations[i].name);
        Serial.print("Saved Station ");
        Serial.print(ch);
        Serial.print(" name: ");
        Serial.println(stations[i].name);
        stationNamesChanged = true;
        stateDirty = true;
      }
      if (mqttClient.connected()) {
        mqttClient.publish(stationConfigTopic(ch, "name").c_str(), stations[i].name.c_str(), true);
      }
    }

    if (hasPendingStationUrl[i]) {
      hasPendingStationUrl[i] = false;
      String oldUrl = stations[i].url;
      if (stations[i].url != pendingStationUrl[i]) {
        stations[i].url = pendingStationUrl[i];
        saveStationUrlToNVS(ch, stations[i].url);
        Serial.print("Saved Station ");
        Serial.print(ch);
        Serial.print(" URL: ");
        Serial.println(stations[i].url.length() > 0 ? stations[i].url : "(cleared)");
        stateDirty = true;

        if (isPlaying && currentChannelNumber == ch && currentStream == oldUrl) {
          if (stations[i].url.length() > 0) {
            playStreamUrl(stations[i].url);
          } else {
            currentStream = "";
            stopPlayback();
          }
        }
      }
      if (mqttClient.connected()) {
        mqttClient.publish(stationConfigTopic(ch, "url").c_str(), stations[i].url.c_str(), true);
      }
    }
  }

  if (stationNamesChanged && mqttClient.connected()) {
    publishStationSelectDiscovery();
  }
}

void setupButtons() {
  pinMode(STATUS_LED_PIN, OUTPUT);
  digitalWrite(STATUS_LED_PIN, LOW);

  pinMode(MODE_BTN_PIN, INPUT_PULLUP);
  pinMode(PLAY_PAUSE_PIN, INPUT_PULLUP);
  pinMode(VOL_UP_PIN, INPUT_PULLUP);
  pinMode(VOL_DOWN_PIN, INPUT_PULLUP);

  modeBtn.setDebounceTime(DEBOUNCE_TIME);
  playPauseBtn.setDebounceTime(DEBOUNCE_TIME);
  upVolBtn.setDebounceTime(DEBOUNCE_TIME);
  downVolBtn.setDebounceTime(DEBOUNCE_TIME);
}

void onBtConnectionStateChanged(esp_a2d_connection_state_t state, void* obj) {
  (void)obj;
  if (state == ESP_A2D_CONNECTION_STATE_CONNECTED) {
    btWasConnected = true;
    pendingBtTone = BT_TONE_CONNECT;
    pendingBtToneAtMs = millis() + 120;
  } else if (state == ESP_A2D_CONNECTION_STATE_DISCONNECTED && btWasConnected) {
    btWasConnected = false;
    pendingBtTone = BT_TONE_DISCONNECT;
    pendingBtToneAtMs = millis() + 120;
  }
}

void writeI2sSilenceMs(uint32_t sampleRate, uint16_t durationMs) {
  constexpr size_t CHUNK_FRAMES = 256;
  int16_t zeroBuf[CHUNK_FRAMES * 2] = {};
  size_t totalFrames = (sampleRate * durationMs) / 1000;
  size_t written = 0;
  while (totalFrames > 0) {
    size_t frames = min(CHUNK_FRAMES, totalFrames);
    i2s_write(I2S_NUM_0, zeroBuf, frames * 2 * sizeof(int16_t), &written, portMAX_DELAY);
    totalFrames -= frames;
  }
}

void writeI2sToneMs(uint32_t sampleRate, float freqHz, uint16_t durationMs, float amplitude) {
  constexpr size_t CHUNK_FRAMES = 256;
  int16_t stereoBuf[CHUNK_FRAMES * 2];
  size_t totalFrames = (sampleRate * durationMs) / 1000;
  size_t attackFrames = (sampleRate * 10) / 1000;
  size_t releaseFrames = (sampleRate * 25) / 1000;
  if (attackFrames + releaseFrames > totalFrames) {
    attackFrames = totalFrames / 4;
    releaseFrames = totalFrames / 2;
  }

  float phase = 0.0f;
  float phaseInc = (2.0f * static_cast<float>(M_PI) * freqHz) / static_cast<float>(sampleRate);
  size_t frameIdx = 0;
  size_t written = 0;

  while (frameIdx < totalFrames) {
    size_t frames = min(CHUNK_FRAMES, totalFrames - frameIdx);
    for (size_t i = 0; i < frames; i++, frameIdx++) {
      float env = 1.0f;
      if (frameIdx < attackFrames) {
        env = 0.5f * (1.0f - cosf(static_cast<float>(M_PI) * frameIdx / attackFrames));
      } else if (frameIdx >= totalFrames - releaseFrames) {
        size_t rem = totalFrames - 1 - frameIdx;
        env = 0.5f * (1.0f - cosf(static_cast<float>(M_PI) * rem / releaseFrames));
      }
      // Warm fundamental + subtle 2nd harmonic (JBL-style rounded blip)
      float sample = (0.85f * sinf(phase) + 0.15f * sinf(2.0f * phase)) * env * amplitude;
      int16_t pcm = static_cast<int16_t>(sample * 32767.0f);
      stereoBuf[i * 2] = pcm;
      stereoBuf[i * 2 + 1] = pcm;
      phase += phaseInc;
      if (phase >= 2.0f * static_cast<float>(M_PI)) {
        phase -= 2.0f * static_cast<float>(M_PI);
      }
    }
    i2s_write(I2S_NUM_0, stereoBuf, frames * 2 * sizeof(int16_t), &written, portMAX_DELAY);
  }
}

void playBtStatusBlip(bool connected) {
  if (a2dpSink == nullptr) {
    return;
  }
  uint32_t sr = a2dpSink->sample_rate();
  if (sr == 0) {
    sr = 44100;
  }
  int btVol = a2dpSink->get_volume();
  float amp = (constrain(btVol, 25, BT_VOLUME_MAX) / static_cast<float>(BT_VOLUME_MAX)) * 0.35f;

  Serial.println(connected ? "Bluetooth connected -> playing ascending blip"
                           : "Bluetooth disconnected -> playing descending blip");

  i2s_start(I2S_NUM_0);
  i2s_zero_dma_buffer(I2S_NUM_0);
  writeI2sSilenceMs(sr, 20);

  if (connected) {
    // Ascending two-tone blip (D5 -> A5)
    writeI2sToneMs(sr, 587.33f, 95, amp);
    writeI2sSilenceMs(sr, 20);
    writeI2sToneMs(sr, 880.00f, 150, amp);
  } else {
    // Descending two-tone blip (A5 -> C5)
    writeI2sToneMs(sr, 880.00f, 95, amp);
    writeI2sSilenceMs(sr, 20);
    writeI2sToneMs(sr, 523.25f, 165, amp);
  }

  writeI2sSilenceMs(sr, 60);
  i2s_zero_dma_buffer(I2S_NUM_0);
  // Leave I2S_NUM_0 running (with zeroed DMA buffer + tx_desc_auto_clear) so
  // BluetoothA2DPSink's cached is_i2s_active state never gets out of sync.
}

void setupRadioMode() {
  // Release unused Bluetooth controller RAM so Wi-Fi/TLS/audio keep maximum heap
  esp_bt_controller_mem_release(ESP_BT_MODE_BTDM);

  for (int i = 0; i < NUMBER_OF_CHANNELS; i++) {
    Serial.print("  Slot ");
    Serial.print(i + 1);
    Serial.print(": ");
    Serial.print(stations[i].name);
    Serial.print(" -> ");
    Serial.println(stations[i].url.length() > 0 ? stations[i].url : "(not configured)");
  }

  setupAudio();

  mqttClient.setServer(mqtt_host, mqtt_port);
  mqttClient.setBufferSize(MQTT_BUFFER_SIZE);
  mqttClient.setSocketTimeout(MQTT_SOCKET_TIMEOUT_S);
  mqttClient.setCallback(mqttCallback);

  // Start Wi-Fi non-blocking so the Mode button works instantly even without Wi-Fi
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(HOSTNAME);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);
  WiFi.begin(ssid, password);
  lastWifiReconnectMs = millis();
  wifiStartedPlayback = false;

  Serial.println("Connecting to Wi-Fi (press Mode button anytime to switch to Bluetooth)...");
}

void setupBluetoothMode() {
  Serial.println("Starting Bluetooth A2DP Sink Mode (Wi-Fi disabled)...");
  WiFi.mode(WIFI_OFF);

  btWasConnected = false;
  pendingBtTone = BT_TONE_NONE;

  a2dpSink = new BluetoothA2DPSink();
  a2dpSink->set_task_core(1);
  a2dpSink->set_task_priority(configMAX_PRIORITIES - 3);
  a2dpSink->set_on_connection_state_changed(onBtConnectionStateChanged);

  // Larger I2S DMA buffer (16 x 512 frames = ~186 ms at 44.1 kHz, 16x default)
  // plus APLL clock to eliminate Bluetooth A2DP dropouts and clock drift
  i2s_config_t i2sConfig = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX),
    .sample_rate = 44100,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT,
    .channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT,
    .communication_format = (i2s_comm_format_t)I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count = 16,
    .dma_buf_len = 512,
    .use_apll = true,
    .tx_desc_auto_clear = true,
    .fixed_mclk = 0,
    .mclk_multiple = I2S_MCLK_MULTIPLE_DEFAULT,
    .bits_per_chan = I2S_BITS_PER_CHAN_DEFAULT
  };
  a2dpSink->set_i2s_config(i2sConfig);

  i2s_pin_config_t pinConfig = {
    .mck_io_num = I2S_PIN_NO_CHANGE,
    .bck_io_num = I2S_BCLK,
    .ws_io_num = I2S_LRC,
    .data_out_num = I2S_DOUT,
    .data_in_num = I2S_PIN_NO_CHANGE
  };
  a2dpSink->set_pin_config(pinConfig);

  uint8_t btVol = static_cast<uint8_t>((initialVolume * BT_VOLUME_MAX) / VOLUME_CONTROL_STEPS);
  a2dpSink->set_volume(btVol);
  a2dpSink->start(BT_DEVICE_NAME, true);

  Serial.print("Bluetooth speaker ready as \"");
  Serial.print(BT_DEVICE_NAME);
  Serial.print("\" (initial BT volume: ");
  Serial.print(btVol);
  Serial.print("/127, free Heap: ");
  Serial.print(ESP.getFreeHeap());
  Serial.println(" bytes)");
  Serial.println("------- Bluetooth Mode Ready -------");
}

void loopRadioMode() {
  if (audio != nullptr) {
    audio->loop();
  }

  unsigned long now = millis();

  // Handle physical buttons FIRST so Mode button is instant even with no Wi-Fi
  int channelDirection = 0;
  bool togglePlaybackPressed = false;
  bool volumeUpdated = false;

  modeBtn.loop();
  playPauseBtn.loop();
  upVolBtn.loop();
  downVolBtn.loop();

  if (modeBtn.isReleased()) {
    Serial.println("Mode button pressed -> switching to Bluetooth Mode");
    switchDeviceMode(MODE_BLUETOOTH);
    return;
  }

  if (playPauseBtn.isReleased()) {
    Serial.println("Play/Pause button pressed");
    togglePlaybackPressed = true;
  }

  ButtonEvent upEvt = pollHoldButton(upVolBtn, upVolHoldState);
  if (upEvt == BTN_SHORT_PRESS) {
    Serial.println("Volume Up short press");
    int newVolume = constrain(currentVolume + VOLUME_BUTTON_STEP, 0, VOLUME_CONTROL_STEPS);
    if (newVolume != currentVolume) {
      currentVolume = newVolume;
      volumeUpdated = true;
    }
  } else if (upEvt == BTN_LONG_PRESS) {
    Serial.println("Volume Up long press -> next station");
    channelDirection = 1;
  }

  ButtonEvent downEvt = pollHoldButton(downVolBtn, downVolHoldState);
  if (downEvt == BTN_SHORT_PRESS) {
    Serial.println("Volume Down short press");
    int newVolume = constrain(currentVolume - VOLUME_BUTTON_STEP, 0, VOLUME_CONTROL_STEPS);
    if (newVolume != currentVolume) {
      currentVolume = newVolume;
      volumeUpdated = true;
    }
  } else if (downEvt == BTN_LONG_PRESS) {
    Serial.println("Volume Down long press -> previous station");
    channelDirection = -1;
  }

  // Non-blocking initial Wi-Fi connection bring-up
  if (!wifiStartedPlayback) {
    if (WiFi.status() == WL_CONNECTED) {
      wifiStartedPlayback = true;
      WiFi.setSleep(false); // keep modem sleep disabled to avoid audio dropouts

      Serial.print("IP Address: ");
      Serial.println(WiFi.localIP());
      Serial.print("WiFi RSSI: ");
      Serial.print(WiFi.RSSI());
      Serial.println(" dBm");
      Serial.println("------- Radio Mode Ready -------");

      int initialChannel = findStartupChannel();
      if (initialChannel > 0) {
        connectChannel(initialChannel, false);
      } else {
        Serial.print("No radio stations configured yet — configure Station 1-");
        Serial.print(NUMBER_OF_CHANNELS);
        Serial.println(" URLs in Home Assistant.");
      }

      connectMqtt();
      lastMqttReconnectMs = now;
    } else {
      if (volumeUpdated) {
        if (audio != nullptr) {
          audio->setVolume(currentVolume);
        }
        Serial.print("Volume set to ");
        Serial.print(currentVolume);
        Serial.println("%");
      }
      if (now - lastWifiReconnectMs >= WIFI_RECONNECT_INTERVAL_MS) {
        lastWifiReconnectMs = now;
        Serial.println("Still waiting for Wi-Fi -> retrying...");
        WiFi.reconnect();
      }
      updateStatusLed(LED_BLINK);
      return;
    }
  }

  // Keep MQTT alive without blocking playback
  if (WiFi.status() == WL_CONNECTED) {
    if (mqttClient.connected()) {
      mqttClient.loop();
    } else if (now - lastMqttReconnectMs >= MQTT_RECONNECT_MS) {
      lastMqttReconnectMs = now;
      connectMqtt();
    }
  }

  if (switchModeRequested) {
    switchModeRequested = false;
    switchDeviceMode(MODE_BLUETOOTH);
    return;
  }

  // Persist and publish any config updates received over MQTT
  applyPendingConfigUpdates();

  // Apply pending MQTT volume command
  if (pendingVolume >= 0) {
    if (pendingVolume != currentVolume) {
      currentVolume = pendingVolume;
      volumeUpdated = true;
    }
    pendingVolume = -1;
  }

  if (volumeUpdated) {
    if (audio != nullptr) {
      audio->setVolume(currentVolume);
    }
    Serial.print("Volume set to ");
    Serial.print(currentVolume);
    Serial.println("%");
    stateDirty = true;
  }

  // Apply playback / station commands (physical buttons take precedence)
  if (channelDirection != 0) {
    streamChangeRequested = false;
    pendingCommand = CMD_NONE;
    int targetCh = findNextConfiguredChannel(currentChannelNumber, channelDirection);
    if (targetCh > 0) {
      connectChannel(targetCh, true);
    } else {
      Serial.println("No configured stations available");
    }
  } else if (togglePlaybackPressed) {
    streamChangeRequested = false;
    pendingCommand = CMD_NONE;
    if (isPlaying) {
      stopPlayback();
    } else if (currentStream.length() > 0) {
      playStreamUrl(currentStream);
    } else {
      int ch = findStartupChannel();
      if (ch > 0) connectChannel(ch, false);
    }
  } else if (pendingCommand != CMD_NONE) {
    PlaybackCommand cmd = pendingCommand;
    pendingCommand = CMD_NONE;

    switch (cmd) {
      case CMD_STOP:
        stopPlayback();
        break;
      case CMD_PLAY:
        if (!isPlaying || (audio != nullptr && !audio->isRunning())) {
          if (currentStream.length() > 0) {
            playStreamUrl(currentStream);
          } else {
            int ch = findStartupChannel();
            if (ch > 0) connectChannel(ch, false);
          }
        }
        break;
      case CMD_TOGGLE:
        if (isPlaying) {
          stopPlayback();
        } else if (currentStream.length() > 0) {
          playStreamUrl(currentStream);
        } else {
          int ch = findStartupChannel();
          if (ch > 0) connectChannel(ch, false);
        }
        break;
      case CMD_NEXT: {
        int nextCh = findNextConfiguredChannel(currentChannelNumber, 1);
        if (nextCh > 0) connectChannel(nextCh, true);
        break;
      }
      case CMD_PREV: {
        int prevCh = findNextConfiguredChannel(currentChannelNumber, -1);
        if (prevCh > 0) connectChannel(prevCh, true);
        break;
      }
      default:
        break;
    }
  } else if (streamChangeRequested) {
    String nextUrl = pendingStream;
    int ch = pendingChannel;
    streamChangeRequested = false;
    pendingChannel = 0;
    if (ch > 0) {
      connectChannel(ch, true);
    } else {
      playStreamUrl(nextUrl);
    }
  }

  // Publish state immediately on change, or periodically for diagnostics
  if (stateDirty || (now - lastHeartbeatMs >= STATUS_HEARTBEAT_MS)) {
    publishState();
  }

  // Stream health & auto-reconnect watchdog (throttled to avoid loop overhead)
  if (isPlaying && (now - lastWatchdogCheckMs >= STREAM_WATCHDOG_INTERVAL_MS)) {
    lastWatchdogCheckMs = now;

    if (WiFi.status() != WL_CONNECTED) {
      streamHealthySinceMs = 0;
      if (now - lastWifiReconnectMs >= WIFI_RECONNECT_INTERVAL_MS) {
        lastWifiReconnectMs = now;
        Serial.println("WiFi disconnected -> reconnecting...");
        WiFi.reconnect();
      }
    } else if (streamLost || (audio != nullptr && !audio->isRunning())) {
      streamHealthySinceMs = 0;
      if (now - lastReconnectAttemptMs >= reconnectDelayMs) {
        lastReconnectAttemptMs = now;
        streamLost = false;

        String targetUrl = currentStream;
        if (targetUrl.length() == 0) {
          targetUrl = getChannelUrl(currentChannelNumber);
        }

        if (targetUrl.length() > 0 && audio != nullptr) {
          Serial.print("Stream lost -> reconnecting (next retry in ");
          Serial.print(reconnectDelayMs / 1000);
          Serial.print("s): ");
          Serial.println(targetUrl);
          audio->stopSong();
          audio->connecttohost(targetUrl.c_str());
        } else {
          isPlaying = false;
          stateDirty = true;
        }

        reconnectDelayMs = min(reconnectDelayMs * 2, (unsigned long)STREAM_RECONNECT_MAX_MS);
      }
    } else {
      if (streamHealthySinceMs == 0) {
        streamHealthySinceMs = now;
      } else if (reconnectDelayMs != STREAM_RECONNECT_INITIAL_MS &&
                 (now - streamHealthySinceMs >= STREAM_STABLE_RESET_MS)) {
        reconnectDelayMs = STREAM_RECONNECT_INITIAL_MS;
      }
    }
  }

  // Update onboard blue LED: blink while connecting Wi-Fi/stream, solid when steady, off when idle
  if (WiFi.status() != WL_CONNECTED) {
    updateStatusLed(LED_BLINK);
  } else if (!isPlaying) {
    updateStatusLed(LED_OFF);
  } else if (streamLost || audio == nullptr || !audio->isRunning()) {
    updateStatusLed(LED_BLINK);
  } else {
    updateStatusLed(LED_SOLID);
  }
}

void loopBluetoothMode() {
  modeBtn.loop();
  playPauseBtn.loop();
  upVolBtn.loop();
  downVolBtn.loop();

  updateStatusLed((a2dpSink != nullptr && a2dpSink->is_connected()) ? LED_SOLID : LED_BLINK);

  if (pendingBtTone != BT_TONE_NONE && static_cast<long>(millis() - pendingBtToneAtMs) >= 0) {
    BtToneEvent ev = pendingBtTone;
    pendingBtTone = BT_TONE_NONE;
    playBtStatusBlip(ev == BT_TONE_CONNECT);
  }

  if (modeBtn.isReleased()) {
    Serial.println("Mode button pressed -> switching to Radio Mode");
    switchDeviceMode(MODE_RADIO);
    return;
  }

  if (playPauseBtn.isReleased() && a2dpSink != nullptr && a2dpSink->is_connected()) {
    if (a2dpSink->get_audio_state() == ESP_A2D_AUDIO_STATE_STARTED) {
      Serial.println("Bluetooth: Pause");
      a2dpSink->pause();
    } else {
      Serial.println("Bluetooth: Play");
      a2dpSink->play();
    }
  }

  ButtonEvent upEvt = pollHoldButton(upVolBtn, upVolHoldState);
  if (upEvt == BTN_SHORT_PRESS && a2dpSink != nullptr) {
    int cur = a2dpSink->get_volume();
    int next = constrain(cur + BT_VOLUME_BUTTON_STEP, 0, BT_VOLUME_MAX);
    a2dpSink->set_volume(static_cast<uint8_t>(next));
    Serial.print("Bluetooth volume set to ");
    Serial.print(next);
    Serial.println("/127");
  } else if (upEvt == BTN_LONG_PRESS && a2dpSink != nullptr && a2dpSink->is_connected()) {
    Serial.println("Bluetooth: Next track");
    a2dpSink->next();
  }

  ButtonEvent downEvt = pollHoldButton(downVolBtn, downVolHoldState);
  if (downEvt == BTN_SHORT_PRESS && a2dpSink != nullptr) {
    int cur = a2dpSink->get_volume();
    int next = constrain(cur - BT_VOLUME_BUTTON_STEP, 0, BT_VOLUME_MAX);
    a2dpSink->set_volume(static_cast<uint8_t>(next));
    Serial.print("Bluetooth volume set to ");
    Serial.print(next);
    Serial.println("/127");
  } else if (downEvt == BTN_LONG_PRESS && a2dpSink != nullptr && a2dpSink->is_connected()) {
    Serial.println("Bluetooth: Previous track");
    a2dpSink->previous();
  }

  delay(10);
}

void playVoicePrompt(const int16_t* samples, size_t sampleCount, int volumePercent) {
  i2s_config_t promptI2sConfig = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX),
    .sample_rate = VOICE_PROMPT_SAMPLE_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT,
    .channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT,
    .communication_format = (i2s_comm_format_t)I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count = 6,
    .dma_buf_len = 256,
    .use_apll = false,
    .tx_desc_auto_clear = true,
    .fixed_mclk = 0,
    .mclk_multiple = I2S_MCLK_MULTIPLE_DEFAULT,
    .bits_per_chan = I2S_BITS_PER_CHAN_DEFAULT
  };

  i2s_pin_config_t pinConfig = {
    .mck_io_num = I2S_PIN_NO_CHANGE,
    .bck_io_num = I2S_BCLK,
    .ws_io_num = I2S_LRC,
    .data_out_num = I2S_DOUT,
    .data_in_num = I2S_PIN_NO_CHANGE
  };

  if (i2s_driver_install(I2S_NUM_0, &promptI2sConfig, 0, nullptr) != ESP_OK) {
    return;
  }
  i2s_set_pin(I2S_NUM_0, &pinConfig);
  i2s_zero_dma_buffer(I2S_NUM_0);
  streamVoiceSamplesToI2s(samples, sampleCount, volumePercent);
  i2s_driver_uninstall(I2S_NUM_0);
}

void setup() {
  Serial.begin(115200);
  setupButtons();
  loadSettingsFromNVS();

  if (deviceMode == MODE_BLUETOOTH) {
    Serial.println("Announcing: Bluetooth mode");
    playVoicePrompt(voice_bluetooth_mode, voice_bluetooth_mode_len, initialVolume);
    setupBluetoothMode();
  } else {
    Serial.println("Announcing: Radio mode");
    playVoicePrompt(voice_radio_mode, voice_radio_mode_len, initialVolume);
    setupRadioMode();
  }
}

void loop() {
  if (deviceMode == MODE_BLUETOOTH) {
    loopBluetoothMode();
  } else {
    loopRadioMode();
  }
}

void audio_info(const char *info) {
  Serial.print("info        ");
  Serial.println(info);

  if (isPlaying && strstr(info, "slow stream") != nullptr) {
    unsigned long now = millis();
    if (slowStreamWindowStartMs == 0 || (now - slowStreamWindowStartMs > SLOW_STREAM_WINDOW_MS)) {
      slowStreamWindowStartMs = now;
      slowStreamCount = 1;
    } else {
      slowStreamCount++;
      if (slowStreamCount >= SLOW_STREAM_THRESHOLD) {
        Serial.println("Persistent slow stream detected -> scheduling reconnect");
        slowStreamCount = 0;
        slowStreamWindowStartMs = 0;
        streamLost = true;
      }
    }
  }
}

void audio_eof_stream(const char *info) {
  Serial.print("eof_stream  ");
  Serial.println(info);
  streamLost = true;
}
