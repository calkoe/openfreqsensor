// History and alarm events in RAM. All buffers are allocated once in begin().
// Writers: measure task. Readers: any task. Locks are only held while copying
// a few hundred bytes, never during I/O.
#pragma once
#include <Arduino.h>
#include "ofs_types.h"

namespace store {

bool begin(bool small);   // small: 15 instead of 30 min at 1 s, Bluetooth needs the memory

// Called for every estimate that carries EST_DISPLAY (4 Hz) and also at 4 Hz
// while there is no valid signal.
void push(const ofs::Estimate& est, uint64_t upMs);

// ---- Live samples: ring of the last ~60 s
struct LiveSample { uint32_t seq; int32_t mHz10; };  // 0.1 mHz offset from 50 Hz, INT32_MIN = invalid
size_t live(uint32_t sinceSeq, LiveSample* out, size_t max, uint32_t& lastSeq, uint64_t* lastMs = nullptr);

// ---- Tiered history
struct TierInfo { uint16_t stepS; uint16_t recSize; uint32_t capacity; uint32_t count; uint32_t oldestUp; };
constexpr int TIERS = 3;
TierInfo tierInfo(int tier);
// Copies raw records (layout: lib/history) starting at uptime `fromUp`.
// Returns the number of records; `firstUp` is the start of the first one.
size_t readTier(int tier, uint32_t fromUp, uint8_t* out, size_t maxBytes, uint32_t& firstUp);

// Lowest and highest frequency of the last `seconds` (up to about 51 h).
// False if there was no valid signal in that time.
bool range(uint32_t seconds, float& lo, float& hi);

// ---- Alarm events (newest first)
void apply(const ofs::AlarmTransition& t);     // measure task
size_t events(uint32_t beforeId, ofs::AlarmEvent* out, size_t max);  // beforeId 0 = newest
size_t eventCount();
bool latestUnacked(ofs::AlarmEvent& out);      // most severe one, then newest
void ack(uint32_t id);                         // 0 = all
size_t ackEnded(uint32_t afterS);                // auto-acknowledge alarms that are over
void setRate(uint32_t hz);                       // push rate
uint32_t eventGeneration();                    // changes whenever an event changed

}  // namespace store
