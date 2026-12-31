#include <Arduino.h>
#include <WiFi.h>
#include <ESPmDNS.h>
#include <Audio.h>
#include <ESPAsyncWebServer.h>
#include <ezButton.h>
#include "src/index_html.h"
#include "src/config.h"

// network hostname / mDNS name (http://esp32-radio.local)
#define HOSTNAME      "esp32-radio"

// audio pins
#define I2S_DOUT      25  // connect to DAC pin DIN
#define I2S_BCLK      26  // connect to DAC pin BCK
#define I2S_LRC       27  // connect to DAC pin LCK

// volume control
#define VOLUME_CONTROL_STEPS  100

// audio buffering & reconnect tuning (tuned for non-PSRAM ESP32-WROOM)
#define AUDIO_RAM_BUFFER_SIZE        32768  // 32 KB (2x default 16 KB; leaves contiguous heap for HTTPS TLS)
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
#define CHAN_UP_PIN         5   // increases channel number
#define CHAN_DOWN_PIN       17  // decreases channel number
#define VOL_UP_PIN          16  // increases volume
#define VOL_DOWN_PIN        4   // decreases volume
#define DEBOUNCE_TIME 50        // button debounce time

// stream channels
#define NUMBER_OF_CHANNELS  4   // this should match the number of URLs found in getChannelUrl() below
#define START_CHAN 1         // starting channel

// create buttons
ezButton upChanBtn(CHAN_UP_PIN);
ezButton downChanBtn(CHAN_DOWN_PIN);
ezButton upVolBtn(VOL_UP_PIN);
ezButton downVolBtn(VOL_DOWN_PIN);

// Create AsyncWebServer object on port 80
AsyncWebServer server(80);

// Create audio object
Audio audio;

int currentChannelNumber = START_CHAN; // starts channel list at 1
int sliderVol = volume;

enum PlaybackCommand {
  CMD_NONE = 0,
  CMD_PLAY,
  CMD_STOP
};

// Radio stream state (shared between loop and AsyncWebServer via stateMutex)
String currentStream = "";
String pendingStream = "";
bool streamChangeRequested = false;
bool webVolumeChanged = false;
bool isPlaying = false;
PlaybackCommand pendingCommand = CMD_NONE;
volatile bool webStateDirty = false;
SemaphoreHandle_t stateMutex = nullptr;

// Loop-thread playback health & reconnect watchdog state
bool desiredPlaying = false;
volatile bool streamLost = false;
unsigned long lastWatchdogCheckMs = 0;
unsigned long lastReconnectAttemptMs = 0;
unsigned long reconnectDelayMs = STREAM_RECONNECT_INITIAL_MS;
unsigned long streamHealthySinceMs = 0;
unsigned long lastWifiReconnectMs = 0;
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

const AsyncWebParameter* getRequestParam(AsyncWebServerRequest *request, const char *name) {
  if (request->hasParam(name)) return request->getParam(name);
  if (request->hasParam(name, true)) return request->getParam(name, true);
  return nullptr;
}

String buildStatusJson() {
  bool effectivePlaying = isPlaying;
  int effectiveVolume = volume;
  int effectiveChannel = currentChannelNumber;
  String effectiveStream = currentStream;

  if (stateMutex != nullptr && xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
    effectiveVolume = webVolumeChanged ? sliderVol : volume;
    effectiveChannel = currentChannelNumber;
    effectiveStream = streamChangeRequested ? pendingStream : currentStream;
    effectivePlaying = isPlaying;
    if (streamChangeRequested || pendingCommand == CMD_PLAY) {
      effectivePlaying = true;
    } else if (pendingCommand == CMD_STOP) {
      effectivePlaying = false;
    }
    xSemaphoreGive(stateMutex);
  }

  String station = getStationId(effectiveStream);
  String json = "{";
  json += "\"playing\":" + String(effectivePlaying ? "true" : "false") + ",";
  json += "\"state\":\"" + String(effectivePlaying ? "playing" : "idle") + "\",";
  json += "\"volume\":" + String(effectiveVolume) + ",";
  json += "\"volume_level\":" + String(effectiveVolume / 100.0f, 2) + ",";
  json += "\"channel\":" + String(effectiveChannel) + ",";
  json += "\"station\":\"" + station + "\",";
  json += "\"stream\":\"" + escapeJson(effectiveStream) + "\",";
  json += "\"ip\":\"" + WiFi.localIP().toString() + "\",";
  json += "\"rssi\":" + String(WiFi.RSSI()) + ",";
  json += "\"free_heap\":" + String(ESP.getFreeHeap());
  json += "}";
  return json;
}

