#include <unity.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#include <algorithm>
#include "net_core.h"
using namespace netcore;

void setUp() {}
void tearDown() {}

// ---- simulated driver and world --------------------------------------------
struct Ev { uint32_t at; int kind; uint8_t arg; };  // kind: 0 connected, 1 disconnected, 2 gotip, 3 scandone(arg=found), 4 lostip
struct Sim {
    Machine m;
    Config cfg;
    uint32_t now;
    uint32_t t0;
    bool routerUp = true, credsOk = true, trialCredsOk = true, dhcpOk = true;
    uint8_t failReason = R_NO_AP;      // reason when credentials are wrong: set below
    uint8_t badCredReason = R_AUTH_FAIL;
    bool scanBroken = false;
    bool linked = false, hasIp = false, apUp = false;
    int clients = 0;
    std::vector<Ev> pend;
    // counters
    int connects = 0, scans = 0, restarts = 0, apStarts = 0, apStops = 0, saves = 0, blindWhileAp = 0, disconnects = 0;
    uint32_t lastScan = 0;
    int minScanGapMs = 1 << 30;
    int unreachableSteps = 0;
    bool checkTimer = true;
    bool lastActWasTrial = false;

    Sim(uint32_t start, Config c, uint32_t seed = 7) : m(seed), cfg(c), now(start), t0(start) {
        m.start(now, cfg);
    }
    uint32_t secs() const { return (now - t0) / 1000; }
    void sched(uint32_t d, int kind, uint8_t arg = 0) { pend.push_back({now + d, kind, arg}); }
    void cancelConn() {
        pend.erase(std::remove_if(pend.begin(), pend.end(), [](const Ev& e) { return e.kind != 1 || false; }), pend.end());
    }
    void exec(const Action& a) {
        switch (a.act) {
            case Act::Connect: {
                connects++;
                if (apUp && a.channel == 0) blindWhileAp++;
                cancelConn();
                bool ok = a.trial ? trialCredsOk : credsOk;
                if (!routerUp) sched(1500, 1, R_NO_AP);
                else if (!ok) sched(3000, 1, badCredReason);
                else {
                    sched(1000, 0, 6);
                    if (dhcpOk) sched(1800, 2);
                }
                break;
            }
            case Act::Disconnect:
                disconnects++;
                cancelConn();
                if (linked) { sched(50, 1, R_ASSOC_LEAVE); }
                linked = false; hasIp = false;
                break;
            case Act::Scan: {
                scans++;
                if (scans > 1 && (int)(now - lastScan) < minScanGapMs) minScanGapMs = (int)(now - lastScan);
                lastScan = now;
                sched(1500, 3, routerUp && !scanBroken ? 1 : 0);
                break;
            }
            case Act::StartAp: apUp = true; apStarts++; break;
            case Act::StopAp: apUp = false; apStops++; break;
            case Act::RestartDriver:
                restarts++;
                pend.clear(); linked = false; hasIp = false; apUp = false;
                m.onDriverRestarted(now);
                break;
            case Act::SaveTrial: saves++; credsOk = trialCredsOk; break;
        }
    }
    void deliver(const Ev& e) {
        switch (e.kind) {
            case 0:
                if (!routerUp) { linked = false; m.onDisconnected(now, R_NO_AP); break; }
                linked = true; m.onConnected(now, e.arg); break;
            case 1: linked = false; hasIp = false; m.onDisconnected(now, e.arg); break;
            case 2: if (linked && routerUp) { hasIp = true; m.onGotIp(now); } break;
            case 3: m.onScanDone(now, e.arg, 6); break;
            case 4: hasIp = false; m.onLostIp(now); break;
        }
    }
    void tick() {
        std::sort(pend.begin(), pend.end(), [](const Ev& a, const Ev& b) { return (int32_t)(a.at - b.at) < 0; });
        while (!pend.empty() && (int32_t)(pend[0].at - now) <= 0) {
            Ev e = pend[0]; pend.erase(pend.begin());
            deliver(e);
        }
        Action acts[MAX_ACTIONS];
        size_t n = m.step(now, acts, MAX_ACTIONS);
        for (size_t i = 0; i < n; i++) exec(acts[i]);
        if (checkTimer) {
            Phase p = m.phase();
            uint32_t w;
            bool has = m.nextWake(now, w);
            if ((p == Phase::Wait || p == Phase::Scan || p == Phase::Connect || p == Phase::Dhcp) && !has) unreachableSteps++;
        }
    }
    void run(uint32_t ms, uint32_t dt = 100) {
        uint32_t end = now + ms;
        while ((int32_t)(end - now) > 0) { now += dt; tick(); }
    }
    void setClients(int n) { clients = n; m.onApClients(now, (uint8_t)n); }
    // router goes away: link drops
    void routerOff() {
        routerUp = false;
        if (linked) sched(300, 1, 200);
        hasIp = false;
    }
    void routerOn() { routerUp = true; }
    bool runUntil(State s, uint32_t maxMs) {
        uint32_t end = now + maxMs;
        while ((int32_t)(end - now) > 0) { now += 100; tick(); if (m.state() == s) return true; }
        return false;
    }
};

