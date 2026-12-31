#include <Arduino.h>
#include <WiFi.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <Audio.h>
#include <ezButton.h>
#include "src/config.h"

// network hostname & MQTT topics
#define HOSTNAME                     "esp32-radio"
#define MQTT_BASE_TOPIC              "esp32_radio"
#define MQTT_AVAIL_TOPIC             MQTT_BASE_TOPIC "/availability"
#define MQTT_STATE_TOPIC             MQTT_BASE_TOPIC "/state"
#define MQTT_CMD_PLAYBACK_TOPIC      MQTT_BASE_TOPIC "/cmd/playback"
#define MQTT_CMD_VOLUME_TOPIC        MQTT_BASE_TOPIC "/cmd/volume"
#define MQTT_CMD_STATION_TOPIC       MQTT_BASE_TOPIC "/cmd/station"
#define MQTT_CMD_STREAM_TOPIC        MQTT_BASE_TOPIC "/cmd/stream"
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

// audio buffering & reconnect tuning (tuned for non-PSRAM ESP32-WROOM)
#define AUDIO_RAM_BUFFER_SIZE        49152  // 48 KB (3x default 16 KB)
#define HTTP_CONNECT_TIMEOUT_MS      1500   // default 250 ms is too aggressive
#define SSL_CONNECT_TIMEOUT_MS       5000   // allow slower TLS handshakes
#define STREAM_WATCHDOG_INTERVAL_MS  250
#define STREAM_RECONNECT_INITIAL_MS  3000
#define STREAM_RECONNECT_MAX_MS      15000
#define STREAM_STABLE_RESET_MS       15000
#define SLOW_STREAM_WINDOW_MS        15000
#define SLOW_STREAM_THRESHOLD        5      // reconnect if >=5 slow warnings within window
#define WIFI_RECONNECT_INTERVAL_MS   10000

// define pins for buttons
#define CHAN_UP_PIN                  5   // increases channel number
#define CHAN_DOWN_PIN                17  // decreases channel number
#define VOL_UP_PIN                   16  // increases volume
#define VOL_DOWN_PIN                 4   // decreases volume
#define DEBOUNCE_TIME                50  // button debounce time

// stream channels
#define NUMBER_OF_CHANNELS           8
#define START_CHAN                   1
#define MAX_STATION_NAME_LEN         40
#define MAX_STATION_URL_LEN          255

struct RadioStation {
  String name;
  String url;
};

// create buttons
ezButton upChanBtn(CHAN_UP_PIN);
ezButton downChanBtn(CHAN_DOWN_PIN);
ezButton upVolBtn(VOL_UP_PIN);
ezButton downVolBtn(VOL_DOWN_PIN);

// storage, network, MQTT, and audio objects
Preferences prefs;
WiFiClient mqttNetClient;
PubSubClient mqttClient(mqttNetClient);
Audio audio;

enum PlaybackCommand {
  CMD_NONE = 0,
  CMD_PLAY,
  CMD_STOP,
  CMD_TOGGLE,
  CMD_NEXT,
  CMD_PREV
};

// Persistent settings (loaded from NVS on boot, editable via Home Assistant MQTT)
int initialVolume = DEFAULT_INITIAL_VOLUME;
RadioStation stations[NUMBER_OF_CHANNELS];

// Runtime playback state (all accessed from loop())
int currentVolume = DEFAULT_INITIAL_VOLUME;
int currentChannelNumber = START_CHAN;
String currentStream = "";
bool isPlaying = false;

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
  prefs.begin(NVS_NAMESPACE, true);
  initialVolume = constrain(prefs.getInt("init_vol", DEFAULT_INITIAL_VOLUME), 0, VOLUME_CONTROL_STEPS);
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
  Serial.print("Loaded initial volume from NVS: ");
  Serial.print(initialVolume);
  Serial.println("%");
  for (int i = 0; i < NUMBER_OF_CHANNELS; i++) {
    Serial.print("  Slot ");
    Serial.print(i + 1);
    Serial.print(": ");
    Serial.print(stations[i].name);
    Serial.print(" -> ");
    Serial.println(stations[i].url.length() > 0 ? stations[i].url : "(not configured)");
  }
}

