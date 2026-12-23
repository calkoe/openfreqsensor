#include <unity.h>
#include <string.h>
#include <stdlib.h>
#include <vector>
#include <map>
#include <random>
#include "history.h"
using namespace history;

void setUp() {}
void tearDown() {}

struct Raw { uint64_t up; bool valid; int16_t u; float ro; };

static uint8_t roUnits(float r) { float v = fabsf(r) / 0.02f; return v >= 255 ? 255 : (uint8_t)(v + 0.5f); }

// Brute force expectation for slot `s` of tier `t`.
static void expect(int t, const std::vector<Raw>& raw, uint64_t s, uint8_t* rec) {
    const uint64_t stepMs = (uint64_t)SPECS[t].stepS * 1000;
    int64_t sum = 0; uint32_t nv = 0, nt = 0; int mn = 32767, mx = -32768; uint8_t ro = 0;
    // raw sorted by time: binary scan
    size_t lo = 0, hi = raw.size();
    while (lo < hi) { size_t m = (lo + hi) / 2; if (raw[m].up / stepMs < s) lo = m + 1; else hi = m; }
    for (size_t i = lo; i < raw.size() && raw[i].up / stepMs == s; i++) {
        nt++;
        if (raw[i].valid) {
            nv++; sum += raw[i].u; mn = mn < raw[i].u ? mn : raw[i].u; mx = mx > raw[i].u ? mx : raw[i].u;
            uint8_t r = roUnits(raw[i].ro); if (r > ro) ro = r;
        }
    }
    int16_t a, lo16 = 0, hi16 = 0; uint8_t cov = 0;
    if (!nt) { fillGap(t, rec); return; }
    if (!nv) a = NO_SIGNAL;
    else {
        int64_t d = nv; a = (int16_t)(sum >= 0 ? (sum + d / 2) / d : -((-sum + d / 2) / d));
        lo16 = mn; hi16 = mx;
        uint32_t ex = SPECS[t].stepS * 4; uint32_t c = (nv * 100 + ex / 2) / ex; cov = c > 100 ? 100 : c; if (!cov) cov = 1;
    }
    if (SPECS[t].recSize == 6) { Rec0 r{lo16, a, hi16}; memcpy(rec, &r, 6); }
    else { Rec1 r{lo16, a, hi16, cov, ro}; memcpy(rec, &r, 8); }
}

static void compareAll(const Tiers& h, const std::vector<Raw>& raw, uint64_t nowMs) {
    for (int t = 0; t < TIERS; t++) {
        TierInfo in = h.info(t);
        std::vector<uint8_t> buf((size_t)in.count * in.recSize + 8);
        uint32_t first;
        size_t n = h.read(t, 0, buf.data(), in.count, first);
        TEST_ASSERT_EQUAL_UINT32(in.count, n);
        TEST_ASSERT_EQUAL_UINT32(in.oldestUp, first);
        TEST_ASSERT_TRUE(in.count <= in.capacity);
        uint64_t cur = nowMs / ((uint64_t)in.stepS * 1000);
        TEST_ASSERT_EQUAL_UINT64(cur, (uint64_t)first / in.stepS + n);
        for (size_t k = 0; k < n; k++) {
            uint8_t e[8];
            expect(t, raw, first / in.stepS + k, e);
            if (memcmp(e, &buf[k * in.recSize], in.recSize)) {
                char m[96]; snprintf(m, sizeof m, "tier %d record %zu of %zu", t, k, n);
                TEST_FAIL_MESSAGE(m);
            }
        }
    }
}

static void simulate(Tiers& h, std::vector<Raw>& raw, uint64_t& now, uint64_t seconds, std::mt19937& rng, bool gaps) {
    std::uniform_real_distribution<float> d(-0.3f, 0.3f);
    uint64_t end = now + seconds * 1000;
    int mode = 0; uint64_t modeUntil = now;
    while (now < end) {
        if (now >= modeUntil) {  // 0 ok, 1 no signal, 2 pause (not pushing)
            int r = rng() % 100;
            mode = r < 70 ? 0 : r < 85 ? 1 : (gaps ? 2 : 0);
            modeUntil = now + (rng() % 90000);
        }
        if (mode != 2) {
            bool valid = mode == 0;
            float hz = 50.0f + d(rng); float ro = d(rng) * 3;
            int16_t u = toUnits(hz);
            h.push(now, valid, u, ro);
            raw.push_back({now, valid, u, ro});
        }
        now += 250;
    }
}