static Config conf() { Config c; c.configured = true; c.apAuto = true; c.apDelayS = 120; return c; }
static const uint32_t STARTS[] = {1000, 0xFFFFFFFFu - 600000u};

// Outages after weeks of uptime: stamps older than 2^31 ms must not look like the future.
static void outageAfterDays(int firstDay, int secondDay) {
    const uint32_t DAY = 86400000u;
    Sim s(1000, conf());
    TEST_ASSERT_TRUE(s.runUntil(State::Online, 20000));
    int day = 0;
    for (int target : {firstDay, secondDay}) {
        if (!target) continue;
        for (; day < target; day++) s.run(DAY, 2000);
        s.routerOff();
        s.run(1200000);
        TEST_ASSERT_TRUE_MESSAGE(s.apUp, "fallback AP must start");
        s.routerOn();
        TEST_ASSERT_TRUE_MESSAGE(s.runUntil(State::Online, 300000), "must reconnect within 5 min");
    }
}
void outages_after_weeks() {
    outageAfterDays(0, 30); outageAfterDays(10, 45); outageAfterDays(10, 55); outageAfterDays(20, 52); outageAfterDays(24, 26);
}

// ---- tests -----------------------------------------------------------------
void unconfigured_start() {
    Config c; c.configured = false;
    Sim s(5000, c);
    s.run(1000);
    TEST_ASSERT_TRUE(s.apUp);
    TEST_ASSERT_EQUAL(1, s.apStarts);
    TEST_ASSERT_EQUAL((int)State::Unconfigured, (int)s.m.state());
    s.run(600000);
    TEST_ASSERT_EQUAL(0, s.connects + s.scans);
    TEST_ASSERT_TRUE(s.apUp);
    // becomes configured: connects, AP lingers until Online, then goes
    s.cfg.configured = true; s.m.setConfig(s.now, s.cfg);
    TEST_ASSERT_TRUE(s.runUntil(State::Online, 120000));
    s.run(10000);
    TEST_ASSERT_FALSE(s.apUp);
    TEST_ASSERT_EQUAL(0, s.blindWhileAp);
}

void good_connect() {
    Sim s(1000, conf());
    TEST_ASSERT_TRUE(s.runUntil(State::Online, 20000));
    TEST_ASSERT_EQUAL(1, s.connects);
    s.run(600000);
    TEST_ASSERT_EQUAL(0, s.apStarts);
    TEST_ASSERT_EQUAL((int)State::Online, (int)s.m.state());
}

