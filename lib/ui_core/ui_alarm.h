// Alarm tracking for the UI: popup trigger, unacknowledged summary, buzzer pattern.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "ofs_types.h"

namespace ui {

struct LocalTime { int year, mon, day, hour, min, sec; };

// Everything the UI needs from the outside world besides the Model.
class UiEnv {
public:
    virtual ~UiEnv() {}
    virtual size_t eventCount() = 0;
    virtual bool eventAt(size_t idxNewestFirst, ofs::AlarmEvent& out) = 0;
    virtual bool localTime(uint32_t epoch, LocalTime& out) = 0;   // false if not possible
};

class AlarmWatch {
public:
    struct Summary {
        uint32_t unacked = 0;
        bool haveTop = false;       // most severe unacknowledged event (newest among equals)
        ofs::AlarmEvent top;
    };
    static constexpr size_t MAX_SCAN = 64;

    // Walks the events. Returns true if an unacknowledged event is new or escalated.
    bool scan(UiEnv& env, uint32_t nowMs);
    const Summary& summary() const { return sum_; }
    // Events with this id (0 = all) count as acknowledged until `untilMs`.
    void ignore(uint32_t id, uint32_t untilMs, uint32_t nowMs) { ignoreId_ = id; ignoreUntil_ = untilMs; ignoreSet_ = true; (void)nowMs; }
    // Buzzer frequency in Hz for this instant, 0 = silent.
    uint16_t buzzerHz(uint32_t nowMs, bool buzOn, uint8_t minSev, uint16_t maxS);

private:
    struct Known { uint32_t id; uint8_t sev; uint32_t start; uint32_t seen; bool used; bool expired; };
    static constexpr int NK = 64;  // must cover the event store (64 entries)
    Known known_[NK] = {};
    uint32_t stamp_ = 0;
    Summary sum_;
    uint32_t ignoreId_ = 0, ignoreUntil_ = 0;
    bool ignoreSet_ = false;
};

}  // namespace ui
