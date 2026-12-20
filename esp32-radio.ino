#include <Arduino.h>
#include <WiFi.h>
#include <Audio.h>
#include <ESPAsyncWebServer.h>
#include <ezButton.h>
#include "src/index_html.h"
#include "src/config.h"

// audio pins
#define I2S_DOUT      25  // connect to DAC pin DIN
#define I2S_BCLK      26  // connect to DAC pin BCK
#define I2S_LRC       27  // connect to DAC pin LCK

// volume control
#define VOLUME_CONTROL_STEPS  100
#define VOLUME  14

// define pins for buttons
#define CHAN_UP_PIN         5   // increases channel number
#define CHAN_DOWN_PIN       17  // decreases channel number
#define VOL_UP_PIN          16  // increases volume
#define VOL_DOWN_PIN        4   // decreases volume
#define DEBOUNCE_TIME 50        // button debounce time

// stream channels
#define NUMBER_OF_CHANNELS  4   // this should match the number of URLs found in the connect() function below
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

// Auxiliar variables to store the current output state
String output26State = "off";
String output27State = "off";

// Current time
unsigned long currentTime = millis();
// Previous time
unsigned long previousTime = 0; 
// Define timeout time in milliseconds (example: 2000ms = 2s)
const long timeoutTime = 2000;

int currentChannelNumber = START_CHAN; // starts channel list at 1

int initPotVol;
int sliderVol = volume;
int potVol;
int setpointVol;

// Radio stream links
String currentStream = "";
String pendingStream = "";
bool streamChangeRequested = false;
bool webVolumeChanged = false;
SemaphoreHandle_t stateMutex = nullptr;

const char* getChannelUrl(int channel) {
  switch (channel) {
    case 1: return radio1;
    case 2: return radio2;
    case 3: return radio3;
    case 4: return radio4;
    default: return nullptr;
  }
}

void setupAudio(){
  Serial.println("Setting I2S output pins and initial volume level...");

  // configure the I2S output pins
  audio.setPinout(I2S_BCLK, I2S_LRC, I2S_DOUT);

  //set the initial volume level
  volume = constrain(volume, 0, VOLUME_CONTROL_STEPS);
  audio.setVolumeSteps(VOLUME_CONTROL_STEPS);
  audio.setVolume(volume);
  Serial.print("Inital volume set at ");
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
    xSemaphoreGive(stateMutex);
  } else {
    currentStream = url;
  }
  (*audio).connecttohost(url);
}

void setup() {
  Serial.begin(115200);
  stateMutex = xSemaphoreCreateMutex();
  WiFi.begin(ssid, password);
  while (WiFi.status() != WL_CONNECTED) delay(1500);

  // Print the IP address
  Serial.print("IP Address: ");
  Serial.println(WiFi.localIP());
  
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
  server.on("/setVolume", HTTP_GET, [](AsyncWebServerRequest *request){
    if (!request->hasParam("value")) {
      request->send(400, "text/plain", "Missing value");
      return;
    }
    int requestedVol = constrain(request->getParam("value")->value().toInt(), 0, VOLUME_CONTROL_STEPS);
    if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
      sliderVol = requestedVol;
      webVolumeChanged = true;
      xSemaphoreGive(stateMutex);
    }
    Serial.println("Web volume set to: " + String(requestedVol));
    request->send(200, "text/plain", "OK");
  });

  // Endpoint to set the radio stream
  server.on("/setStream", HTTP_GET, [](AsyncWebServerRequest *request){
    if (!request->hasParam("radio")) {
      request->send(400, "text/plain", "Missing radio");
      return;
    }
    String radio = request->getParam("radio")->value();
    int channel = 0;
    if (radio == "radio1") channel = 1;
    else if (radio == "radio2") channel = 2;
    else if (radio == "radio3") channel = 3;
    else if (radio == "radio4") channel = 4;

    const char* url = getChannelUrl(channel);
    if (url == nullptr) {
      request->send(400, "text/plain", "Invalid radio");
      return;
    }

    if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
      pendingStream = url;
      currentChannelNumber = channel;
      streamChangeRequested = true;
      xSemaphoreGive(stateMutex);
    }
    Serial.println("Current stream set to: " + String(url));
    request->send(200, "text/plain", "OK");
  });

  // Endpoint to set custom stream
  server.on("/setCustomStream", HTTP_GET, [](AsyncWebServerRequest *request){
    if (!request->hasParam("link")) {
      request->send(400, "text/plain", "Missing link");
      return;
    }
    String link = request->getParam("link")->value();
    link.trim();
    if (link.length() == 0) {
      request->send(400, "text/plain", "Empty link");
      return;
    }

    if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
      pendingStream = link;
      streamChangeRequested = true;
      xSemaphoreGive(stateMutex);
    }
    Serial.println("Current stream set to: " + link);
    request->send(200, "text/plain", "OK");
  });

  // Endpoint to get the current stream
  server.on("/getCurrentStream", HTTP_GET, [](AsyncWebServerRequest *request){
    String activeStream = "";
    if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
      activeStream = streamChangeRequested ? pendingStream : currentStream;
      xSemaphoreGive(stateMutex);
    }
    String json = "{\"currentStream\":\"";
    if (activeStream == radio1) json += "radio1";
    else if (activeStream == radio2) json += "radio2";
    else if (activeStream == radio3) json += "radio3";
    else if (activeStream == radio4) json += "radio4";
    json += "\"}";
    request->send(200, "application/json", json);
  });

  // Start server
  server.begin();
}

void loop() {
  bool volumeUpdated = false;
  int targetVolume = volume;
  bool hasNewWebStream = false;
  String newStream = "";

  if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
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
  } else if (hasNewWebStream) {
    Serial.println("Playing stream: " + newStream);
    audio.connecttohost(newStream.c_str());
  }

  audio.loop();
}

void audio_info(const char *info){
  Serial.print("info        ");
  Serial.println(info);
}