static void wrong_password(uint32_t start, uint8_t reason, bool expectRestart) {
    Sim s(start, conf());
    s.credsOk = false; s.badCredReason = reason;
    s.run(100000);
    TEST_ASSERT_EQUAL((int)State::Connecting, (int)s.m.state());
    TEST_ASSERT_FALSE(s.apUp);
    TEST_ASSERT_TRUE(s.runUntil(State::Fallback, 40000));
    TEST_ASSERT_TRUE(s.secs() >= 120 && s.secs() <= 125);
    s.run(1000);
    TEST_ASSERT_TRUE(s.apUp);
    s.run(3u * 3600000);
    TEST_ASSERT_EQUAL((int)State::Fallback, (int)s.m.state());
    TEST_ASSERT_TRUE(s.apUp);
    TEST_ASSERT_EQUAL(1 + s.restarts, s.apStarts);
    TEST_ASSERT_EQUAL(0, s.blindWhileAp);
    TEST_ASSERT_TRUE(s.minScanGapMs >= 28000);   // jitter-free rule: >= ~30 s
    TEST_ASSERT_TRUE(s.scans < 3 * 120 + 70);
    if (expectRestart) { TEST_ASSERT_TRUE(s.restarts >= 5 && s.restarts <= 19); }
    else TEST_ASSERT_EQUAL(0, s.restarts);
    TEST_ASSERT_EQUAL(0, s.unreachableSteps);
    // then the password is right again
    s.credsOk = true;
    TEST_ASSERT_TRUE(s.runUntil(State::Online, 200000));
}
void wrong_password_forever() { for (uint32_t st : STARTS) wrong_password(st, R_AUTH_FAIL, false); }
void wrong_password_handshake_restarts_bounded() { for (uint32_t st : STARTS) wrong_password(st, R_HANDSHAKE, true); }

static void router_off_3h(uint32_t start) {
    Sim s(start, conf());
    TEST_ASSERT_TRUE(s.runUntil(State::Online, 20000));
    s.run(5000);
    s.routerOff();
    s.run(100000);
    TEST_ASSERT_EQUAL((int)State::Connecting, (int)s.m.state());   // full delay for a link that was online
    TEST_ASSERT_FALSE(s.apUp);
    s.run(30000);
    TEST_ASSERT_EQUAL((int)State::Fallback, (int)s.m.state());
    s.run(3u * 3600000);
    TEST_ASSERT_TRUE(s.apUp);
    TEST_ASSERT_EQUAL(1, s.apStarts);
    TEST_ASSERT_INT_WITHIN(3, s.scans / 4, s.blindWhileAp);   // every 5th attempt
    TEST_ASSERT_EQUAL(0, s.restarts);        // SSID not visible: no driver restart needed
    TEST_ASSERT_EQUAL(0, s.unreachableSteps);
    s.routerOn();
    TEST_ASSERT_TRUE(s.runUntil(State::Online, 40000));
    s.run(8000);
    TEST_ASSERT_FALSE(s.apUp);               // AP gone right after Online
}
void router_off_for_3h_then_back() { for (uint32_t st : STARTS) router_off_3h(st); }

void flapping_link_every_10s_for_1h() {
    Sim s(1000, conf());
    TEST_ASSERT_TRUE(s.runUntil(State::Online, 20000));
    int onlineSteps = 0, total = 0;
    for (int i = 0; i < 360; i++) {
        s.routerOff(); s.run(10000);
        s.routerOn(); s.run(10000);
    }
    for (int i = 0; i < 100; i++) { s.run(1000); total++; if (s.m.state() == State::Online) onlineSteps++; }
    TEST_ASSERT_EQUAL(0, s.apStarts);
    TEST_ASSERT_EQUAL(0, s.restarts);
    TEST_ASSERT_EQUAL(0, s.unreachableSteps);
    TEST_ASSERT_EQUAL(total, onlineSteps);
    // reconnect attempts are bounded by backoff
    TEST_ASSERT_TRUE(s.connects < 1500);
}

