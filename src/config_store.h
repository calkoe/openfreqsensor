// Persistent settings: two copies (A/B) with CRC in NVS. Flash is written only
// by save() and factoryReset().
#pragma once
#include <Arduino.h>
#include "settings.h"

namespace config {

void begin();                       // loads, migrates config.h, creates secrets
void get(Settings& out);            // consistent copy, any task (~1.2 KB)
bool save(const Settings& s);       // validated by the caller; no write if equal
bool factoryReset();                // erases everything, caller reboots

// Changes made with save(): increments on every real change. Tasks poll this
// (cheap, lock-free) and reload their settings when it moved.
uint32_t generation();

// Random string without look-alike characters (0/O, 1/l/I).
constexpr size_t RANDOM_PW_LEN = 8;
void randomPassword(char* out);  // out: RANDOM_PW_LEN + 1 bytes

}  // namespace config