void exact_vs_bruteforce_5_days() {
    Tiers h; TEST_ASSERT_TRUE(h.begin());
    std::vector<Raw> raw; std::mt19937 rng(42);
    uint64_t now = (1ull << 32) + 12345;  // beyond 2^32 ms
    simulate(h, raw, now, 5 * 86400, rng, true);
    h.push(now, true, 0, 0); raw.push_back({now, true, 0, 0});
    compareAll(h, raw, now);
}

void no_gaps_exact_and_wraparound() {
    Tiers h; h.begin();
    std::vector<Raw> raw; std::mt19937 rng(7);
    uint64_t now = 1000;
    simulate(h, raw, now, 2 * 3600 + 17, rng, false);  // tier0 wraps (1800), tier1 wraps (1080 * 10 s = 3 h? no) 
    compareAll(h, raw, raw.back().up);
    TEST_ASSERT_EQUAL_UINT32(1800, h.info(0).count);
}

void gap_records() {
    Tiers h; h.begin();
    for (uint64_t t = 10000; t < 20000; t += 250) h.push(t, true, 100, 0);
    for (uint64_t t = 30000; t < 32000; t += 250) h.push(t, true, 100, 0);
    h.push(32000, true, 100, 0);
    uint8_t buf[64 * 6]; uint32_t first;
    size_t n = h.read(0, 0, buf, 64, first);
    TEST_ASSERT_EQUAL_UINT32(10, first);
    TEST_ASSERT_EQUAL(22, n);  // 10..31
    Rec0* r = (Rec0*)buf;
    TEST_ASSERT_EQUAL_INT16(100, r[0].avg);
    TEST_ASSERT_EQUAL_INT16(NO_MEASUREMENT, r[10].avg);
    TEST_ASSERT_EQUAL_INT16(0, r[10].mn);
    TEST_ASSERT_EQUAL_INT16(NO_MEASUREMENT, r[19].avg);
    TEST_ASSERT_EQUAL_INT16(100, r[20].avg);
}

void huge_pause_is_cheap_and_correct() {
    Tiers h; h.begin();
    for (uint64_t t = 0; t < 600000; t += 250) h.push(t, true, 5, 0);
    uint64_t later = 600000ull + 100ull * 365 * 86400 * 1000;  // 100 years
    h.push(later, true, 7, 0);
    h.push(later + 250, true, 7, 0);
    h.push(later + 1000, true, 7, 0);
    for (int t = 0; t < TIERS; t++) {
        TierInfo in = h.info(t);
        TEST_ASSERT_EQUAL_UINT32(in.capacity, in.count);
        std::vector<uint8_t> b((size_t)in.count * in.recSize); uint32_t first;
        size_t n = h.read(t, 0, b.data(), in.count, first);
        TEST_ASSERT_EQUAL(in.count, n);
        for (size_t k = 0; k < n; k++) {
            int16_t avg; memcpy(&avg, &b[k * in.recSize + 2], 2);
            if (k + 1 < n) TEST_ASSERT_EQUAL_INT16(NO_MEASUREMENT, avg);
        }
        // last finished record of tier 0 is the one with the sample at `later`
        if (t == 0) { int16_t avg; memcpy(&avg, &b[(n - 1) * 6 + 2], 2); TEST_ASSERT_EQUAL_INT16(7, avg); }
    }
}

