// Firmware update into the inactive slot, with rollback.
#pragma once
#include <Arduino.h>

namespace ota {

// Web server task only, in this order. sha256Hex: 64 digits or empty.
bool start(size_t size, const char* sha256Hex);
bool write(const uint8_t* data, size_t len);
bool finish();                 // verifies and selects the new slot; caller reboots
void abort();
const char* error();           // German, static

bool active();                 // other tasks reduce their load meanwhile
bool pendingVerify();          // new image, not yet confirmed
void confirm();                // supervisor: device ran healthy long enough
const char* runningPartition();

}  // namespace ota