void resetReconnectWatchdog() {
  streamLost = false;
  reconnectDelayMs = STREAM_RECONNECT_INITIAL_MS;
  lastReconnectAttemptMs = millis();
  streamHealthySinceMs = 0;
  slowStreamWindowStartMs = 0;
  slowStreamCount = 0;
}

void setupAudio(){
  Serial.println("Setting I2S output pins, audio buffer, and initial volume level...");

  // increase input buffer and connection timeouts before first connecttohost()
  audio.setBufsize(AUDIO_RAM_BUFFER_SIZE, -1);
  audio.setConnectionTimeout(HTTP_CONNECT_TIMEOUT_MS, SSL_CONNECT_TIMEOUT_MS);

  // configure the I2S output pins
  audio.setPinout(I2S_BCLK, I2S_LRC, I2S_DOUT);

  //set the initial volume level
  volume = constrain(volume, 0, VOLUME_CONTROL_STEPS);
  audio.setVolumeSteps(VOLUME_CONTROL_STEPS);
  audio.setVolume(volume);
  Serial.print("Initial volume set at ");
  Serial.print(volume);
  Serial.println("%");
}

// radio streams
void connect(Audio *audio, int channel) {
  const char* url = getChannelUrl(channel);
  if (url == nullptr) {
    return;
  }
  if (stateMutex != nullptr && xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
    currentStream = url;
    isPlaying = true;
    xSemaphoreGive(stateMutex);
  } else {
    currentStream = url;
    isPlaying = true;
  }
  desiredPlaying = true;
  resetReconnectWatchdog();
  (*audio).connecttohost(url);
}

