// Optional: initial settings for the very first start.
//
// Normally you do not need this file. Without it the sensor opens its own
// access point and everything is configured in the web interface.
//
// To preset WiFi and MQTT, copy this file to include/config.h (ignored by git)
// and fill it in. The values are imported ONCE, when no stored settings exist;
// afterwards only the web interface counts. Files from version 1.x still work.
#ifndef CONFIG_H
#define CONFIG_H

#define WIFI_SSID "your_ssid"
#define WIFI_PASSWORD "your_password"

#define MQTT_SERVER "your_mqtt_server"
#define MQTT_PORT 8883                 // imported with TLS "insecure" like 1.x; change it in the web interface
#define MQTT_USERNAME "your_username"
#define MQTT_PASSWORD "your_password"
#define MQTT_TOPIC "public/freqsensor/your_id"
#define SENSOR_ID "freqsensor/your_id"

#endif
