// Button state machine. Call tick() exactly every 10 ms with the raw
// (already inverted: true = pressed) pin states.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace ui {

enum class Btn : uint8_t { Up = 0, Down = 1, Mute = 2 };
enum class Ev : uint8_t {
    Short,          // on release, if nothing else was fired
    Long,           // MUTE only, at 800 ms while still held
    Repeat,         // UP/DOWN: from 500 ms every 150 ms
    ChordProgress,  // UP+DOWN held, pct = 0..100 of 3 s
    ChordDone,      // once, after 3 s
    ChordCancel,    // released before 3 s
};
struct BtnEvent { Btn btn; Ev type; uint8_t pct; };

class Buttons {
public:
    static constexpr uint32_t DEBOUNCE_TICKS = 3, LONG_TICKS = 80, REPEAT_START = 50, REPEAT_EVERY = 15, CHORD_TICKS = 300;
    // Returns the number of events written (at most max, 6 are possible per tick).
    size_t tick(bool up, bool down, bool mute, BtnEvent* out, size_t max);
    // Currently held buttons produce no further events (used when a popup appeared).
    void swallow();
    bool anyHeld() const { return stable_[0] || stable_[1] || stable_[2]; }
private:
    bool stable_[3] = {false, false, false};
    uint8_t diff_[3] = {0, 0, 0};
    uint32_t held_[3] = {0, 0, 0};
    bool fired_[3] = {false, false, false};
    bool consumed_[3] = {false, false, false};
    bool chord_ = false, chordDone_ = false;
    uint32_t chordTicks_ = 0;
    int lastPct_ = -1;
};

}  // namespace ui
