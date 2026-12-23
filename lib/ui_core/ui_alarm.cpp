#include "ui_alarm.h"

namespace ui {

bool AlarmWatch::scan(UiEnv& env, uint32_t nowMs) {
    stamp_++;
    Summary s;
    bool trigger = false;
    bool ign = ignoreSet_ && (int32_t)(ignoreUntil_ - nowMs) > 0;
    if (!ign) ignoreSet_ = false;
    size_t n = env.eventCount();
    if (n > MAX_SCAN) n = MAX_SCAN;
    for (size_t i = 0; i < n; i++) {
        ofs::AlarmEvent e;
        if (!env.eventAt(i, e)) break;
        if (e.acked) continue;
        if (ign && (ignoreId_ == 0 || ignoreId_ == e.id)) continue;
        s.unacked++;
        if (!s.haveTop || (uint8_t)e.sev > (uint8_t)s.top.sev) { s.top = e; s.haveTop = true; }
        Known* k = nullptr;
        for (auto& x : known_) if (x.used && x.id == e.id) { k = &x; break; }
        if (!k) {
            // free slot, else one that was not seen in this scan (oldest id), else the oldest id
            Known* victim = nullptr;
            for (auto& x : known_) {
                if (!x.used) { victim = &x; break; }
                bool older = !victim || (x.seen != stamp_ && (victim->seen == stamp_ || x.id < victim->id)) ||
                             (x.seen == stamp_ && victim->seen == stamp_ && x.id < victim->id);
                if (older) victim = &x;
            }
            k = victim;
            *k = Known{e.id, (uint8_t)e.sev, nowMs, stamp_, true, false};
            trigger = true;
        } else if ((uint8_t)e.sev > k->sev) {
            k->sev = (uint8_t)e.sev; k->start = nowMs; k->expired = false; trigger = true;
        }
        k->seen = stamp_;
    }
    sum_ = s;
    return trigger;
}

uint16_t AlarmWatch::buzzerHz(uint32_t nowMs, bool buzOn, uint8_t minSev, uint16_t maxS) {
    if (!buzOn) return 0;
    const Known* best = nullptr;
    for (auto& k : known_) {
        if (!k.used || k.expired) continue;
        // Latched: the millisecond counter wraps after 49.7 days.
        if (nowMs - k.start >= (uint32_t)maxS * 1000u) { k.expired = true; continue; }
        if (k.seen != stamp_ || k.sev < minSev) continue;
        if (!best || k.sev > best->sev || (k.sev == best->sev && (int32_t)(k.start - best->start) > 0)) best = &k;
    }
    if (!best) return 0;
    uint32_t t = nowMs - best->start;
    switch (best->sev) {
        case 1: return (t % 2000) < 300 ? 1000 : 0;                  // Alert: slow
        case 2: return (t % 500) < 200 ? 1800 : 0;                   // Level 1: faster
        default: return ((t / 200) & 1) ? 1800 : 2600;               // Level 2: continuous, alternating
    }
}

}  // namespace ui
