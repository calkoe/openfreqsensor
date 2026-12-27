// Decides what a message service (MeshCore, each Pushover account) sends and when.
// Pure logic with an explicit clock (seconds), host-tested.
//
// Rules, the same for all services:
// - Only alarms from the configured severity on.
// - Cooldown: after an alarm message, further alarms wait for `gapS`. A more severe one
//   than those already reported goes out at once. The all-clear never waits.
// - Optional updates while a reported alarm lasts: one per cooldown, at least a tenth of the
//   time it already lasts apart. They do not delay other messages. None for a missing signal.
// - What the cooldown held back is sent afterwards only if the alarm is still active.
// - Every announced event has its own slot, the newest state wins. An alarm that could not
//   be delivered in time (no connection) is reported by one message that says it is over.
// - Failed deliveries are repeated with growing intervals, at most for 30 minutes.
#pragma once
#include <stdint.h>
#include "ofs_types.h"

namespace notify {

struct Job {
    enum class Kind : uint8_t { Alarm, Test, Update } kind = Kind::Alarm;
    ofs::AlarmTransition t;
    uint32_t seq = 0;
};

class Outbox {
public:
    struct Cfg { uint8_t minSev = 2; uint32_t gapS = 300; bool clear = true; bool updates = false; };
    enum class Result : uint8_t { Sent, Retry, GaveUp };

    static constexpr uint32_t GIVE_UP_S = 1800;
    static constexpr int SLOTS = 6;
    static constexpr int UPDATE = SLOTS + 1;
    static constexpr int EVENTS = 10;   // more than slots and simultaneous alarms (3) need

    void configure(const Cfg& c) { cfg_ = c; }
    void onTransition(const ofs::AlarmTransition& t, uint32_t nowS);
    void queueTest(uint32_t nowS);
    // Job that is due now (at most one in flight). False if nothing is due.
    bool next(uint32_t nowS, Job& out);
    // Report the outcome of the job returned by next(). retryable=false: no
    // further attempts (e.g. channel does not exist).
    Result complete(bool ok, bool retryable, uint32_t nowS);
    void ended(uint32_t id) { if (Ev* e = findEv(id)) e->active = false; }   // no more updates
    // Seconds until something becomes due, 0xFFFFFFFF if nothing is queued.
    uint32_t waitS(uint32_t nowS) const;
    uint8_t queued() const;
    bool inFlight() const { return inflight_; }
    uint32_t dropped() const { return dropped_; }   // slots evicted because all were busy
    void reset();   // drop everything (settings changed)

private:
    struct Slot {
        bool used = false;
        Job job;
        uint32_t queuedS = 0;
        uint32_t failedS = 0;     // first failure; waiting for the cooldown or a connection does not count
        uint32_t retryS = 0;      // not before (back-off)
        uint8_t failures = 0;
    };
    struct Ev {
        bool used = false;
        uint32_t id = 0;
        bool heard = false;       // a message for it was delivered
        bool active = false;      // not yet cleared
        uint8_t heardSev = 0;
        uint32_t order = 0;
        ofs::AlarmEvent event;    // newest state
        uint32_t sinceS = 0, saidS = 0;   // first seen, last message about it
    };
    Ev* findEv(uint32_t id);
    const Ev* findEv(uint32_t id) const { return const_cast<Outbox*>(this)->findEv(id); }
    Ev* ensureEv(uint32_t id);
    int slotFor(uint32_t id) const;
    int allocSlot();
    void putSlot(const ofs::AlarmTransition& t, uint32_t nowS);
    bool allClear(const Slot& s) const;   // "it is over" for an alarm that was reported
    void dropHeldBack(uint32_t nowS);
    const Ev* updateEv(uint32_t nowS, uint32_t& waitS) const;
    uint8_t prio(const Slot& s) const;
    bool bypass(const Slot& s) const;
    bool gapOk(uint32_t nowS) const;
    uint32_t gapRemaining(uint32_t nowS) const;

    Cfg cfg_;
    Slot slots_[SLOTS];
    Slot test_;
    Ev evs_[EVENTS];
    Job curJob_;
    int cur_ = -1;                // SLOTS = test slot, UPDATE = none
    bool inflight_ = false;
    uint32_t seq_ = 0, curSeq_ = 0, order_ = 0, dropped_ = 0;
    bool haveSent_ = false;
    uint32_t lastSentS_ = 0;      // last alarm message, the all-clear does not count
    uint8_t gapSev_ = 0;          // highest severity reported in the running cooldown
};

}  // namespace notify
