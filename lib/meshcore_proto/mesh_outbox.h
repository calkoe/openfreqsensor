// Decides what is sent when: severity filter, minimum gap, escalation bypass,
// coalescing to the newest state, all-clear rules and retry back-off.
// Pure logic with an explicit clock (seconds), host-tested.
#pragma once
#include <stdint.h>
#include "ofs_types.h"

namespace mcp {

struct Job {
    enum class Kind : uint8_t { Alarm, Test } kind = Kind::Alarm;
    ofs::AlarmTransition t;
    uint32_t seq = 0;
};

class Outbox {
public:
    struct Cfg { uint8_t minSev = 2; uint32_t gapS = 300; bool clear = true; };
    enum class Result : uint8_t { Sent, Retry, GaveUp };

    static constexpr uint32_t GIVE_UP_S = 1800;

    void configure(const Cfg& c) { cfg_ = c; }
    void onTransition(const ofs::AlarmTransition& t, uint32_t nowS);
    void queueTest(uint32_t nowS);
    // Job that is due now (at most one in flight). False if nothing is due.
    bool next(uint32_t nowS, Job& out);
    // Report the outcome of the job returned by next(). retryable=false: no
    // further attempts (e.g. channel does not exist).
    Result complete(bool ok, bool retryable, uint32_t nowS);
    // Seconds until something becomes due, 0xFFFFFFFF if nothing is queued.
    uint32_t waitS(uint32_t nowS) const;
    uint8_t queued() const { return (alarm_.used ? 1 : 0) + (test_.used ? 1 : 0); }
    bool inFlight() const { return inflight_; }
    void reset();   // drop everything (settings changed)

private:
    struct Slot {
        bool used = false;
        Job job;
        uint32_t queuedS = 0;     // first queued
        uint32_t dueS = 0;        // not before
        uint8_t failures = 0;
        bool bypass = false;      // escalation: gap does not apply
    };
    uint32_t gapDue(uint32_t nowS, bool bypass) const;
    bool announced(uint32_t id) const;
    void markAnnounced(uint32_t id);

    Cfg cfg_;
    Slot alarm_, test_;
    Slot* cur_ = nullptr;
    bool inflight_ = false;
    uint32_t seq_ = 0, curSeq_ = 0;
    bool haveSent_ = false;
    uint32_t lastSentS_ = 0;
    uint8_t lastSentSev_ = 0;
    uint32_t ann_[6] = {0};
    uint8_t annPos_ = 0;
};

}  // namespace mcp
