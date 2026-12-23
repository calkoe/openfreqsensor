// Alarm messages through a nearby MeshCore companion node (BLE client).
#pragma once
#include <Arduino.h>
#include "ofs_types.h"

namespace mesh_link {

void begin();                               // starts nothing if mesh.on is false
bool active();                              // Bluetooth is available (switched on at boot)
void alarm(const ofs::AlarmTransition& t);  // non-blocking
bool sendTest();                            // non-blocking; false if disabled or queue full
bool startScan();                           // false if disabled

struct Node { char name[33]; char addr[18]; uint8_t addrType; int8_t rssi; };
enum class ScanState : uint8_t { Idle, Running, Done };
ScanState scanState();
size_t scanResults(Node* out, size_t max);

}  // namespace mesh_link