void dhcp_failure() {
    Sim s(1000, conf());
    s.dhcpOk = false;
    s.run(120000);
    TEST_ASSERT_TRUE(s.m.state() != State::Online);
    TEST_ASSERT_TRUE(s.connects >= 4);
    TEST_ASSERT_TRUE(s.disconnects >= 3);
    s.dhcpOk = true;
    TEST_ASSERT_TRUE(s.runUntil(State::Online, 90000));
}

void stale_connected_without_ip() {
    Sim s(1000, conf());
    s.m.onConnected(s.now, 6);  // "connected" and nothing else ever
    s.m.step(s.now, nullptr, 0);
    s.dhcpOk = false;
    s.run(14000);
    TEST_ASSERT_EQUAL((int)Phase::Dhcp, (int)s.m.phase());
    s.run(3000);
    TEST_ASSERT_TRUE(s.disconnects >= 1);
    // online, then IP lost without disconnect
    s.dhcpOk = true;
    TEST_ASSERT_TRUE(s.runUntil(State::Online, 90000));
    s.sched(0, 4);
    s.run(1000);
    TEST_ASSERT_TRUE(s.m.state() != State::Online);
    s.run(16000);
    TEST_ASSERT_TRUE(s.disconnects >= 2);
    TEST_ASSERT_TRUE(s.runUntil(State::Online, 90000));
}

void disconnect_reasons() {
    const uint8_t reasons[] = {2 /*AUTH_EXPIRE*/, R_ASSOC_LEAVE, R_AUTH_FAIL, 200 /*BEACON*/, R_NO_AP, 1, R_HANDSHAKE, 6, 7};
    for (uint8_t r : reasons) {
        Sim s(1000, conf());
        TEST_ASSERT_TRUE(s.runUntil(State::Online, 20000));
        s.run(2000);
        s.linked = false; s.hasIp = false;
        s.m.onDisconnected(s.now, r);
        TEST_ASSERT_TRUE(s.m.state() != State::Online);
        TEST_ASSERT_EQUAL(r, s.m.lastReason());
        TEST_ASSERT_TRUE_MESSAGE(s.runUntil(State::Online, 30000), "reconnect");
        TEST_ASSERT_EQUAL(0, s.apStarts);
    }
    // the core retried by itself during our wait: tolerated
    Sim s(1000, conf());
    TEST_ASSERT_TRUE(s.runUntil(State::Online, 20000));
    s.linked = false; s.hasIp = false;
    s.m.onDisconnected(s.now, 2);
    s.linked = true; s.m.onConnected(s.now + 500, 6);
    s.hasIp = true; s.m.onGotIp(s.now + 1500);
    TEST_ASSERT_EQUAL((int)State::Online, (int)s.m.state());
}

void ap_client_present_in_fallback() {
    Sim s(1000, conf());
    s.credsOk = false; s.badCredReason = R_AUTH_FAIL;
    TEST_ASSERT_TRUE(s.runUntil(State::Fallback, 200000));
    s.run(2000);
    s.setClients(1);
    int before = s.scans;
    s.minScanGapMs = 1 << 30;
    s.run(3600000);
    int n = s.scans - before;
    TEST_ASSERT_TRUE_MESSAGE(n <= 61 && n >= 50, "scan every minute with clients");
    TEST_ASSERT_TRUE(s.minScanGapMs >= 58000);
    TEST_ASSERT_EQUAL(0, s.blindWhileAp);
    TEST_ASSERT_TRUE(s.apUp);
    // connectNow overrides the interval
    int sc = s.scans;
    s.m.connectNow(s.now);
    s.run(500);
    TEST_ASSERT_EQUAL(sc + 1, s.scans);
    // router fine again, client still connected: the AP goes nevertheless
    s.credsOk = true;
    TEST_ASSERT_TRUE(s.runUntil(State::Online, 70000));
    s.run(8000);
    TEST_ASSERT_FALSE(s.apUp);
}

