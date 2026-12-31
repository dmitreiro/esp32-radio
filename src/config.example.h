// Copy this file to src/config.h and fill in your credentials & radio streams.
// src/config.h is gitignored by src/.gitignore.
#ifndef CONFIG_H
#define CONFIG_H

// WiFi credentials
const char* ssid = "YOUR_WIFI_SSID";
const char* password = "YOUR_WIFI_PASSWORD";

// MQTT broker (e.g. Mosquitto on Home Assistant server)
const char* mqtt_host = "192.168.1.100";
const int mqtt_port = 1883;
const char* mqtt_user = "mqttuser";
const char* mqtt_password = "YOUR_MQTT_PASSWORD";

// Preset radio streams
const char* radio1 = "https://corus.leanstream.co/CJKRFM-MP3";
const char* radio2 = "http://1.fm/tunestream/hits2000/listen.pls";
const char* radio3 = "https://webprod.sipse.com.mx:8080/kissfm/";
const char* radio4 = "http://stream.regenbogen2.de/bawue/aac-64/";

// Initial volume (0-100)
int volume = 23;

#endif // CONFIG_H
