// WiFi state machine, own access point, captive DNS and NTP.
// The net task is the only one that calls the WiFi API.
#pragma once
#include <Arduino.h>

namespace net {

void begin();

// Commands: non-blocking, callable from any task.
void setAp(bool on);            // manual access point; off also ends the fallback AP until the next outage
void newApPassword();           // generates, saves and restarts the AP
void connectNow();              // skip the backoff
void startScan();

// Test new credentials without saving them. They are stored only after an IP
// address was obtained; otherwise the old network is used again.
enum class TrialState : uint8_t { None, Running, Ok, Failed };
bool tryCredentials(const char* ssid, const char* pass);
TrialState trialState();

struct ScanEntry { char ssid[33]; int8_t rssi; uint8_t channel; bool open; };
enum class ScanState : uint8_t { Idle, Running, Done };
ScanState scanState();
size_t scanResults(ScanEntry* out, size_t max);

bool bleWanted();               // true if BLE is on: modem sleep must stay enabled

}  // namespace net