// A single missed scan must not make new credentials fail.
void trial_survives_missed_scan() {
    Config c; c.configured = false;
    Sim s(1000, c);
    s.run(2000); s.setClients(1);
    s.scanBroken = true;
    s.m.startTrial(s.now);
    TEST_ASSERT_TRUE(s.runUntil(State::Online, 30000));
    TEST_ASSERT_EQUAL((int)Trial::Ok, (int)s.m.trial());
}

// The scan never sees the network (it did so because of a time limit in the Arduino core).
void scan_blind_still_reconnects() {
    Sim s(1000, conf());
    TEST_ASSERT_TRUE(s.runUntil(State::Online, 20000));
    s.scanBroken = true;
    s.routerOff();
    s.run(1200000);
    TEST_ASSERT_TRUE(s.apUp);
    s.routerOn();
    TEST_ASSERT_TRUE(s.runUntil(State::Online, 200000));
    s.run(8000);
    TEST_ASSERT_FALSE(s.apUp);
}

// Switched on by hand while the WiFi is missing: closes when it is back.
void manual_ap_ends_with_wifi() {
    Config c = conf(); c.apAuto = false;
    Sim s(1000, c);
    TEST_ASSERT_TRUE(s.runUntil(State::Online, 20000));
    s.routerOff(); s.run(60000);
    s.m.setAp(s.now, true); s.run(1000); s.setClients(1);
    TEST_ASSERT_TRUE(s.apUp);
    s.run(600000);
    TEST_ASSERT_TRUE(s.apUp);
    s.routerOn();
    TEST_ASSERT_TRUE(s.runUntil(State::Online, 100000));
    s.run(8000);
    TEST_ASSERT_FALSE(s.apUp);
}

// WiFi visible but never usable, somebody stays on the AP: the driver restart comes later, but it comes.
void driver_restart_with_ap_client() {
    Sim s(1000, conf());
    s.credsOk = false; s.badCredReason = R_HANDSHAKE;
    TEST_ASSERT_TRUE(s.runUntil(State::Fallback, 200000));
    s.setClients(1);
    s.run(20u * 60000);
    TEST_ASSERT_EQUAL(0, s.restarts);
    s.run(20u * 60000);
    TEST_ASSERT_EQUAL(1, s.restarts);
}

void manual_ap() {
    Sim s(1000, conf());
    TEST_ASSERT_TRUE(s.runUntil(State::Online, 20000));
    s.m.setAp(s.now, true);
    s.run(1000);
    TEST_ASSERT_TRUE(s.apUp);
    s.run(29u * 60000);
    TEST_ASSERT_TRUE(s.apUp);          // manual: not after 2 min
    s.run(2u * 60000);
    TEST_ASSERT_FALSE(s.apUp);         // 30 min without client
    // with a client it stays
    s.m.setAp(s.now, true); s.run(1000); s.setClients(1);
    s.run(2u * 3600000);
    TEST_ASSERT_TRUE(s.apUp);
    s.m.setAp(s.now, false); s.run(1000);
    TEST_ASSERT_FALSE(s.apUp);
    // off ends fallback AP until next outage
    s.setClients(0);
    s.routerOff();
    TEST_ASSERT_TRUE(s.runUntil(State::Fallback, 200000));
    s.run(1000);
    TEST_ASSERT_TRUE(s.apUp);
    s.m.setAp(s.now, false); s.run(10u * 60000);
    TEST_ASSERT_FALSE(s.apUp);
    s.routerOn();
    TEST_ASSERT_TRUE(s.runUntil(State::Online, 400000));
    s.routerOff();
    TEST_ASSERT_TRUE(s.runUntil(State::Fallback, 400000));
    s.run(2000);
    TEST_ASSERT_TRUE(s.apUp);
}

