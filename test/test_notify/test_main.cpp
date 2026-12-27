#include <unity.h>
#include <stdlib.h>
#include "outbox.h"
using namespace notify;
using ofs::AlarmType; using ofs::Severity; using ofs::Transition;

void setUp() {}
void tearDown() {}

static ofs::AlarmTransition ev(uint32_t id, Transition k, Severity s) {
    ofs::AlarmTransition t; t.kind = k; t.event.id = id; t.event.type = AlarmType::Deviation; t.event.sev = s;
    t.event.startUp = 100; t.event.endUp = 292; t.event.peakHz = 49.0f; return t;
}
constexpr Severity AL = Severity::Alert, L1 = Severity::Level1, L2 = Severity::Level2;
constexpr Transition UP = Transition::Raised, ESC = Transition::Escalated, OK = Transition::Cleared;

// Delivers what is due at `now` and checks that it is this message.
static void expect(Outbox& o, uint32_t now, uint32_t id, Transition k, int line) {
    Job j;
    UNITY_TEST_ASSERT(o.next(now, j), line, "nothing due");
    UNITY_TEST_ASSERT_EQUAL_UINT(id, j.t.event.id, line, "event"); UNITY_TEST_ASSERT_EQUAL_UINT((int)k, (int)j.t.kind, line, "kind");
    o.complete(true, true, now);
}
#define EXPECT(o, now, id, k) expect(o, now, id, k, __LINE__)
#define QUIET(o, now) { Job q_; TEST_ASSERT_FALSE((o).next(now, q_)); }

