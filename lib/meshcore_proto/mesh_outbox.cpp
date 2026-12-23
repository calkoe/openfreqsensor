#include "mesh_outbox.h"

namespace mcp {

static const uint16_t RETRY_S[] = {10, 30, 60, 120, 300};
static bool reached(uint32_t now, uint32_t t) { return (int32_t)(now - t) >= 0; }

void Outbox::reset() {
    alarm_ = Slot(); test_ = Slot(); cur_ = nullptr; inflight_ = false;
    for (auto& a : ann_) a = 0;
}

bool Outbox::announced(uint32_t id) const {
    for (uint32_t a : ann_) if (a == id) return true;
    return false;
}
void Outbox::markAnnounced(uint32_t id) {
    if (announced(id)) return;
    ann_[annPos_] = id;
    annPos_ = (annPos_ + 1) % (sizeof ann_ / sizeof ann_[0]);
}

uint32_t Outbox::gapDue(uint32_t nowS, bool bypass) const {
    if (bypass || !haveSent_) return nowS;
    uint32_t d = lastSentS_ + cfg_.gapS;
    return reached(nowS, d) ? nowS : d;
}

void Outbox::onTransition(const ofs::AlarmTransition& t, uint32_t nowS) {
    const ofs::AlarmEvent& e = t.event;
    bool bypass = false;
    if (t.kind == ofs::Transition::Cleared) {
        if (!cfg_.clear || !announced(e.id)) return;
    } else {
        if ((uint8_t)e.sev < cfg_.minSev || e.sev == ofs::Severity::None) return;
        markAnnounced(e.id);
        bypass = (uint8_t)e.sev > lastSentSev_;
    }
    // Newest state wins; whatever is queued for the same slot is superseded.
    // A job that is in flight keeps running, its result no longer clears the slot.
    alarm_.used = true;
    alarm_.job.kind = Job::Kind::Alarm;
    alarm_.job.t = t;
    alarm_.job.seq = ++seq_;
    alarm_.queuedS = nowS;
    alarm_.failures = 0;
    alarm_.bypass = bypass;
    alarm_.dueS = gapDue(nowS, bypass);
}

void Outbox::queueTest(uint32_t nowS) {
    test_.used = true;
    test_.job = Job();
    test_.job.kind = Job::Kind::Test;
    test_.job.seq = ++seq_;
    test_.queuedS = nowS;
    test_.dueS = nowS;
    test_.failures = 0;
}

bool Outbox::next(uint32_t nowS, Job& out) {
    if (inflight_) return false;
    Slot* s = nullptr;
    if (alarm_.used && reached(nowS, alarm_.dueS)) s = &alarm_;
    else if (test_.used && reached(nowS, test_.dueS)) s = &test_;
    if (!s) return false;
    cur_ = s; inflight_ = true; curSeq_ = s->job.seq;
    out = s->job;
    return true;
}

Outbox::Result Outbox::complete(bool ok, bool retryable, uint32_t nowS) {
    if (!inflight_ || !cur_) return Result::GaveUp;
    inflight_ = false;
    Slot* s = cur_;
    cur_ = nullptr;
    bool superseded = !s->used || s->job.seq != curSeq_;
    bool isAlarm = s == &alarm_;
    if (ok) {
        if (isAlarm && !superseded) {
            haveSent_ = true; lastSentS_ = nowS;
            if (s->job.t.kind != ofs::Transition::Cleared) {
                uint8_t sv = (uint8_t)s->job.t.event.sev;
                if (sv > lastSentSev_) lastSentSev_ = sv;
            }
        } else if (isAlarm) {
            haveSent_ = true; lastSentS_ = nowS;
            if (alarm_.used && !alarm_.bypass && alarm_.failures == 0) alarm_.dueS = gapDue(nowS, false);
        }
        if (!superseded) s->used = false;
        return Result::Sent;
    }
    if (superseded) return Result::Retry;   // the newer job takes over
    if (!retryable || s->job.kind == Job::Kind::Test || nowS - s->queuedS >= GIVE_UP_S) {
        s->used = false;
        return Result::GaveUp;
    }
    uint8_t i = s->failures < 255 ? s->failures++ : s->failures;
    uint32_t delay = RETRY_S[i < sizeof RETRY_S / sizeof RETRY_S[0] ? i : sizeof RETRY_S / sizeof RETRY_S[0] - 1];
    if (nowS + delay - s->queuedS > GIVE_UP_S) { s->used = false; return Result::GaveUp; }
    s->dueS = nowS + delay;
    return Result::Retry;
}

uint32_t Outbox::waitS(uint32_t nowS) const {
    if (inflight_) return 0xFFFFFFFFu;
    uint32_t best = 0xFFFFFFFFu;
    const Slot* slots[2] = {&alarm_, &test_};
    for (const Slot* s : slots) {
        if (!s->used) continue;
        uint32_t w = reached(nowS, s->dueS) ? 0 : s->dueS - nowS;
        if (w < best) best = w;
    }
    return best;
}

}  // namespace mcp