void signal_loss_and_rocof_saturation() {
    Tiers h; h.begin();
    for (int k = 0; k < 40; k++) h.push(k * 250ull, false, 0, 9);    // 10 s no signal
    for (int k = 40; k < 80; k++) h.push(k * 250ull, true, -50, -9.0f);  // saturates
    h.push(20000, true, 0, 0);
    uint8_t b[16]; uint32_t first;
    TEST_ASSERT_EQUAL(1, h.read(1, 0, b, 1, first));
    Rec1 a; memcpy(&a, b, 8);
    TEST_ASSERT_EQUAL_INT16(NO_SIGNAL, a.avg); TEST_ASSERT_EQUAL_UINT8(0, a.cov); TEST_ASSERT_EQUAL_UINT8(0, a.rocof);
    TEST_ASSERT_EQUAL(1, h.read(1, 10, b, 1, first));
    memcpy(&a, b, 8);
    TEST_ASSERT_EQUAL_INT16(-50, a.avg); TEST_ASSERT_EQUAL_UINT8(100, a.cov); TEST_ASSERT_EQUAL_UINT8(255, a.rocof);
}

void reader_overtaken() {
    Tiers h; h.begin();
    uint64_t now = 0;
    for (; now < 1800 * 1000ull + 5000; now += 250) h.push(now, true, 1, 0);
    TierInfo in = h.info(0);
    TEST_ASSERT_EQUAL_UINT32(1800, in.count);
    uint32_t oldest = in.oldestUp;
    // writer advances 100 s while the reader still wants the old start
    for (int k = 0; k < 400; k++, now += 250) h.push(now, true, 1, 0);
    uint8_t b[10 * 6]; uint32_t first;
    size_t n = h.read(0, oldest, b, 10, first);
    TEST_ASSERT_EQUAL_UINT32(oldest + 100, first);
    TEST_ASSERT_EQUAL(10, n);
    // request beyond the end
    TEST_ASSERT_EQUAL(0, h.read(0, 100000, b, 10, first));
    // partially overlapping request at an unaligned uptime
    n = h.read(0, h.info(0).oldestUp + 3, b, 2, first);
    TEST_ASSERT_EQUAL_UINT32(h.info(0).oldestUp + 3, first); TEST_ASSERT_EQUAL(2, n);
}

void empty_and_out_of_range() {
    Tiers h; h.begin();
    uint8_t b[8]; uint32_t first;
    TEST_ASSERT_EQUAL(0, h.info(2).count);
    TEST_ASSERT_EQUAL(0, h.read(2, 0, b, 1, first));
    TEST_ASSERT_EQUAL_INT16(RANGE_LIMIT, toUnits(60.0f));
    TEST_ASSERT_EQUAL_INT16(-RANGE_LIMIT, toUnits(40.0f));
    TEST_ASSERT_EQUAL_INT16(0, toUnits(NAN));
    TEST_ASSERT_EQUAL_INT16(-5, toUnits(49.999f));
    TEST_ASSERT_EQUAL(6 * 1800 + 8 * 1080 + 8 * 1536, h.bytes());
}

// ---- events
static ofs::AlarmTransition tr(ofs::Transition k, uint32_t id, ofs::Severity sev, bool active = true) {
    ofs::AlarmTransition t; t.kind = k; t.event.id = id; t.event.sev = sev; t.event.type = ofs::AlarmType::Deviation;
    t.event.startUp = id * 10; t.event.active = active; return t;
}

void range_min_max() {
    Tiers h; TEST_ASSERT_TRUE(h.begin());
    int16_t mn, mx;
    TEST_ASSERT_FALSE(h.range(0, 0, mn, mx));
    std::mt19937 rng(7); std::vector<Raw> raw; uint64_t now = 5000;
    simulate(h, raw, now, 30 * 3600, rng, true);
    uint64_t last = raw.back().up;
    const uint32_t spans[] = {900, 3600, 86400};
    for (int t = 0; t < 3; t++) {
        uint64_t step = SPECS[t].stepS;
        uint64_t from = (last / 1000 - spans[t]) / step * step;       // whole steps
        int a = 32767, b = -32768;
        for (auto& r : raw) if (r.up / 1000 >= from && r.valid) { a = r.u < a ? r.u : a; b = r.u > b ? r.u : b; }
        TEST_ASSERT_TRUE(h.range(t, last / 1000 - spans[t], mn, mx));
        TEST_ASSERT_EQUAL(a, mn); TEST_ASSERT_EQUAL(b, mx);
    }
    for (int i = 0; i < 4 * 1000; i++) h.push(now += 250, false, 0, 0);
    TEST_ASSERT_FALSE(h.range(0, now / 1000 - 900, mn, mx));          // only "no signal"
}

