#include "outbox.h"

namespace notify {

static const uint16_t RETRY_S[] = {10, 30, 60, 120, 300};
static bool reached(uint32_t now, uint32_t t) { return (int32_t)(now - t) >= 0; }

void Outbox::reset() {
    for (auto& s : slots_) s = Slot();
    for (auto& e : evs_) e = Ev();
    test_ = Slot();
    cur_ = -1; inflight_ = false;
    haveSent_ = false; gapSev_ = 0;
}

uint8_t Outbox::queued() const {
    uint8_t n = test_.used ? 1 : 0;
    for (const auto& s : slots_) if (s.used) n++;
    return n;
}

Outbox::Ev* Outbox::findEv(uint32_t id) {
    for (auto& e : evs_) if (e.used && e.id == id) return &e;
    return nullptr;
}
Outbox::Ev* Outbox::ensureEv(uint32_t id) {
    if (Ev* e = findEv(id)) return e;
    Ev* pick = nullptr;
    for (auto& e : evs_) if (!e.used) { pick = &e; break; }
    if (!pick) {   // oldest that is over and has nothing left to send, else oldest at all
        for (auto& e : evs_) if (!e.active && slotFor(e.id) < 0 && (!pick || e.order < pick->order)) pick = &e;
        if (!pick) for (auto& e : evs_) if (!pick || e.order < pick->order) pick = &e;
    }
    *pick = Ev();
    pick->used = true; pick->id = id; pick->order = ++order_;
    return pick;
}

int Outbox::slotFor(uint32_t id) const {
    for (int i = 0; i < SLOTS; i++) if (slots_[i].used && slots_[i].job.t.event.id == id) return i;
    return -1;
}

uint8_t Outbox::prio(const Slot& s) const {
    return s.job.t.kind == ofs::Transition::Cleared ? 0 : (uint8_t)s.job.t.event.sev;
}

int Outbox::allocSlot() {
    for (int i = 0; i < SLOTS; i++) if (!slots_[i].used) return i;
    // all busy: evict the least important (cleared first, lowest severity, oldest), never the one in flight
    int pick = -1;
    for (int i = 0; i < SLOTS; i++) {
        if (inflight_ && cur_ == i) continue;
        if (pick < 0) { pick = i; continue; }
        const Slot &a = slots_[i], &b = slots_[pick];
        bool aClr = a.job.t.kind == ofs::Transition::Cleared, bClr = b.job.t.kind == ofs::Transition::Cleared;
        if (aClr != bClr ? aClr : prio(a) != prio(b) ? prio(a) < prio(b) : a.queuedS < b.queuedS) pick = i;
    }
    if (pick < 0) pick = 0;
    slots_[pick] = Slot();
    dropped_++;
    return pick;
}

void Outbox::putSlot(const ofs::AlarmTransition& t, uint32_t nowS) {
    int i = slotFor(t.event.id);
    if (i < 0) i = allocSlot();
    Slot& s = slots_[i];
    s.used = true;
    s.job.kind = Job::Kind::Alarm;
    s.job.t = t;
    s.job.seq = ++seq_;
    s.queuedS = nowS; s.retryS = nowS; s.failures = 0;
}

bool Outbox::allClear(const Slot& s) const {
    if (s.job.t.kind != ofs::Transition::Cleared) return false;
    const Ev* e = findEv(s.job.t.event.id);
    return e && e->heard;
}
bool Outbox::bypass(const Slot& s) const { return allClear(s) || (uint8_t)s.job.t.event.sev > gapSev_; }

// Alarms that began and ended during the cooldown.
void Outbox::dropHeldBack(uint32_t nowS) {
    if (gapOk(nowS)) return;
    for (int i = 0; i < SLOTS; i++) {
        Slot& s = slots_[i];
        if (s.used && s.job.t.kind == ofs::Transition::Cleared && !bypass(s) && !(inflight_ && cur_ == i)) s = Slot();
    }
}

bool Outbox::gapOk(uint32_t nowS) const { return !haveSent_ || reached(nowS, lastSentS_ + cfg_.gapS); }
uint32_t Outbox::gapRemaining(uint32_t nowS) const { return gapOk(nowS) ? 0 : lastSentS_ + cfg_.gapS - nowS; }

// Only the most severe running alarm gets updates, the message has the current values anyway.
const Outbox::Ev* Outbox::updateEv(uint32_t nowS, uint32_t& waitS) const {
    const Ev* p = nullptr;
    if (cfg_.updates)
        for (const auto& e : evs_)
            if (e.used && e.active && e.heard && e.event.type != ofs::AlarmType::Signal && slotFor(e.id) < 0 &&
                (!p || e.event.sev > p->event.sev || (e.event.sev == p->event.sev && e.order < p->order))) p = &e;
    if (!p) return nullptr;
    uint32_t every = (p->saidS - p->sinceS) / 10;
    if (every < cfg_.gapS) every = cfg_.gapS;
    waitS = reached(nowS, p->saidS + every) ? 0 : p->saidS + every - nowS;
    return p;
}

void Outbox::onTransition(const ofs::AlarmTransition& t, uint32_t nowS) {
    const ofs::AlarmEvent& e = t.event;
    if (t.kind == ofs::Transition::Cleared) {
        Ev* ev = findEv(e.id);
        if (!ev) return;                       // never announced (below the threshold)
        ev->active = false;
        if (ev->heard && !cfg_.clear) {         // everything said, no all-clear wanted
            int i = slotFor(e.id);
            // an escalation that nobody heard yet is still reported, as a message that says it is over
            bool news = i >= 0 && slots_[i].job.t.kind != ofs::Transition::Cleared &&
                        (uint8_t)slots_[i].job.t.event.sev > ev->heardSev;
            if (!news) {
                if (i >= 0 && !(inflight_ && cur_ == i)) slots_[i] = Slot();
                return;
            }
        }
        putSlot(t, nowS);                       // all-clear, or a one-message summary of a missed alarm
        dropHeldBack(nowS);
    } else {
        if ((uint8_t)e.sev < cfg_.minSev || e.sev == ofs::Severity::None) return;
        const bool isNew = !findEv(e.id);
        Ev* ev = ensureEv(e.id);
        if (isNew) ev->sinceS = nowS;
        ev->event = e;
        ev->active = true;
        putSlot(t, nowS);
    }
}

void Outbox::queueTest(uint32_t nowS) {
    test_.used = true;
    test_.job = Job();
    test_.job.kind = Job::Kind::Test;
    test_.job.seq = ++seq_;
    test_.queuedS = nowS; test_.retryS = nowS; test_.failures = 0;
}

bool Outbox::next(uint32_t nowS, Job& out) {
    if (inflight_) return false;
    int best = -1;
    bool gap = gapOk(nowS);
    // The all-clear of an older alarm must not arrive after the message about a newer one.
    auto before = [&](const Slot& a, const Slot& b) {
        if (a.queuedS != b.queuedS && (allClear(a) || allClear(b))) return a.queuedS < b.queuedS;
        return prio(a) != prio(b) ? prio(a) > prio(b) : a.queuedS < b.queuedS;
    };
    for (int i = 0; i < SLOTS; i++) {
        const Slot& s = slots_[i];
        if (!s.used || !reached(nowS, s.retryS) || !(gap || bypass(s))) continue;
        if (best < 0 || before(s, slots_[best])) best = i;
    }
    if (best < 0 && test_.used && reached(nowS, test_.retryS)) best = SLOTS;
    uint32_t w = 0;
    if (best < 0) {
        const Ev* e = updateEv(nowS, w);
        if (!e || w) return false;
        curJob_ = Job();
        curJob_.kind = Job::Kind::Update;
        curJob_.t.event = e->event;
        cur_ = UPDATE; inflight_ = true;
        out = curJob_;
        return true;
    }
    const Slot& s = best == SLOTS ? test_ : slots_[best];
    cur_ = best; inflight_ = true; curSeq_ = s.job.seq; curJob_ = s.job;
    out = s.job;
    return true;
}

Outbox::Result Outbox::complete(bool ok, bool retryable, uint32_t nowS) {
    if (!inflight_ || cur_ < 0) return Result::GaveUp;
    inflight_ = false;
    if (cur_ == UPDATE) {   // not repeated, the next one is newer; after a failure with a pause
        cur_ = -1;
        if (Ev* ev = findEv(curJob_.t.event.id)) ev->saidS = nowS + (ok ? 0 : 60);
        return ok ? Result::Sent : Result::GaveUp;
    }
    Slot* s = cur_ == SLOTS ? &test_ : &slots_[cur_];
    cur_ = -1;
    bool superseded = !s->used || s->job.seq != curSeq_;
    if (ok) {
        if (s != &test_) {
            // record what the world has heard, even if a newer state replaced the slot meanwhile
            Ev* ev = findEv(curJob_.t.event.id);
            if (curJob_.t.kind != ofs::Transition::Cleared || !ev || !ev->heard) {
                const uint8_t sev = (uint8_t)curJob_.t.event.sev;
                if (gapOk(nowS) || sev > gapSev_) gapSev_ = sev;
                haveSent_ = true; lastSentS_ = nowS;
            }
            if (ev) {
                ev->heard = true;
                ev->saidS = nowS;
                if (curJob_.t.kind == ofs::Transition::Cleared) ev->active = false;
                else if ((uint8_t)curJob_.t.event.sev > ev->heardSev) ev->heardSev = (uint8_t)curJob_.t.event.sev;
            }
        }
        if (!superseded) *s = Slot();
        dropHeldBack(nowS);
        return Result::Sent;
    }
    if (superseded) return Result::Retry;   // the newer state takes over
    if (!s->failures) s->failedS = nowS;
    if (!retryable || s->job.kind == Job::Kind::Test || nowS - s->failedS >= GIVE_UP_S) {
        *s = Slot();
        return Result::GaveUp;
    }
    uint8_t i = s->failures < 255 ? s->failures++ : s->failures;
    uint32_t delay = RETRY_S[i < sizeof RETRY_S / sizeof RETRY_S[0] ? i : sizeof RETRY_S / sizeof RETRY_S[0] - 1];
    if (nowS + delay - s->failedS > GIVE_UP_S) { *s = Slot(); return Result::GaveUp; }
    s->retryS = nowS + delay;
    return Result::Retry;
}

uint32_t Outbox::waitS(uint32_t nowS) const {
    if (inflight_) return 0xFFFFFFFFu;
    uint32_t best = 0xFFFFFFFFu;
    for (const auto& s : slots_) {
        if (!s.used) continue;
        uint32_t r = reached(nowS, s.retryS) ? 0 : s.retryS - nowS;
        uint32_t g = bypass(s) ? 0 : gapRemaining(nowS);
        uint32_t w = r > g ? r : g;
        if (w < best) best = w;
    }
    if (test_.used) {
        uint32_t w = reached(nowS, test_.retryS) ? 0 : test_.retryS - nowS;
        if (w < best) best = w;
    }
    uint32_t w;
    if (updateEv(nowS, w) && w < best) best = w;
    return best;
}

}  // namespace notify