void ap_mode_manual_never_automatic() {
    Config c = conf(); c.apAuto = false;
    Sim s(1000, c);
    TEST_ASSERT_TRUE(s.runUntil(State::Online, 20000));
    s.routerOff();
    s.run(3600000);
    TEST_ASSERT_EQUAL(0, s.apStarts);
    TEST_ASSERT_EQUAL((int)State::Connecting, (int)s.m.state());
    s.routerOn();
    TEST_ASSERT_TRUE(s.runUntil(State::Online, 100000));
    // unconfigured: AP anyway
    Config u = c; u.configured = false;
    Sim s2(1000, u);
    s2.run(2000);
    TEST_ASSERT_TRUE(s2.apUp);
}

void trial_ok() {
    Sim s(1000, conf());
    TEST_ASSERT_TRUE(s.runUntil(State::Online, 20000));
    s.credsOk = true; s.trialCredsOk = true;
    s.m.startTrial(s.now);
    s.run(500);
    TEST_ASSERT_EQUAL((int)Trial::Running, (int)s.m.trial());
    TEST_ASSERT_TRUE(s.apUp);          // access point for the browser during the trial
    s.run(15000);
    TEST_ASSERT_EQUAL((int)Trial::Ok, (int)s.m.trial());
    TEST_ASSERT_EQUAL(1, s.saves);
    TEST_ASSERT_EQUAL((int)State::Online, (int)s.m.state());
    TEST_ASSERT_EQUAL(0, s.blindWhileAp);
}

void trial_failed_returns_to_old_network() {
    for (uint8_t reason : {R_AUTH_FAIL, R_HANDSHAKE, R_NO_AP}) {
        Sim s(1000, conf());
        TEST_ASSERT_TRUE(s.runUntil(State::Online, 20000));
        s.credsOk = true; s.trialCredsOk = false; s.badCredReason = reason;
        s.m.startTrial(s.now);
        s.run(1000);
        TEST_ASSERT_TRUE(s.apUp);
        // trial only succeeds if the trial creds work: the sim picks per action.trial flag
        s.run(50000);
        TEST_ASSERT_TRUE(s.apUp);      // AP stays through the trial
        s.run(20000);
        TEST_ASSERT_EQUAL((int)Trial::Failed, (int)s.m.trial());
        TEST_ASSERT_EQUAL(0, s.saves);
        TEST_ASSERT_TRUE_MESSAGE(s.runUntil(State::Online, 120000), "back on old network");
    }
}

void millis_wrap() {
    // everything above ran with a start 10 min before 2^32 as well; explicit long run across the wrap
    Sim s(0xFFFFFFFFu - 30u * 60000, conf());
    TEST_ASSERT_TRUE(s.runUntil(State::Online, 20000));
    s.routerOff();
    TEST_ASSERT_TRUE(s.runUntil(State::Fallback, 200000));
    s.run(2u * 3600000);                 // crosses 2^32
    TEST_ASSERT_TRUE(s.now < 0xFFFFFFFFu - 30u * 60000);
    TEST_ASSERT_TRUE(s.apUp);
    s.routerOn();
    TEST_ASSERT_TRUE(s.runUntil(State::Online, 120000));
}

void limiter() {
    RepeatLimiter l(600000);
    uint32_t t = 0xFFFFFF00u;
    TEST_ASSERT_EQUAL(1, l.add(1, t));
    for (int i = 0; i < 50; i++) TEST_ASSERT_EQUAL(0, l.add(1, t + 1000 + i));
    TEST_ASSERT_EQUAL(1, l.add(2, t + 5));
    TEST_ASSERT_EQUAL(51, l.add(1, t + 600000));   // wraps through 2^32
    TEST_ASSERT_EQUAL(0, l.add(1, t + 600001));
}

// ---- property test -----------------------------------------------------------
static uint32_t prng = 12345;
static uint32_t R() { prng ^= prng << 13; prng ^= prng >> 17; prng ^= prng << 5; return prng; }