void severity_filter() {
    Outbox o; o.configure({2, 300, true});
    o.onTransition(ev(1, UP, AL), 0); QUIET(o, 0); TEST_ASSERT_EQUAL(0, o.queued());
    o.onTransition(ev(1, OK, AL), 5); QUIET(o, 5);          // never announced
    o.onTransition(ev(2, UP, AL), 10); o.onTransition(ev(2, ESC, L1), 11);
    EXPECT(o, 11, 2, ESC);
}
void all_clear_never_waits() {
    Outbox o; o.configure({1, 300, true});
    o.onTransition(ev(1, UP, L1), 0); EXPECT(o, 0, 1, UP);
    o.onTransition(ev(1, OK, L1), 12); TEST_ASSERT_EQUAL(0, o.waitS(12)); EXPECT(o, 12, 1, OK);
    TEST_ASSERT_EQUAL(0xFFFFFFFFu, o.waitS(12));
}
void cooldown_holds_after_all_clear() {
    // The grid swings around the limit: one alarm, one all-clear, then silence.
    Outbox o; o.configure({1, 300, true});
    o.onTransition(ev(1, UP, L1), 0); EXPECT(o, 0, 1, UP);
    o.onTransition(ev(1, OK, L1), 10); EXPECT(o, 10, 1, OK);
    for (uint32_t i = 2; i < 12; i++) {
        o.onTransition(ev(i, UP, L1), i * 20); QUIET(o, i * 20);
        o.onTransition(ev(i, OK, L1), i * 20 + 10); QUIET(o, i * 20 + 10);
        TEST_ASSERT_EQUAL(0, o.queued());                     // began and ended during the cooldown
    }
    // still active when it ends: reported then. The all-clear did not prolong the cooldown.
    o.onTransition(ev(20, UP, L1), 290); QUIET(o, 299); TEST_ASSERT_EQUAL(1, o.waitS(299)); EXPECT(o, 300, 20, UP);
}
void more_severe_breaks_cooldown() {
    Outbox o; o.configure({1, 300, true});
    o.onTransition(ev(1, UP, AL), 0); EXPECT(o, 0, 1, UP);
    o.onTransition(ev(1, ESC, L1), 5); EXPECT(o, 5, 1, ESC);
    o.onTransition(ev(2, UP, L1), 6); QUIET(o, 6);
    o.onTransition(ev(3, UP, L2), 7); EXPECT(o, 7, 3, UP);
    o.onTransition(ev(3, OK, L2), 8); EXPECT(o, 8, 3, OK);
    o.onTransition(ev(4, UP, L2), 9); QUIET(o, 9);           // as severe as the last one
    o.onTransition(ev(4, OK, L2), 10); QUIET(o, 306);
    EXPECT(o, 307, 2, UP);                                   // counted from the message at 7
}
void all_clear_off() {
    Outbox o; o.configure({2, 0, false});
    o.onTransition(ev(1, UP, L1), 0); EXPECT(o, 0, 1, UP);
    o.onTransition(ev(1, OK, L1), 5); TEST_ASSERT_EQUAL(0, o.queued());
    o.onTransition(ev(2, UP, L1), 6); o.onTransition(ev(2, OK, L1), 7);
    EXPECT(o, 8, 2, OK);                                     // never heard: one message that says it is over
}
void order_of_messages() {
    Outbox o; o.configure({1, 0, true}); Job j;
    o.onTransition(ev(1, UP, AL), 0); o.onTransition(ev(2, UP, L2), 0); o.onTransition(ev(3, UP, L1), 0); o.queueTest(0);
    EXPECT(o, 0, 2, UP); EXPECT(o, 0, 3, UP); EXPECT(o, 0, 1, UP);
    TEST_ASSERT_TRUE(o.next(0, j)); TEST_ASSERT_EQUAL(Job::Kind::Test, j.kind); o.complete(true, true, 0);
    // "all clear" for the old alarm must not follow the new alarm
    o.onTransition(ev(2, OK, L2), 10); o.onTransition(ev(4, UP, L2), 11);
    EXPECT(o, 12, 2, OK); EXPECT(o, 12, 4, UP);
}
void missed_alarm_is_one_message() {   // no connection while it lasted
    Outbox o; o.configure({1, 300, true}); Job j;
    o.onTransition(ev(1, UP, L1), 0); TEST_ASSERT_TRUE(o.next(0, j)); o.complete(false, true, 0);
    o.onTransition(ev(1, OK, L1), 5); TEST_ASSERT_EQUAL(1, o.queued());
    EXPECT(o, 4000, 1, OK);
    o.onTransition(ev(2, UP, L1), 4001); QUIET(o, 4001);     // counts as alarm message: cooldown
    EXPECT(o, 4300, 2, UP);
}
void state_change_during_delivery() {
    Outbox o; o.configure({1, 300, true}); Job j;
    o.onTransition(ev(1, UP, L1), 0); TEST_ASSERT_TRUE(o.next(0, j)); QUIET(o, 0);
    o.onTransition(ev(1, OK, L1), 1); o.complete(true, true, 2);
    EXPECT(o, 2, 1, OK);
    Outbox p; p.configure({1, 0, true});                      // the old state failed: the new one is due at once
    p.onTransition(ev(1, UP, L1), 0); TEST_ASSERT_TRUE(p.next(0, j));
    p.onTransition(ev(1, ESC, L2), 1); p.complete(false, true, 5);
    EXPECT(p, 5, 1, ESC); TEST_ASSERT_EQUAL(0, p.queued());
}
void retry_ladder_and_giveup() {
    Outbox o; o.configure({1, 0, true}); Job j;
    o.onTransition(ev(1, UP, L2), 0);
    uint32_t now = 0; const uint32_t want[] = {10, 30, 60, 120, 300, 300, 300, 300, 300};
    for (uint32_t w : want) {
        TEST_ASSERT_TRUE(o.next(now, j));
        TEST_ASSERT_EQUAL(Outbox::Result::Retry, o.complete(false, true, now));
        TEST_ASSERT_EQUAL(w, o.waitS(now)); QUIET(o, now + w - 1);
        now += w;
    }
    TEST_ASSERT_TRUE(o.next(now, j));                         // the next one would be after 30 min
    TEST_ASSERT_EQUAL(Outbox::Result::GaveUp, o.complete(false, true, now)); TEST_ASSERT_EQUAL(0, o.queued());
    o.onTransition(ev(2, UP, L2), now + 1);
    TEST_ASSERT_TRUE(o.next(now + 1, j)); TEST_ASSERT_EQUAL(Outbox::Result::GaveUp, o.complete(false, false, now + 1));
    o.queueTest(now + 2); TEST_ASSERT_TRUE(o.next(now + 2, j));
    TEST_ASSERT_EQUAL(Outbox::Result::GaveUp, o.complete(false, true, now + 2));
}

void waiting_is_no_failure() {   // held back or offline for hours, then one failed attempt
    Outbox o; o.configure({1, 7200, true}); Job j;
    o.onTransition(ev(1, UP, L1), 0); EXPECT(o, 0, 1, UP);
    o.onTransition(ev(2, UP, L1), 10); TEST_ASSERT_TRUE(o.next(7200, j));
    TEST_ASSERT_EQUAL(Outbox::Result::Retry, o.complete(false, true, 7200));
    EXPECT(o, 7210, 2, UP);
    o.reset(); o.onTransition(ev(3, UP, L1), 7220); EXPECT(o, 7220, 3, UP);   // new recipient: no old cooldown
}

