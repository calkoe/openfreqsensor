#include "ui_buttons.h"

namespace ui {

void Buttons::swallow() {
    for (int i = 0; i < 3; i++) if (stable_[i]) consumed_[i] = true;
}

size_t Buttons::tick(bool up, bool down, bool mute, BtnEvent* out, size_t max) {
    size_t n = 0;
    auto emit = [&](Btn b, Ev t, uint8_t pct = 0) { if (n < max) out[n++] = BtnEvent{b, t, pct}; };
    const bool raw[3] = {up, down, mute};

    for (int i = 0; i < 3; i++) {
        if (raw[i] == stable_[i]) diff_[i] = 0;
        else if (++diff_[i] >= DEBOUNCE_TICKS) {
            diff_[i] = 0;
            stable_[i] = raw[i];
            if (stable_[i]) { held_[i] = 0; fired_[i] = false; consumed_[i] = false; }
            else if (!consumed_[i] && !fired_[i]) emit((Btn)i, Ev::Short);
        }
    }

    // chord UP + DOWN
    if (stable_[0] && stable_[1]) {
        if (!chord_) {
            chord_ = true; chordDone_ = false; chordTicks_ = 0; lastPct_ = -1;
            consumed_[0] = consumed_[1] = true;
        }
        chordTicks_++;
        uint32_t pct = chordTicks_ * 100 / CHORD_TICKS;
        if (pct > 100) pct = 100;
        if ((int)pct != lastPct_ && !chordDone_) { lastPct_ = (int)pct; emit(Btn::Up, Ev::ChordProgress, (uint8_t)pct); }
        if (chordTicks_ >= CHORD_TICKS && !chordDone_) { chordDone_ = true; emit(Btn::Up, Ev::ChordDone, 100); }
    } else if (chord_) {
        chord_ = false;
        if (!chordDone_) emit(Btn::Up, Ev::ChordCancel, 0);
        chordDone_ = false;
    }

    for (int i = 0; i < 3; i++) {
        if (!stable_[i]) continue;
        held_[i]++;
        if (consumed_[i]) continue;
        if (i == 2) {
            if (!fired_[i] && held_[i] >= LONG_TICKS) { fired_[i] = true; emit(Btn::Mute, Ev::Long); }
        } else if (held_[i] >= REPEAT_START && (held_[i] - REPEAT_START) % REPEAT_EVERY == 0) {
            fired_[i] = true;
            emit((Btn)i, Ev::Repeat);
        }
    }
    return n;
}

}  // namespace ui