void property_random_events() {
    Config c = conf();
    Sim s(0xFFFFFFFFu - 3600000u, c, 99);
    s.checkTimer = true;
    uint32_t goodSince = s.now;
    const uint32_t BOUND = 10u * 60000;     // router stable -> Online within this
    uint32_t violations = 0, maxWait = 0;
    for (long step = 0; step < 1000000; step++) {
        uint32_t dt = 10 + R() % 490;
        s.now += dt;
        // random world changes
        uint32_t r = R() % 100000;
        if (r < 8) { if (s.routerUp) s.routerOff(); else s.routerOn(); }
        else if (r < 20 && s.m.state() == State::Online) {    // truthful spurious disconnect
            s.linked = false; s.hasIp = false;
            static const uint8_t rs[] = {2, 8, 200, 202, 15, 1, 4, 201};
            s.pend.clear();
            s.m.onDisconnected(s.now, rs[R() % 8]);
            goodSince = 0;
        }
        else if (r < 26 && s.m.state() == State::Online) { s.sched(0, 4); goodSince = 0; }
        else if (r < 40) s.setClients((int)(R() % 3 == 0));
        else if (r < 44) s.m.connectNow(s.now);
        else if (r < 47) s.m.setAp(s.now, R() & 1);
        else if (r < 50) { s.dhcpOk = !s.dhcpOk; }
        else if (r < 52) { s.credsOk = !s.credsOk; s.badCredReason = (R() & 1) ? R_AUTH_FAIL : R_HANDSHAKE; }
        s.tick();
        // never a stuck phase
        if (s.unreachableSteps) { violations++; s.unreachableSteps = 0; }
        bool good = s.routerUp && s.dhcpOk && s.credsOk;
        if (!good) goodSince = 0;
        else if (!goodSince) goodSince = s.now;
        if (good && s.m.state() != State::Online) {
            uint32_t w = s.now - goodSince;
            if (w > maxWait) maxWait = w;
            if (w > BOUND) { violations++; if (violations < 5) { uint32_t nw=0; bool h=s.m.nextWake(s.now,nw); printf("  apOn=%d clients=%d pend=%zu wake=%d/%u router=%d dhcp=%d creds=%d linked=%d ip=%d reason=%d\n", s.m.apOn(), s.clients, s.pend.size(), h, nw, s.routerUp, s.dhcpOk, s.credsOk, s.linked, s.hasIp, s.m.lastReason()); } printf("violation at %u: phase=%d state=%d wait=%u\n", (unsigned)step, (int)s.m.phase(), (int)s.m.state(), w); }
        }
    }
    printf("property: maxWait=%u ms restarts=%d connects=%d scans=%d blind=%d\n", maxWait, s.restarts, s.connects, s.scans, s.blindWhileAp);
    TEST_ASSERT_EQUAL(0, violations);
    TEST_ASSERT_TRUE(s.blindWhileAp <= s.scans / 4 + 1);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(unconfigured_start);
    RUN_TEST(good_connect);
    RUN_TEST(wrong_password_forever);
    RUN_TEST(wrong_password_handshake_restarts_bounded);
    RUN_TEST(router_off_for_3h_then_back);
    RUN_TEST(flapping_link_every_10s_for_1h);
    RUN_TEST(dhcp_failure);
    RUN_TEST(stale_connected_without_ip);
    RUN_TEST(disconnect_reasons);
    RUN_TEST(ap_client_present_in_fallback);
    RUN_TEST(trial_survives_missed_scan);
    RUN_TEST(scan_blind_still_reconnects);
    RUN_TEST(manual_ap_ends_with_wifi);
    RUN_TEST(driver_restart_with_ap_client);
    RUN_TEST(manual_ap);
    RUN_TEST(ap_mode_manual_never_automatic);
    RUN_TEST(trial_ok);
    RUN_TEST(trial_failed_returns_to_old_network);
    RUN_TEST(millis_wrap);
    RUN_TEST(limiter);
    RUN_TEST(outages_after_weeks);
    RUN_TEST(property_random_events);
    return UNITY_END();
}