void setup() {
  Serial.begin(115200);
  stateMutex = xSemaphoreCreateMutex();
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(HOSTNAME);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);
  WiFi.begin(ssid, password);
  while (WiFi.status() != WL_CONNECTED) delay(500);
  WiFi.setSleep(false); // keep modem sleep disabled to avoid audio dropouts

  // Print the IP address and signal strength
  Serial.print("IP Address: ");
  Serial.println(WiFi.localIP());
  Serial.print("WiFi RSSI: ");
  Serial.print(WiFi.RSSI());
  Serial.println(" dBm");

  if (MDNS.begin(HOSTNAME)) {
    MDNS.addService("http", "tcp", 80);
    Serial.println("mDNS responder started: http://" HOSTNAME ".local");
  }
  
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

  Serial.print("Playing Channel #");
  Serial.println(currentChannelNumber);
  connect(&audio, START_CHAN);

  // Serve the HTML page
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *request){
    request->send_P(200, "text/html", index_html);
  });

  // Full status JSON endpoint (for Home Assistant & Web UI)
  server.on("/status", HTTP_GET, [](AsyncWebServerRequest *request){
    request->send(200, "application/json", buildStatusJson());
  });

  // Endpoint to start or resume playback (optionally accepting radio or link param)
  server.on("/play", HTTP_GET | HTTP_POST, [](AsyncWebServerRequest *request){
    const AsyncWebParameter* radioParam = getRequestParam(request, "radio");
    const AsyncWebParameter* linkParam = getRequestParam(request, "link");

    if (radioParam != nullptr) {
      int channel = parseRadioChannel(radioParam->value());
      const char* url = getChannelUrl(channel);
      if (url == nullptr) {
        request->send(400, "text/plain", "Invalid radio");
        return;
      }
      if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
        pendingStream = url;
        currentChannelNumber = channel;
        streamChangeRequested = true;
        pendingCommand = CMD_NONE;
        webStateDirty = true;
        xSemaphoreGive(stateMutex);
      }
    } else if (linkParam != nullptr) {
      String link = linkParam->value();
      link.trim();
      if (link.length() == 0) {
        request->send(400, "text/plain", "Empty link");
        return;
      }
      if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
        pendingStream = link;
        streamChangeRequested = true;
        pendingCommand = CMD_NONE;
        webStateDirty = true;
        xSemaphoreGive(stateMutex);
      }
    } else {
      if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
        pendingCommand = CMD_PLAY;
        webStateDirty = true;
        xSemaphoreGive(stateMutex);
      }
    }
    Serial.println("Playback start requested");
    request->send(200, "application/json", buildStatusJson());
  });

  // Endpoint to stop playback
  server.on("/stop", HTTP_GET | HTTP_POST, [](AsyncWebServerRequest *request){
    if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
      streamChangeRequested = false;
      pendingCommand = CMD_STOP;
      webStateDirty = true;
      xSemaphoreGive(stateMutex);
    }
    Serial.println("Playback stop requested");
    request->send(200, "application/json", buildStatusJson());
  });

  // Endpoint to toggle play/stop
  server.on("/toggle", HTTP_GET | HTTP_POST, [](AsyncWebServerRequest *request){
    if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
      bool effectivePlaying = isPlaying;
      if (streamChangeRequested || pendingCommand == CMD_PLAY) effectivePlaying = true;
      else if (pendingCommand == CMD_STOP) effectivePlaying = false;

      if (effectivePlaying) {
        streamChangeRequested = false;
        pendingCommand = CMD_STOP;
      } else {
        pendingCommand = CMD_PLAY;
      }
      webStateDirty = true;
      xSemaphoreGive(stateMutex);
    }
    Serial.println("Playback toggle requested");
    request->send(200, "application/json", buildStatusJson());
  });

  // Endpoint to switch to next preset channel
  server.on("/next", HTTP_GET | HTTP_POST, [](AsyncWebServerRequest *request){
    if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
      currentChannelNumber++;
      if (currentChannelNumber > NUMBER_OF_CHANNELS) {
        currentChannelNumber = 1;
      }
      const char* url = getChannelUrl(currentChannelNumber);
      if (url != nullptr) {
        pendingStream = url;
        streamChangeRequested = true;
        pendingCommand = CMD_NONE;
        webStateDirty = true;
      }
      xSemaphoreGive(stateMutex);
    }
    Serial.println("Next channel requested");
    request->send(200, "application/json", buildStatusJson());
  });

  // Endpoint to switch to previous preset channel
  server.on("/prev", HTTP_GET | HTTP_POST, [](AsyncWebServerRequest *request){
    if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
      currentChannelNumber--;
      if (currentChannelNumber < 1) {
        currentChannelNumber = NUMBER_OF_CHANNELS;
      }
      const char* url = getChannelUrl(currentChannelNumber);
      if (url != nullptr) {
        pendingStream = url;
        streamChangeRequested = true;
        pendingCommand = CMD_NONE;
        webStateDirty = true;
      }
      xSemaphoreGive(stateMutex);
    }
    Serial.println("Previous channel requested");
    request->send(200, "application/json", buildStatusJson());
  });

  // Endpoint to get the current volume
  server.on("/getVolume", HTTP_GET, [](AsyncWebServerRequest *request){
    int currentVol = volume;
    if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
      currentVol = webVolumeChanged ? sliderVol : volume;
      xSemaphoreGive(stateMutex);
    }
    String json = "{\"volume\":" + String(currentVol) + "}";
    request->send(200, "application/json", json);
  });

  // Endpoint to set the volume
  server.on("/setVolume", HTTP_GET | HTTP_POST, [](AsyncWebServerRequest *request){
    const AsyncWebParameter* valueParam = getRequestParam(request, "value");
    if (valueParam == nullptr) {
      request->send(400, "text/plain", "Missing value");
      return;
    }
    int requestedVol = constrain(valueParam->value().toInt(), 0, VOLUME_CONTROL_STEPS);
    if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
      sliderVol = requestedVol;
      webVolumeChanged = true;
      webStateDirty = true;
      xSemaphoreGive(stateMutex);
    }
    Serial.println("Web volume set to: " + String(requestedVol));
    request->send(200, "application/json", buildStatusJson());
  });

  // Endpoint to set the radio stream
  server.on("/setStream", HTTP_GET | HTTP_POST, [](AsyncWebServerRequest *request){
    const AsyncWebParameter* radioParam = getRequestParam(request, "radio");
    if (radioParam == nullptr) {
      request->send(400, "text/plain", "Missing radio");
      return;
    }
    int channel = parseRadioChannel(radioParam->value());
    const char* url = getChannelUrl(channel);
    if (url == nullptr) {
      request->send(400, "text/plain", "Invalid radio");
      return;
    }

    if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
      pendingStream = url;
      currentChannelNumber = channel;
      streamChangeRequested = true;
      pendingCommand = CMD_NONE;
      webStateDirty = true;
      xSemaphoreGive(stateMutex);
    }
    Serial.println("Current stream set to: " + String(url));
    request->send(200, "application/json", buildStatusJson());
  });

  // Endpoint to set custom stream
  server.on("/setCustomStream", HTTP_GET | HTTP_POST, [](AsyncWebServerRequest *request){
    const AsyncWebParameter* linkParam = getRequestParam(request, "link");
    if (linkParam == nullptr) {
      request->send(400, "text/plain", "Missing link");
      return;
    }
    String link = linkParam->value();
    link.trim();
    if (link.length() == 0) {
      request->send(400, "text/plain", "Empty link");
      return;
    }

    if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
      pendingStream = link;
      streamChangeRequested = true;
      pendingCommand = CMD_NONE;
      webStateDirty = true;
      xSemaphoreGive(stateMutex);
    }
    Serial.println("Current stream set to: " + link);
    request->send(200, "application/json", buildStatusJson());
  });

  // Endpoint to get the current stream
  server.on("/getCurrentStream", HTTP_GET, [](AsyncWebServerRequest *request){
    String activeStream = "";
    if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
      activeStream = streamChangeRequested ? pendingStream : currentStream;
      xSemaphoreGive(stateMutex);
    }
    String json = "{\"currentStream\":\"" + getStationId(activeStream) + "\"}";
    request->send(200, "application/json", json);
  });

  // Start server
  server.begin();
}

