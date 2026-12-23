// Tiered RAM history and alarm event log. Pure C++ (no Arduino, no locking):
// the caller serialises access. One allocation per tier in begin().
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "ofs_types.h"

namespace history {

constexpr int16_t NO_SIGNAL = -32768;       // avg: no valid signal during the step
constexpr int16_t NO_MEASUREMENT = -32767;  // avg: device was not measuring
constexpr int TIERS = 3;
constexpr float UNIT_HZ = 0.0002f;          // record unit: 0.2 mHz
constexpr int16_t RANGE_LIMIT = 32000;      // offsets are clamped to +-6.4 Hz

#pragma pack(push, 1)
struct Rec0 { int16_t mn, avg, mx; };                           // 6 bytes
struct Rec1 { int16_t mn, avg, mx; uint8_t cov; uint8_t rocof; };  // 8 bytes
#pragma pack(pop)
static_assert(sizeof(Rec0) == 6 && sizeof(Rec1) == 8, "record layout");

struct TierSpec { uint16_t stepS; uint16_t recSize; uint32_t capacity; };
extern const TierSpec SPECS[TIERS];

// Hz -> record units (offset from 50 Hz), clamped.
int16_t toUnits(float hz);
// Fills `out` (recSize bytes) with a "no measurement" record.
void fillGap(int tier, uint8_t* out);

struct TierInfo { uint16_t stepS; uint16_t recSize; uint32_t capacity; uint32_t count; uint32_t oldestUp; };

class Tiers {
public:
    ~Tiers();
    // Allocates; false on out of memory. Buffers are only accessed in aligned 32-bit
    // words when a tier has 8-byte records, so `alloc32` may return memory without
    // byte access (ESP32 instruction RAM). It must not be cleared; nullptr = use heap.
    using Alloc32 = void* (*)(size_t bytes);
    // fineCap: fewer records for the finest tier, 0 = SPECS.
    bool begin(Alloc32 alloc32 = nullptr, uint32_t fineCap = 0);
    uint32_t capacity(int tier) const { return cap_[tier]; }
    size_t bytes() const;          // allocated record memory
    // Push rate in Hz, only used for the coverage value.
    void setRate(uint32_t hz) { if (hz) rate_ = hz; }
    // One sample. `units` = offset in 0.2 mHz (ignored if !valid),
    // `rocofHzS` = |RoCoF|. upMs may jump arbitrarily forward.
    void push(uint64_t upMs, bool valid, int16_t units, float rocofHzS);
    TierInfo info(int tier) const;
    // Copies finished records of the step that contains `fromUp` (or the oldest
    // available one) and all later ones. Returns the record count; `firstUp`
    // is the start of the first record.
    size_t read(int tier, uint32_t fromUp, uint8_t* out, size_t maxRecs, uint32_t& firstUp) const;
    // Lowest and highest value since `fromUp`, the step in progress included.
    // False if there was no valid sample.
    bool range(int tier, uint32_t fromUp, int16_t& mn, int16_t& mx) const;
private:
    struct Acc {
        int64_t sum; uint32_t nValid, nTotal; int16_t mn, mx; uint8_t rocof;
    };
    struct Tier {
        uint8_t* buf = nullptr;
        uint64_t cur = 0, first = 0;  // slot in progress, oldest finished slot
        bool started = false;
        Acc acc;
    };
    Tier t_[TIERS];
    uint32_t cap_[TIERS] = {SPECS[0].capacity, SPECS[1].capacity, SPECS[2].capacity};
    uint32_t rate_ = 4;
    void finish(int i, uint8_t* rec) const;
    void writeSlot(int i, uint64_t slot, const uint8_t* rec);
    static void resetAcc(Acc& a);
};

// ---- Alarm events: ring of 64, oldest first inside.
class EventLog {
public:
    static constexpr size_t CAPACITY = 64;
    void apply(const ofs::AlarmTransition& t);
    size_t events(uint32_t beforeId, ofs::AlarmEvent* out, size_t max) const;  // newest first
    size_t count() const { return n_; }
    bool latestUnacked(ofs::AlarmEvent& out) const;
    size_t unacked() const;
    void ack(uint32_t id);  // 0 = all
    size_t ackEnded(uint32_t nowUp, uint32_t afterS);  // alarms that ended at least afterS ago; returns the number
    uint32_t generation() const { return gen_; }
private:
    ofs::AlarmEvent e_[CAPACITY];
    size_t n_ = 0;
    uint32_t gen_ = 0;
    int find(uint32_t id) const;
    void removeAt(size_t i);
};

// ---- Live ring
struct LiveSample { uint32_t seq; int32_t mHz10; };
class LiveRing {
public:
    static constexpr size_t CAPACITY = 240;
    void push(int32_t mHz10);  // INT32_MIN = invalid
    // Samples with seq > since, oldest first; at most `max` (continue with the last returned seq).
    // `lastSeq` is always the newest sequence number.
    size_t read(uint32_t since, LiveSample* out, size_t max, uint32_t& lastSeq) const;
private:
    LiveSample s_[CAPACITY];
    uint32_t seq_ = 0;
};

}  // namespace history
