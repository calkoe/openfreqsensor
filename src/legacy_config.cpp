// One-time import of the compile-time configuration of version 1.x.
// This is the only file that may include config.h.
#include <string.h>
#include "settings.h"

// Explicit path: the ESP-IDF include directories contain other config.h files.
#if __has_include("../include/config.h")
#include "../include/config.h"

static bool isSet(const char* v) { return v[0] && strncmp(v, "your_", 5) != 0; }

[[maybe_unused]] static void put(char* dst, size_t size, const char* src) {
    if (!isSet(src) || strlen(src) >= size) return;
    memset(dst, 0, size);
    strcpy(dst, src);
}

bool importLegacyConfig(Settings& s) {
#ifdef WIFI_SSID
    if (isSet(WIFI_SSID)) {
        put(s.wifiSsid, sizeof s.wifiSsid, WIFI_SSID);
        put(s.wifiPass, sizeof s.wifiPass, WIFI_PASSWORD);
    }
#endif
#ifdef MQTT_SERVER
    if (isSet(MQTT_SERVER)) {
        put(s.mqttHost, sizeof s.mqttHost, MQTT_SERVER);
        put(s.mqttUser, sizeof s.mqttUser, MQTT_USERNAME);
        put(s.mqttPass, sizeof s.mqttPass, MQTT_PASSWORD);
        put(s.mqttTopic, sizeof s.mqttTopic, MQTT_TOPIC);
        put(s.sensorId, sizeof s.sensorId, SENSOR_ID);
        s.mqttPort = MQTT_PORT;
        s.mqttTls = (uint8_t)TlsMode::Insecure;  // 1.x always used unverified TLS
        s.mqttOn = true;
    }
#endif
    // Thresholds are deliberately not imported: the 1.x template had wrong
    // values for the emergency levels.
    return true;
}
#else
bool importLegacyConfig(Settings&) { return false; }
#endif