void saveInitialVolumeToNVS(int val) {
  prefs.begin(NVS_NAMESPACE, false);
  prefs.putInt("init_vol", val);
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

const String& getChannelUrl(int channel) {
  static const String empty = "";
  if (channel < 1 || channel > NUMBER_OF_CHANNELS) {
    return empty;
  }
  return stations[channel - 1].url;
}

int parseStationSelection(const String& value) {
  // Match configured station name (case-insensitive)
  for (int i = 0; i < NUMBER_OF_CHANNELS; i++) {
    if (stations[i].name.equalsIgnoreCase(value)) {
      return i + 1;
    }
  }
  // Also accept slot aliases ("1".."4" or "radio1".."radio4")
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

  if (strcmp(topic, MQTT_CMD_PLAYBACK_TOPIC) == 0) {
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
    // Check station config topics: esp32_radio/cmd/config/station/<1..4>/(name|url)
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

  // increase input buffer and connection timeouts before first connecttohost()
  audio.setBufsize(AUDIO_RAM_BUFFER_SIZE, -1);
  audio.setConnectionTimeout(HTTP_CONNECT_TIMEOUT_MS, SSL_CONNECT_TIMEOUT_MS);

  // configure the I2S output pins
  audio.setPinout(I2S_BCLK, I2S_LRC, I2S_DOUT);

  // set the initial volume level (loaded from NVS)
  currentVolume = constrain(initialVolume, 0, VOLUME_CONTROL_STEPS);
  audio.setVolumeSteps(VOLUME_CONTROL_STEPS);
  audio.setVolume(currentVolume);
  Serial.print("Initial volume set at ");
  Serial.print(currentVolume);
  Serial.println("%");
}

void playStreamUrl(const String& url) {
  if (url.length() == 0) {
    return;
  }
  currentStream = url;
  isPlaying = true;
  resetReconnectWatchdog();
  Serial.println("Playing stream: " + url);
  audio.connecttohost(url.c_str());
  stateDirty = true;
}

void connectChannel(int channel) {
  const String& url = getChannelUrl(channel);
  if (url.length() == 0) {
    Serial.print("Channel #");
    Serial.print(channel);
    Serial.println(" has no URL configured");
    return;
  }
  currentChannelNumber = channel;
  Serial.print("Playing Channel #");
  Serial.print(currentChannelNumber);
  Serial.print(" (");
  Serial.print(stations[channel - 1].name);
  Serial.println(")");
  playStreamUrl(url);
}

void stopPlayback() {
  Serial.println("Stopping playback");
  audio.stopSong();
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

        // If this slot is currently active & playing, switch to its updated URL immediately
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

void setup() {
  Serial.begin(115200);
  loadSettingsFromNVS();

  WiFi.mode(WIFI_STA);
  WiFi.setHostname(HOSTNAME);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);
  WiFi.begin(ssid, password);
  while (WiFi.status() != WL_CONNECTED) delay(500);
  WiFi.setSleep(false); // keep modem sleep disabled to avoid audio dropouts

  Serial.print("IP Address: ");
  Serial.println(WiFi.localIP());
  Serial.print("WiFi RSSI: ");
  Serial.print(WiFi.RSSI());
  Serial.println(" dBm");

  setupAudio();
  Serial.println("------- Audio Setup Complete -------");

  // define pinmode for buttons
  pinMode(CHAN_UP_PIN, INPUT_PULLUP);
  pinMode(CHAN_DOWN_PIN, INPUT_PULLUP);
  pinMode(VOL_UP_PIN, INPUT_PULLUP);
  pinMode(VOL_DOWN_PIN, INPUT_PULLUP);

  // set debounce time for buttons
  upChanBtn.setDebounceTime(DEBOUNCE_TIME);
  downChanBtn.setDebounceTime(DEBOUNCE_TIME);
  upVolBtn.setDebounceTime(DEBOUNCE_TIME);
  downVolBtn.setDebounceTime(DEBOUNCE_TIME);

  // configure MQTT client
  mqttClient.setServer(mqtt_host, mqtt_port);
  mqttClient.setBufferSize(MQTT_BUFFER_SIZE);
  mqttClient.setSocketTimeout(MQTT_SOCKET_TIMEOUT_S);
  mqttClient.setCallback(mqttCallback);

  int initialChannel = findFirstConfiguredChannel();
  if (initialChannel > 0) {
    connectChannel(initialChannel);
  } else {
    Serial.print("No radio stations configured yet — configure Station 1-");
    Serial.print(NUMBER_OF_CHANNELS);
    Serial.println(" URLs in Home Assistant.");
  }

  connectMqtt();
  lastMqttReconnectMs = millis();
}

void loop() {
  audio.loop();

  unsigned long now = millis();

  // Keep MQTT alive without blocking playback
  if (WiFi.status() == WL_CONNECTED) {
    if (mqttClient.connected()) {
      mqttClient.loop();
    } else if (now - lastMqttReconnectMs >= MQTT_RECONNECT_MS) {
      lastMqttReconnectMs = now;
      connectMqtt();
    }
  }

  // Persist and publish any config updates received over MQTT
  applyPendingConfigUpdates();

  // Handle physical buttons
  int channelDirection = 0;
  bool volumeUpdated = false;

  upChanBtn.loop();
  downChanBtn.loop();
  upVolBtn.loop();
  downVolBtn.loop();

  if (upChanBtn.isReleased()) {
    Serial.println("Up channel button pressed");
    channelDirection = 1;
  }

  if (downChanBtn.isReleased()) {
    Serial.println("Down channel button pressed");
    channelDirection = -1;
  }

  if (upVolBtn.isReleased()) {
    Serial.println("Up volume button pressed");
    int newVolume = constrain(currentVolume + VOLUME_BUTTON_STEP, 0, VOLUME_CONTROL_STEPS);
    if (newVolume != currentVolume) {
      currentVolume = newVolume;
      volumeUpdated = true;
    }
  }

  if (downVolBtn.isReleased()) {
    Serial.println("Down volume button pressed");
    int newVolume = constrain(currentVolume - VOLUME_BUTTON_STEP, 0, VOLUME_CONTROL_STEPS);
    if (newVolume != currentVolume) {
      currentVolume = newVolume;
      volumeUpdated = true;
    }
  }

  // Apply pending MQTT volume command
  if (pendingVolume >= 0) {
    if (pendingVolume != currentVolume) {
      currentVolume = pendingVolume;
      volumeUpdated = true;
    }
    pendingVolume = -1;
  }

  if (volumeUpdated) {
    audio.setVolume(currentVolume);
    Serial.print("Volume set to ");
    Serial.print(currentVolume);
    Serial.println("%");
    stateDirty = true;
  }

  // Apply playback / station commands (physical buttons take precedence)
  if (channelDirection != 0) {
    streamChangeRequested = false;
    pendingCommand = CMD_NONE;
    int nextCh = findNextConfiguredChannel(currentChannelNumber, channelDirection);
    if (nextCh > 0) {
      connectChannel(nextCh);
    } else {
      Serial.println("No configured stations available");
    }
  } else if (pendingCommand != CMD_NONE) {
    PlaybackCommand cmd = pendingCommand;
    pendingCommand = CMD_NONE;

    switch (cmd) {
      case CMD_STOP:
        stopPlayback();
        break;
      case CMD_PLAY:
        if (!isPlaying || !audio.isRunning()) {
          if (currentStream.length() > 0) {
            playStreamUrl(currentStream);
          } else {
            int ch = findFirstConfiguredChannel();
            if (ch > 0) connectChannel(ch);
          }
        }
        break;
      case CMD_TOGGLE:
        if (isPlaying) {
          stopPlayback();
        } else if (currentStream.length() > 0) {
          playStreamUrl(currentStream);
        } else {
          int ch = findFirstConfiguredChannel();
          if (ch > 0) connectChannel(ch);
        }
        break;
      case CMD_NEXT: {
        int nextCh = findNextConfiguredChannel(currentChannelNumber, 1);
        if (nextCh > 0) connectChannel(nextCh);
        break;
      }
      case CMD_PREV: {
        int prevCh = findNextConfiguredChannel(currentChannelNumber, -1);
        if (prevCh > 0) connectChannel(prevCh);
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
      currentChannelNumber = ch;
    }
    playStreamUrl(nextUrl);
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
    } else if (streamLost || !audio.isRunning()) {
      streamHealthySinceMs = 0;
      if (now - lastReconnectAttemptMs >= reconnectDelayMs) {
        lastReconnectAttemptMs = now;
        streamLost = false;

        String targetUrl = currentStream;
        if (targetUrl.length() == 0) {
          targetUrl = getChannelUrl(currentChannelNumber);
        }

        if (targetUrl.length() > 0) {
          Serial.print("Stream lost -> reconnecting (next retry in ");
          Serial.print(reconnectDelayMs / 1000);
          Serial.print("s): ");
          Serial.println(targetUrl);
          audio.stopSong();
          audio.connecttohost(targetUrl.c_str());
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
