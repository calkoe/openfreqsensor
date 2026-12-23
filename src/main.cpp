#include <Arduino.h>
#include "app_state.h"
#include "config_store.h"
#include "syslog.h"

void setup() {
    Serial.begin(115200);
    syslog::begin();
    config::begin();
}

void loop() {
    app::serviceRequests();
    delay(100);
}
