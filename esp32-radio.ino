#include <Arduino.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <Audio.h>
#include <ezButton.h>
#include "src/config.h"

// network hostname & MQTT identifiers
#define HOSTNAME                 "esp32-radio"
#define MQTT_BASE_TOPIC          "esp32_radio"
#define MQTT_AVAIL_TOPIC         MQTT_BASE_TOPIC "/availability"
#define MQTT_STATE_TOPIC         MQTT_BASE_TOPIC "/state"
#define MQTT_CMD_PLAYBACK_TOPIC  MQTT_BASE_TOPIC "/cmd/playback"
#define MQTT_CMD_VOLUME_TOPIC    MQTT_BASE_TOPIC "/cmd/volume"
#define MQTT_CMD_STATION_TOPIC   MQTT_BASE_TOPIC "/cmd/station"
#define MQTT_CMD_STREAM_TOPIC    MQTT_BASE_TOPIC "/cmd/stream"
#define MQTT_BUFFER_SIZE         512
#define MQTT_SOCKET_TIMEOUT_S    2
#define MQTT_RECONNECT_MS        5000
#define STATUS_HEARTBEAT_MS      60000

// audio pins
#define I2S_DOUT                 25  // connect to DAC pin DIN
#define I2S_BCLK                 26  // connect to DAC pin BCK
#define I2S_LRC                  27  // connect to DAC pin LCK

// volume control
#define VOLUME_CONTROL_STEPS     100
#define VOLUME_BUTTON_STEP       3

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
#define CHAN_UP_PIN              5   // increases channel number
#define CHAN_DOWN_PIN            17  // decreases channel number
#define VOL_UP_PIN               16  // increases volume
#define VOL_DOWN_PIN             4   // decreases volume
#define DEBOUNCE_TIME            50  // button debounce time

// stream channels
#define NUMBER_OF_CHANNELS       4   // matches getChannelUrl() below
#define START_CHAN               1   // starting channel

// create buttons
ezButton upChanBtn(CHAN_UP_PIN);
ezButton downChanBtn(CHAN_DOWN_PIN);
ezButton upVolBtn(VOL_UP_PIN);
ezButton downVolBtn(VOL_DOWN_PIN);

// network, MQTT, and audio objects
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

// Radio playback state (all accessed from loop())
int currentChannelNumber = START_CHAN;
String currentStream = "";
bool isPlaying = false;

// Pending commands queued by mqttCallback() for execution in loop()
int pendingVolume = -1;
String pendingStream = "";
bool streamChangeRequested = false;
PlaybackCommand pendingCommand = CMD_NONE;
bool stateDirty = false;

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

const char* getChannelUrl(int channel) {
  switch (channel) {
    case 1: return radio1;
    case 2: return radio2;
    case 3: return radio3;
    case 4: return radio4;
    default: return nullptr;
  }
}

int parseRadioChannel(const String& radio) {
  if (radio == "radio1") return 1;
  if (radio == "radio2") return 2;
  if (radio == "radio3") return 3;
  if (radio == "radio4") return 4;
  return 0;
}

