// Copy this file to src/config.h and fill in your WiFi and MQTT credentials.
// src/config.h is gitignored by src/.gitignore.
//
// Initial volume and radio stations (name + URL) are configured in Home Assistant
// and persisted in the ESP32's NVS flash memory.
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

#endif // CONFIG_H