void updates() {
    Outbox o; Outbox::Cfg c; c.minSev = 1; c.gapS = 5; c.updates = true; o.configure(c); Job j;
    o.onTransition(ev(1, UP, AL), 0); EXPECT(o, 0, 1, UP);
    QUIET(o, 4); TEST_ASSERT_EQUAL(1, o.waitS(4)); TEST_ASSERT_EQUAL(0, o.waitS(5));
    TEST_ASSERT_TRUE(o.next(5, j)); TEST_ASSERT_TRUE(j.kind == Job::Kind::Update); TEST_ASSERT_EQUAL(1, j.t.event.id);
    TEST_ASSERT_TRUE(o.complete(true, true, 5) == Outbox::Result::Sent);
    o.onTransition(ev(2, UP, L1), 6); EXPECT(o, 6, 2, UP);     // an update delays no alarm
    int n = 0;
    for (uint32_t t = 7; t < 3600; t++) if (o.next(t, j)) { TEST_ASSERT_EQUAL(2, j.t.event.id); o.complete(true, true, t); n++; }
    TEST_ASSERT_TRUE_MESSAGE(n > 30 && n < 70, "less often the longer it lasts");
    o.onTransition(ev(2, OK, L1), 3600); EXPECT(o, 3600, 2, OK);
    o.onTransition(ev(1, OK, AL), 3601); EXPECT(o, 3601, 1, OK);
    for (uint32_t t = 3602; t < 9000; t++) TEST_ASSERT_FALSE(o.next(t, j));
    TEST_ASSERT_EQUAL(0xFFFFFFFFu, o.waitS(9000));
}

// Random alarms and failures. Checks the promises: no alarm message within the cooldown
// unless it is more severe, an all-clear for every reported alarm, and an alarm that stays
// active is reported in the end with its highest severity.
static void property(unsigned seed, bool clearOn, uint8_t minSev) {
    srand(seed);
    const uint32_t gap = rand() % 3 ? 60 : 0;
    Outbox o; o.configure({minSev, gap, clearOn}); Job j;
    struct Truth { uint8_t sev = 0, heard = 0; bool cleared = false, over = false; } tr[64];
    uint32_t next = 1, live[3] = {}, now = 0, lastAlarm = 0; uint8_t coolSev = 0; bool any = false, fl = false;
    auto step = [&](bool ok) {
        if (!fl) { fl = o.next(now, j); return; }
        o.complete(ok, true, now); fl = false;
        if (!ok) return;
        Truth& t = tr[j.t.event.id];
        const uint8_t s = (uint8_t)j.t.event.sev;
        if (j.t.kind == OK && t.heard) { t.over = true; return; }
        t.over = j.t.kind == OK;
        t.heard = s;
        const bool cool = any && now < lastAlarm + gap;
        // it may have been taken just before a cooldown can have changed: only one is in flight, so this is exact
        if (cool) TEST_ASSERT_TRUE_MESSAGE(s > coolSev, "alarm within the cooldown");
        coolSev = s; any = true; lastAlarm = now;
    };
    for (int i = 0; i < 3000 && next < 60; i++) {
        now += rand() % 15;
        const int k = rand() % 3;
        if (rand() % 4 == 0) {
            if (!live[k]) { live[k] = next++; tr[live[k]].sev = 1 + rand() % 3; o.onTransition(ev(live[k], UP, (Severity)tr[live[k]].sev), now); }
            else if (rand() % 2) { Truth& t = tr[live[k]]; if (t.sev < 3) { t.sev++; o.onTransition(ev(live[k], ESC, (Severity)t.sev), now); } }
            else { tr[live[k]].cleared = true; o.onTransition(ev(live[k], OK, (Severity)tr[live[k]].sev), now); live[k] = 0; }
        }
        step(rand() % 4 != 0);
    }
    for (int i = 0; i < 10000 && (o.queued() || fl); i++) { now += 31; step(true); }
    TEST_ASSERT_EQUAL(0, o.queued()); TEST_ASSERT_EQUAL(0u, o.dropped());
    for (uint32_t id = 1; id < next; id++) {
        if (!tr[id].cleared && tr[id].sev >= minSev) TEST_ASSERT_TRUE_MESSAGE(tr[id].heard, "active alarm never reported");
        if (tr[id].cleared && tr[id].heard && clearOn) TEST_ASSERT_TRUE_MESSAGE(tr[id].over, "all-clear missing");
    }
}
void properties() { for (unsigned s = 1; s <= 500; s++) { property(s, true, 1 + s % 3); property(s + 1000, false, 1 + s % 2); } }

int main() {
    UNITY_BEGIN();
    RUN_TEST(severity_filter); RUN_TEST(all_clear_never_waits); RUN_TEST(cooldown_holds_after_all_clear);
    RUN_TEST(more_severe_breaks_cooldown); RUN_TEST(all_clear_off); RUN_TEST(order_of_messages);
    RUN_TEST(missed_alarm_is_one_message); RUN_TEST(state_change_during_delivery); RUN_TEST(retry_ladder_and_giveup);
    RUN_TEST(waiting_is_no_failure); RUN_TEST(updates); RUN_TEST(properties);
    return UNITY_END();
}
