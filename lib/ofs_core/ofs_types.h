// Shared plain types. No Arduino dependency: used by firmware and host tests.
#pragma once
#include <stdint.h>

namespace ofs {

constexpr float NOMINAL_HZ = 50.0f;

enum class Severity : uint8_t { None = 0, Alert = 1, Level1 = 2, Level2 = 3 };
enum class AlarmType : uint8_t { None = 0, Signal = 1, Rocof = 2, Deviation = 3 };

// Estimate::flags
enum : uint8_t {
    EST_VALID   = 1 << 0,  // signal present and all windows filled
    EST_SUSPECT = 1 << 1,  // phase residual too high; display value is held
    EST_GAP     = 1 << 2,  // samples were lost, windows are refilling
    EST_DISPLAY = 1 << 3,  // fDisplay was refreshed with this estimate (4 Hz)
};

// One result every 50 ms.
struct Estimate {
    uint64_t sampleIndex = 0;  // ADC samples since start, including lost ones
    float fFast = 0;           // Hz, 0.5 s regression: alarms
    float fDisplay = 0;        // Hz, 1 s regression: display, MQTT, history
    float rocof = 0;           // Hz/s, signed
    float amplitude = 0;       // peak amplitude in ADC counts
    float residual = 0;        // rad RMS of the phase fit
    uint8_t flags = 0;
    bool valid() const { return flags & EST_VALID; }
};

struct AlarmEvent {
    uint32_t id = 0;        // 1, 2, 3, ... per boot
    AlarmType type = AlarmType::None;
    Severity sev = Severity::None;  // highest severity reached
    uint32_t startUp = 0;   // uptime in seconds
    uint32_t endUp = 0;     // uptime in seconds, valid if !active
    float peakHz = 0;       // frequency furthest from 50 Hz (0 = no signal)
    float peakRocof = 0;    // signed, largest magnitude
    bool active = false;
    bool acked = false;
};

enum class Transition : uint8_t { Raised, Escalated, Cleared };

struct AlarmTransition {
    Transition kind = Transition::Raised;
    AlarmEvent event;
};

struct Limits {
    float std = 0.050f;     // Hz deviation, information only
    float alert = 0.200f;
    float level1 = 0.800f;
    float level2 = 2.500f;
    float rocof = 0.500f;   // Hz/s
    float hyst = 0.020f;    // Hz
    uint32_t holdMs = 1000; // deviation must persist this long
    float minAmp = 70.0f;   // ADC counts
};

inline const char* severityName(Severity s) {
    switch (s) {
        case Severity::Alert: return "alert";
        case Severity::Level1: return "l1";
        case Severity::Level2: return "l2";
        default: return "none";
    }
}
inline const char* alarmTypeName(AlarmType t) {
    switch (t) {
        case AlarmType::Signal: return "signal";
        case AlarmType::Rocof: return "rocof";
        case AlarmType::Deviation: return "deviation";
        default: return "none";
    }
}

}  // namespace ofs