void events_basic() {
    EventLog l;
    l.apply(tr(ofs::Transition::Raised, 1, ofs::Severity::Alert));
    l.apply(tr(ofs::Transition::Raised, 2, ofs::Severity::Level1));
    uint32_t g = l.generation();
    l.apply(tr(ofs::Transition::Escalated, 1, ofs::Severity::Level2));
    TEST_ASSERT_TRUE(l.generation() != g);
    ofs::AlarmEvent o[8];
    TEST_ASSERT_EQUAL(2, l.events(0, o, 8));
    TEST_ASSERT_EQUAL(2, o[0].id); TEST_ASSERT_EQUAL(1, o[1].id);
    TEST_ASSERT_EQUAL((int)ofs::Severity::Level2, (int)o[1].sev);
    ofs::AlarmEvent u; TEST_ASSERT_TRUE(l.latestUnacked(u)); TEST_ASSERT_EQUAL(1, u.id);  // most severe
    l.ack(1);
    TEST_ASSERT_TRUE(l.latestUnacked(u)); TEST_ASSERT_EQUAL(2, u.id);
    g = l.generation(); l.ack(1); TEST_ASSERT_EQUAL(g, l.generation());  // no change
    auto c = tr(ofs::Transition::Cleared, 1, ofs::Severity::Level2, false); c.event.endUp = 99;
    l.apply(c);
    TEST_ASSERT_EQUAL(1, l.events(2, o, 8)); TEST_ASSERT_FALSE(o[0].active); TEST_ASSERT_TRUE(o[0].acked); TEST_ASSERT_EQUAL(99, o[0].endUp);
    TEST_ASSERT_EQUAL(1, l.unacked());
    l.ack(0); TEST_ASSERT_EQUAL(0, l.unacked()); TEST_ASSERT_FALSE(l.latestUnacked(u));
    l.apply(tr(ofs::Transition::Cleared, 77, ofs::Severity::Alert, false));  // unknown: ignored
    TEST_ASSERT_EQUAL(2, l.count());
    TEST_ASSERT_EQUAL(1, l.events(0, o, 1));
}

void events_full_drops_oldest_inactive() {
    EventLog l;
    l.apply(tr(ofs::Transition::Raised, 1, ofs::Severity::Alert));  // stays active
    for (uint32_t i = 2; i <= 64; i++) {
        l.apply(tr(ofs::Transition::Raised, i, ofs::Severity::Alert));
        if (i > 2) l.apply(tr(ofs::Transition::Cleared, i, ofs::Severity::Alert, false));
    }
    TEST_ASSERT_EQUAL(64, l.count());
    l.apply(tr(ofs::Transition::Raised, 65, ofs::Severity::Alert));
    TEST_ASSERT_EQUAL(64, l.count());
    ofs::AlarmEvent o[64];
    size_t n = l.events(0, o, 64);
    TEST_ASSERT_EQUAL(64, n);
    TEST_ASSERT_EQUAL(65, o[0].id);
    bool has1 = false, has3 = false;
    for (size_t i = 0; i < n; i++) { has1 |= o[i].id == 1; has3 |= o[i].id == 3; }
    TEST_ASSERT_TRUE(has1);       // active one kept
    TEST_ASSERT_FALSE(has3);      // oldest inactive (id 2 is active too) dropped
    for (uint32_t i = 66; i < 200; i++) l.apply(tr(ofs::Transition::Raised, i, ofs::Severity::Alert));  // all active: still bounded
    TEST_ASSERT_EQUAL(64, l.count());
}