String getStationId(const String& streamUrl) {
  if (streamUrl == radio1) return "radio1";
  if (streamUrl == radio2) return "radio2";
  if (streamUrl == radio3) return "radio3";
  if (streamUrl == radio4) return "radio4";
  return "";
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
  String station = getStationId(currentStream);
  String json = "{";
  json += "\"playing\":" + String(isPlaying ? "true" : "false") + ",";
  json += "\"state\":\"" + String(isPlaying ? "playing" : "idle") + "\",";
  json += "\"volume\":" + String(volume) + ",";
  json += "\"volume_level\":" + String(volume / 100.0f, 2) + ",";
  json += "\"channel\":" + String(currentChannelNumber) + ",";
  json += "\"station\":\"" + station + "\",";
  json += "\"stream\":\"" + escapeJson(currentStream) + "\",";
  json += "\"ip\":\"" + WiFi.localIP().toString() + "\",";
  json += "\"rssi\":" + String(WiFi.RSSI()) + ",";
  json += "\"free_heap\":" + String(ESP.getFreeHeap());
  json += "}";

  mqttClient.publish(MQTT_STATE_TOPIC, json.c_str(), true);
  lastHeartbeatMs = millis();
  stateDirty = false;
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

  publishDiscoveryConfig(
    "select", "station",
    "\"name\":\"Station\","
    "\"stat_t\":\"" MQTT_STATE_TOPIC "\","
    "\"val_tpl\":\"{{ value_json.station }}\","
    "\"cmd_t\":\"" MQTT_CMD_STATION_TOPIC "\","
    "\"ops\":[\"radio1\",\"radio2\",\"radio3\",\"radio4\"],\"ic\":\"mdi:radio-tower\""
  );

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
    "\"ic\":\"mdi:web\""
  );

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
    int ch = parseRadioChannel(msg);
    const char* url = getChannelUrl(ch);
    if (url != nullptr) {
      currentChannelNumber = ch;
      pendingStream = url;
      streamChangeRequested = true;
      pendingCommand = CMD_NONE;
    }
  } else if (strcmp(topic, MQTT_CMD_STREAM_TOPIC) == 0) {
    if (msg.length() > 0) {
      pendingStream = msg;
      streamChangeRequested = true;
      pendingCommand = CMD_NONE;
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
    publishHomeAssistantDiscovery();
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

  // set the initial volume level
  volume = constrain(volume, 0, VOLUME_CONTROL_STEPS);
  audio.setVolumeSteps(VOLUME_CONTROL_STEPS);
  audio.setVolume(volume);
  Serial.print("Initial volume set at ");
  Serial.print(volume);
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
  const char* url = getChannelUrl(channel);
  if (url == nullptr) {
    return;
  }
  currentChannelNumber = channel;
  Serial.print("Playing Channel #");
  Serial.println(currentChannelNumber);
  playStreamUrl(String(url));
}

void stopPlayback() {
  Serial.println("Stopping playback");
  audio.stopSong();
  isPlaying = false;
  resetReconnectWatchdog();
  stateDirty = true;
}

void setup() {
  Serial.begin(115200);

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

  connectChannel(START_CHAN);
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

  // Handle physical buttons
  bool changingChannels = false;
  bool volumeUpdated = false;

  upChanBtn.loop();
  downChanBtn.loop();
  upVolBtn.loop();
  downVolBtn.loop();

  if (upChanBtn.isReleased()) {
    Serial.println("Up channel button pressed");
    changingChannels = true;
    currentChannelNumber++;
    if (currentChannelNumber > NUMBER_OF_CHANNELS) {
      currentChannelNumber = 1;
    }
  }

  if (downChanBtn.isReleased()) {
    Serial.println("Down channel button pressed");
    changingChannels = true;
    currentChannelNumber--;
    if (currentChannelNumber < 1) {
      currentChannelNumber = NUMBER_OF_CHANNELS;
    }
  }

  if (upVolBtn.isReleased()) {
    Serial.println("Up volume button pressed");
    int newVolume = constrain(volume + VOLUME_BUTTON_STEP, 0, VOLUME_CONTROL_STEPS);
    if (newVolume != volume) {
      volume = newVolume;
      volumeUpdated = true;
    }
  }

  if (downVolBtn.isReleased()) {
    Serial.println("Down volume button pressed");
    int newVolume = constrain(volume - VOLUME_BUTTON_STEP, 0, VOLUME_CONTROL_STEPS);
    if (newVolume != volume) {
      volume = newVolume;
      volumeUpdated = true;
    }
  }

  // Apply pending MQTT volume command
  if (pendingVolume >= 0) {
    if (pendingVolume != volume) {
      volume = pendingVolume;
      volumeUpdated = true;
    }
    pendingVolume = -1;
  }

  if (volumeUpdated) {
    audio.setVolume(volume);
    Serial.print("Volume set to ");
    Serial.print(volume);
    Serial.println("%");
    stateDirty = true;
  }

  // Apply playback / station commands (physical buttons take precedence)
  if (changingChannels) {
    streamChangeRequested = false;
    pendingCommand = CMD_NONE;
    connectChannel(currentChannelNumber);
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
            connectChannel(currentChannelNumber);
          }
        }
        break;
      case CMD_TOGGLE:
        if (isPlaying) {
          stopPlayback();
        } else if (currentStream.length() > 0) {
          playStreamUrl(currentStream);
        } else {
          connectChannel(currentChannelNumber);
        }
        break;
      case CMD_NEXT:
        currentChannelNumber++;
        if (currentChannelNumber > NUMBER_OF_CHANNELS) currentChannelNumber = 1;
        connectChannel(currentChannelNumber);
        break;
      case CMD_PREV:
        currentChannelNumber--;
        if (currentChannelNumber < 1) currentChannelNumber = NUMBER_OF_CHANNELS;
        connectChannel(currentChannelNumber);
        break;
      default:
        break;
    }
  } else if (streamChangeRequested) {
    String nextUrl = pendingStream;
    streamChangeRequested = false;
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
          const char* url = getChannelUrl(currentChannelNumber);
          if (url != nullptr) targetUrl = url;
        }

        if (targetUrl.length() > 0) {
          Serial.print("Stream lost -> reconnecting (next retry in ");
          Serial.print(reconnectDelayMs / 1000);
          Serial.print("s): ");
          Serial.println(targetUrl);
          audio.stopSong();
          audio.connecttohost(targetUrl.c_str());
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
