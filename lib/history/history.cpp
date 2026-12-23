#include "history.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

namespace history {

const TierSpec SPECS[TIERS] = {{1, sizeof(Rec0), 1800}, {10, sizeof(Rec1), 1080}, {120, sizeof(Rec1), 1536}};

int16_t toUnits(float hz) {
    if (!(hz == hz)) return 0;
    float u = (hz - 50.0f) / UNIT_HZ;
    if (u > RANGE_LIMIT) return RANGE_LIMIT;
    if (u < -RANGE_LIMIT) return -RANGE_LIMIT;
    return (int16_t)lroundf(u);
}

void fillGap(int tier, uint8_t* out) {
    if (SPECS[tier].recSize == sizeof(Rec0)) {
        Rec0 r{0, NO_MEASUREMENT, 0}; memcpy(out, &r, sizeof r);
    } else {
        Rec1 r{0, NO_MEASUREMENT, 0, 0, 0}; memcpy(out, &r, sizeof r);
    }
}

Tiers::~Tiers() { for (auto& t : t_) { free(t.buf); t.buf = nullptr; } }

// Tiers with 8-byte records: word access only, see begin().
static void toWords(uint8_t* dst, const uint8_t* rec) {
    uint32_t w[2]; memcpy(w, rec, 8);
    volatile uint32_t* d = reinterpret_cast<volatile uint32_t*>(dst);
    d[0] = w[0]; d[1] = w[1];
}
static void fromWords(uint8_t* rec, const uint8_t* src) {
    const volatile uint32_t* s = reinterpret_cast<const volatile uint32_t*>(src);
    uint32_t w[2] = {s[0], s[1]};
    memcpy(rec, w, 8);
}

bool Tiers::begin(Alloc32 alloc32, uint32_t fineCap) {
    if (!t_[0].buf && fineCap && fineCap < SPECS[0].capacity) cap_[0] = fineCap;
    for (int i = 0; i < TIERS; i++) {
        if (t_[i].buf) continue;
        // Slots are always written before they are read, no need to clear them.
        const size_t n = (size_t)cap_[i] * SPECS[i].recSize;
        if (alloc32 && i == TIERS - 1) t_[i].buf = (uint8_t*)alloc32(n);
        if (!t_[i].buf) t_[i].buf = (uint8_t*)malloc(n);
        if (!t_[i].buf) return false;
        t_[i].started = false; t_[i].cur = t_[i].first = 0;
        resetAcc(t_[i].acc);
    }
    return true;
}

size_t Tiers::bytes() const {
    size_t n = 0;
    for (int i = 0; i < TIERS; i++) n += (size_t)cap_[i] * SPECS[i].recSize;
    return n;
}

void Tiers::resetAcc(Acc& a) { a = Acc{0, 0, 0, INT16_MAX, INT16_MIN, 0}; }

void Tiers::finish(int i, uint8_t* rec) const {
    const Acc& a = t_[i].acc;
    int16_t mn = 0, avg, mx = 0;
    uint8_t cov = 0;
    if (a.nTotal == 0) { fillGap(i, rec); return; }
    if (a.nValid == 0) {
        avg = NO_SIGNAL;
    } else {
        int64_t d = (int64_t)a.nValid;
        int64_t v = a.sum >= 0 ? (a.sum + d / 2) / d : -((-a.sum + d / 2) / d);
        avg = (int16_t)v; mn = a.mn; mx = a.mx;
        uint32_t expect = (uint32_t)SPECS[i].stepS * rate_;
        uint32_t c = (uint32_t)(((uint64_t)a.nValid * 100 + expect / 2) / expect);
        cov = (uint8_t)(c > 100 ? 100 : c);
        if (cov == 0) cov = 1;
    }
    if (SPECS[i].recSize == sizeof(Rec0)) {
        Rec0 r{mn, avg, mx}; memcpy(rec, &r, sizeof r);
    } else {
        Rec1 r{mn, avg, mx, cov, a.rocof}; memcpy(rec, &r, sizeof r);
    }
}

void Tiers::writeSlot(int i, uint64_t slot, const uint8_t* rec) {
    uint8_t* p = t_[i].buf + (size_t)(slot % cap_[i]) * SPECS[i].recSize;
    if (SPECS[i].recSize == 8) toWords(p, rec);
    else memcpy(p, rec, SPECS[i].recSize);
}

void Tiers::push(uint64_t upMs, bool valid, int16_t units, float rocofHzS) {
    uint8_t ro = 0;
    if (valid) {
        float r = fabsf(rocofHzS) / 0.02f;
        ro = !(r == r) ? 0 : r >= 255.0f ? 255 : (uint8_t)(r + 0.5f);
    }
    for (int i = 0; i < TIERS; i++) {
        Tier& t = t_[i];
        if (!t.buf) continue;
        const uint64_t cap = cap_[i];
        uint64_t slot = upMs / ((uint64_t)SPECS[i].stepS * 1000u);
        if (!t.started) {
            t.started = true; t.cur = t.first = slot; resetAcc(t.acc);
        } else if (slot > t.cur) {
            uint8_t rec[8];
            uint64_t skipped = slot - t.cur - 1;
            if (skipped < cap) {  // else the finished slot is overwritten anyway
                finish(i, rec);
                writeSlot(i, t.cur, rec);
            }
            fillGap(i, rec);
            uint64_t from = skipped > cap ? slot - cap : t.cur + 1;
            for (uint64_t s = from; s < slot; s++) writeSlot(i, s, rec);
            t.cur = slot;
            if (t.cur - t.first > cap) t.first = t.cur - cap;
            resetAcc(t.acc);
        }
        Acc& a = t.acc;
        a.nTotal++;
        if (valid) {
            a.nValid++; a.sum += units;
            if (units < a.mn) a.mn = units;
            if (units > a.mx) a.mx = units;
            if (ro > a.rocof) a.rocof = ro;
        }
    }
}

TierInfo Tiers::info(int i) const {
    const Tier& t = t_[i];
    TierInfo r{SPECS[i].stepS, SPECS[i].recSize, cap_[i], 0, 0};
    if (t.started) {
        r.count = (uint32_t)(t.cur - t.first);
        r.oldestUp = (uint32_t)(t.first * SPECS[i].stepS);
    }
    return r;
}

size_t Tiers::read(int i, uint32_t fromUp, uint8_t* out, size_t maxRecs, uint32_t& firstUp) const {
    const Tier& t = t_[i];
    firstUp = 0;
    if (!t.started || !t.buf) return 0;
    const uint32_t step = SPECS[i].stepS, rs = SPECS[i].recSize;
    uint64_t s = fromUp / step;
    if (s < t.first) s = t.first;
    firstUp = (uint32_t)(s * step);
    if (s >= t.cur) return 0;
    size_t n = (size_t)(t.cur - s);
    if (n > maxRecs) n = maxRecs;
    for (size_t k = 0; k < n; k++) {
        const uint8_t* p = t.buf + (size_t)((s + k) % cap_[i]) * rs;
        if (rs == 8) fromWords(out + k * rs, p);
        else memcpy(out + k * rs, p, rs);
    }
    return n;
}

bool Tiers::range(int i, uint32_t fromUp, int16_t& mn, int16_t& mx) const {
    const Tier& t = t_[i];
    mn = INT16_MAX; mx = INT16_MIN;
    if (!t.started || !t.buf) return false;
    auto add = [&](int16_t lo, int16_t hi) { if (lo < mn) mn = lo; if (hi > mx) mx = hi; };
    const uint32_t rs = SPECS[i].recSize;
    uint64_t s = fromUp / SPECS[i].stepS;
    if (s < t.first) s = t.first;
    for (; s < t.cur; s++) {
        const uint8_t* p = t.buf + (size_t)(s % cap_[i]) * rs;
        uint8_t rec[8];
        if (rs == 8) fromWords(rec, p); else memcpy(rec, p, rs);
        Rec0 r; memcpy(&r, rec, sizeof r);          // both layouts start with min, avg, max
        if (r.avg > NO_MEASUREMENT) add(r.mn, r.mx);
    }
    if (t.acc.nValid) add(t.acc.mn, t.acc.mx);
    return mn <= mx;
}

// ---------------------------------------------------------------- events

int EventLog::find(uint32_t id) const {
    for (size_t i = n_; i-- > 0;) if (e_[i].id == id) return (int)i;
    return -1;
}

void EventLog::removeAt(size_t i) {
    memmove(&e_[i], &e_[i + 1], (n_ - i - 1) * sizeof(ofs::AlarmEvent));
    n_--;
}

void EventLog::apply(const ofs::AlarmTransition& t) {
    using ofs::Transition;
    const ofs::AlarmEvent& ev = t.event;
    if (ev.id == 0) return;
    int idx = find(ev.id);
    if (t.kind == Transition::Raised) {
        if (idx >= 0) return;
        if (n_ == CAPACITY) {
            size_t victim = 0;
            for (size_t i = 0; i < n_; i++) if (!e_[i].active) { victim = i; break; }
            removeAt(victim);
        }
        e_[n_] = ev; e_[n_].active = true; e_[n_].acked = false;
        n_++;
    } else {
        if (idx < 0) return;
        bool acked = e_[idx].acked;
        e_[idx] = ev;
        e_[idx].acked = acked;
        e_[idx].active = (t.kind == Transition::Escalated);
    }
    gen_++;
}

size_t EventLog::events(uint32_t beforeId, ofs::AlarmEvent* out, size_t max) const {
    size_t k = 0;
    for (size_t i = n_; i-- > 0 && k < max;) {
        if (beforeId && e_[i].id >= beforeId) continue;
        out[k++] = e_[i];
    }
    return k;
}

bool EventLog::latestUnacked(ofs::AlarmEvent& out) const {
    int best = -1;
    for (size_t i = 0; i < n_; i++) {
        if (e_[i].acked) continue;
        if (best < 0 || (uint8_t)e_[i].sev >= (uint8_t)e_[best].sev) best = (int)i;  // later = newer wins ties
    }
    if (best < 0) return false;
    out = e_[best];
    return true;
}

size_t EventLog::unacked() const {
    size_t k = 0;
    for (size_t i = 0; i < n_; i++) if (!e_[i].acked) k++;
    return k;
}

void EventLog::ack(uint32_t id) {
    bool ch = false;
    for (size_t i = 0; i < n_; i++)
        if ((id == 0 || e_[i].id == id) && !e_[i].acked) { e_[i].acked = true; ch = true; }
    if (ch) gen_++;
}

size_t EventLog::ackEnded(uint32_t nowUp, uint32_t afterS) {
    size_t k = 0;
    for (size_t i = 0; i < n_; i++) {
        ofs::AlarmEvent& e = e_[i];
        if (e.active || e.acked || nowUp < e.endUp || nowUp - e.endUp < afterS) continue;
        e.acked = true; k++;
    }
    if (k) gen_++;
    return k;
}

// ------------------------------------------------------------------ live

void LiveRing::push(int32_t mHz10) {
    seq_++;
    s_[seq_ % CAPACITY] = LiveSample{seq_, mHz10};
}

size_t LiveRing::read(uint32_t since, LiveSample* out, size_t max, uint32_t& lastSeq) const {
    lastSeq = seq_;
    if (seq_ == 0 || since >= seq_) return 0;
    uint32_t oldest = seq_ > CAPACITY ? seq_ - CAPACITY + 1 : 1;
    uint32_t from = since + 1 > oldest ? since + 1 : oldest;  // since + 1 cannot wrap: since < seq_
    size_t n = seq_ - from + 1;
    if (n > max) n = max;  // the oldest ones: the caller continues with since = last returned seq
    for (size_t k = 0; k < n; k++) out[k] = s_[(from + k) % CAPACITY];
    return n;
}

}  // namespace history