void loop() {
  audio.loop();

  bool volumeUpdated = false;
  int targetVolume = 0;
  bool hasNewWebStream = false;
  String newStream = "";
  PlaybackCommand commandToRun = CMD_NONE;

  if (webStateDirty && xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
    webStateDirty = false;
    if (webVolumeChanged) {
      if (sliderVol != volume) {
        volume = sliderVol;
        volumeUpdated = true;
      }
      targetVolume = volume;
      webVolumeChanged = false;
    }
    if (streamChangeRequested) {
      newStream = pendingStream;
      currentStream = pendingStream;
      streamChangeRequested = false;
      hasNewWebStream = true;
    }
    if (pendingCommand != CMD_NONE) {
      commandToRun = pendingCommand;
      pendingCommand = CMD_NONE;
    }
    xSemaphoreGive(stateMutex);
  }

  bool changingChannels = false;

  upChanBtn.loop();
	downChanBtn.loop();
  upVolBtn.loop();
	downVolBtn.loop();

  if (upChanBtn.isReleased()) {
		Serial.println("Up channel button pressed");
    changingChannels = true;
    if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
      currentChannelNumber = currentChannelNumber + 1;
      if (currentChannelNumber > NUMBER_OF_CHANNELS){
        currentChannelNumber = 1;
      }
      xSemaphoreGive(stateMutex);
    }
  }

  if (downChanBtn.isReleased()) { 
    Serial.println("Down channel button pressed");
    changingChannels = true;
    if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
      currentChannelNumber = currentChannelNumber - 1;
      if (currentChannelNumber < 1){
        currentChannelNumber = NUMBER_OF_CHANNELS;
      }
      xSemaphoreGive(stateMutex);
    }
	}

  if (upVolBtn.isReleased()) {
		Serial.println("Up volume button pressed");
    if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
      int newVolume = constrain(volume + 3, 0, VOLUME_CONTROL_STEPS);
      if (newVolume != volume) {
        volume = newVolume;
        targetVolume = volume;
        volumeUpdated = true;
      }
      xSemaphoreGive(stateMutex);
    }
  }

  if (downVolBtn.isReleased()) { 
    Serial.println("Down volume button pressed");
    if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
      int newVolume = constrain(volume - 3, 0, VOLUME_CONTROL_STEPS);
      if (newVolume != volume) {
        volume = newVolume;
        targetVolume = volume;
        volumeUpdated = true;
      }
      xSemaphoreGive(stateMutex);
    }
	}

  if (volumeUpdated) {
    audio.setVolume(targetVolume);
    Serial.print("Volume set to ");
    Serial.print(targetVolume);
    Serial.println("%");
  }

  if (changingChannels){
    int targetChannel = START_CHAN;
    if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
      targetChannel = currentChannelNumber;
      xSemaphoreGive(stateMutex);
    }
    Serial.print("Playing Channel #");
    Serial.println(targetChannel);
    connect(&audio, targetChannel);
  } else if (commandToRun == CMD_STOP) {
    Serial.println("Stopping playback");
    audio.stopSong();
    desiredPlaying = false;
    resetReconnectWatchdog();
    if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
      isPlaying = false;
      xSemaphoreGive(stateMutex);
    }
  } else if (hasNewWebStream) {
    Serial.println("Playing stream: " + newStream);
    desiredPlaying = true;
    resetReconnectWatchdog();
    audio.connecttohost(newStream.c_str());
    if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
      isPlaying = true;
      xSemaphoreGive(stateMutex);
    }
  } else if (commandToRun == CMD_PLAY) {
    String resumeStream = "";
    int targetChannel = START_CHAN;
    bool alreadyPlaying = false;
    if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
      resumeStream = currentStream;
      targetChannel = currentChannelNumber;
      alreadyPlaying = isPlaying;
      xSemaphoreGive(stateMutex);
    }
    desiredPlaying = true;
    if (!alreadyPlaying || !audio.isRunning()) {
      resetReconnectWatchdog();
      if (resumeStream.length() > 0) {
        Serial.println("Resuming stream: " + resumeStream);
        audio.connecttohost(resumeStream.c_str());
        if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
          isPlaying = true;
          xSemaphoreGive(stateMutex);
        }
      } else {
        Serial.print("Playing Channel #");
        Serial.println(targetChannel);
        connect(&audio, targetChannel);
      }
    }
  }

  // Stream health & auto-reconnect watchdog (throttled to avoid loop overhead)
  unsigned long now = millis();
  if (desiredPlaying && (now - lastWatchdogCheckMs >= STREAM_WATCHDOG_INTERVAL_MS)) {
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

        String targetUrl = "";
        int fallbackChannel = START_CHAN;
        if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
          targetUrl = currentStream;
          fallbackChannel = currentChannelNumber;
          xSemaphoreGive(stateMutex);
        }
        if (targetUrl.length() == 0) {
          const char* url = getChannelUrl(fallbackChannel);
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

void audio_info(const char *info){
  Serial.print("info        ");
  Serial.println(info);

  if (desiredPlaying && strstr(info, "slow stream") != nullptr) {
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

void audio_eof_stream(const char *info){
  Serial.print("eof_stream  ");
  Serial.println(info);
  streamLost = true;
}