void events_auto_ack() {
    EventLog l; ofs::AlarmTransition t; t.kind = ofs::Transition::Raised;
    for (uint32_t id = 1; id <= 3; id++) { t.event = ofs::AlarmEvent(); t.event.id = id; t.event.startUp = 100; t.event.active = true; t.kind = ofs::Transition::Raised; l.apply(t);
        if (id < 3) { t.kind = ofs::Transition::Cleared; t.event.active = false; t.event.endUp = 100 * id; l.apply(t); } }
    TEST_ASSERT_EQUAL(0, l.ackEnded(159, 60)); TEST_ASSERT_EQUAL(3, l.unacked());
    uint32_t g = l.generation();
    TEST_ASSERT_EQUAL(1, l.ackEnded(160, 60)); TEST_ASSERT_EQUAL(2, l.unacked()); TEST_ASSERT_EQUAL(g + 1, l.generation());
    TEST_ASSERT_EQUAL(1, l.ackEnded(100000, 60)); TEST_ASSERT_EQUAL(1, l.unacked());  // an active alarm stays open
}

void live_ring() {
    LiveRing r; LiveSample o[240]; uint32_t last;
    TEST_ASSERT_EQUAL(0, r.read(0, o, 240, last)); TEST_ASSERT_EQUAL(0, last);
    for (int i = 1; i <= 500; i++) r.push(i == 300 ? INT32_MIN : i);
    size_t n = r.read(0, o, 240, last);
    TEST_ASSERT_EQUAL(240, n); TEST_ASSERT_EQUAL(500, last);
    TEST_ASSERT_EQUAL(261, o[0].seq); TEST_ASSERT_EQUAL(500, o[239].seq);
    TEST_ASSERT_EQUAL(INT32_MIN, o[39].mHz10);
    TEST_ASSERT_EQUAL(5, r.read(495, o, 240, last)); TEST_ASSERT_EQUAL(496, o[0].seq);
    TEST_ASSERT_EQUAL(0, r.read(500, o, 240, last));
    TEST_ASSERT_EQUAL(0, r.read(9999, o, 240, last));  // client ahead (restart): nothing
    TEST_ASSERT_EQUAL(10, r.read(0, o, 10, last)); TEST_ASSERT_EQUAL(261, o[0].seq); TEST_ASSERT_EQUAL(270, o[9].seq);
    TEST_ASSERT_EQUAL(10, r.read(270, o, 10, last)); TEST_ASSERT_EQUAL(271, o[0].seq); TEST_ASSERT_EQUAL(500, last);
}

void small_fine_tier() {
    static Tiers t; TEST_ASSERT_TRUE(t.begin(nullptr, 900));
    TEST_ASSERT_EQUAL(900, t.capacity(0)); TEST_ASSERT_EQUAL(SPECS[1].capacity, t.capacity(1));
    for (uint32_t s = 0; s < 4000; s++) for (int k = 0; k < 4; k++) t.push(1000ull * s + 250 * k, true, (int16_t)(s % 1000), 0);
    TierInfo i = t.info(0); TEST_ASSERT_EQUAL(900, i.capacity); TEST_ASSERT_EQUAL(900, i.count); TEST_ASSERT_EQUAL(3099, i.oldestUp);
    static uint8_t out[1000 * 6]; uint32_t first;
    TEST_ASSERT_EQUAL(900, t.read(0, 0, out, 1000, first)); TEST_ASSERT_EQUAL(3099, first);
    for (int k = 0; k < 900; k++) { Rec0 r; memcpy(&r, out + 6 * k, 6); TEST_ASSERT_EQUAL((3099 + k) % 1000, r.avg); }
    int16_t mn, mx; TEST_ASSERT_TRUE(t.range(0, 3100, mn, mx)); TEST_ASSERT_EQUAL(100, mn); TEST_ASSERT_EQUAL(999, mx);
}
int main() {
    UNITY_BEGIN();
    RUN_TEST(exact_vs_bruteforce_5_days);
    RUN_TEST(no_gaps_exact_and_wraparound);
    RUN_TEST(gap_records);
    RUN_TEST(huge_pause_is_cheap_and_correct);
    RUN_TEST(signal_loss_and_rocof_saturation);
    RUN_TEST(reader_overtaken);
    RUN_TEST(empty_and_out_of_range);
    RUN_TEST(range_min_max);
    RUN_TEST(events_basic);
    RUN_TEST(events_full_drops_oldest_inactive);
    RUN_TEST(events_auto_ack);
    RUN_TEST(live_ring);
    RUN_TEST(small_fine_tier);
    return UNITY_END();
}
