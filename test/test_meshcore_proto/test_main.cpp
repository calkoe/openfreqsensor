#include <unity.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#include "meshcore_proto.h"
#include "mesh_session.h"
#include "mesh_outbox.h"
using namespace mcp;

void setUp() {}
void tearDown() {}

// ------------------------------------------------------------ encoder ----
void enc_frames() {
    uint8_t b[MAX_FRAME];
    TEST_ASSERT_EQUAL(2, encDeviceQuery(b, sizeof b)); TEST_ASSERT_EQUAL_HEX8(0x16, b[0]); TEST_ASSERT_EQUAL(3, b[1]);
    TEST_ASSERT_EQUAL(8 + 3, encAppStart(b, sizeof b, "OFS")); TEST_ASSERT_EQUAL(1, b[0]); TEST_ASSERT_EQUAL(0, b[7]);
    TEST_ASSERT_EQUAL(1, encGetTime(b, sizeof b)); TEST_ASSERT_EQUAL(5, b[0]);
    TEST_ASSERT_EQUAL(2, encGetChannel(b, sizeof b, 4)); TEST_ASSERT_EQUAL_HEX8(0x1F, b[0]); TEST_ASSERT_EQUAL(4, b[1]);
    size_t n = encChannelText(b, sizeof b, 2, 0x04030201, "hi", 2);
    TEST_ASSERT_EQUAL(9, n);
    const uint8_t exp[] = {3, 0, 2, 1, 2, 3, 4, 'h', 'i'};
    TEST_ASSERT_EQUAL_MEMORY(exp, b, 9);
    const uint8_t pk[6] = {1, 2, 3, 4, 5, 6};
    n = encDirectText(b, sizeof b, 1, 0x0A0B0C0D, pk, "x", 1);
    TEST_ASSERT_EQUAL(14, n);
    const uint8_t exp2[] = {2, 0, 1, 0x0D, 0x0C, 0x0B, 0x0A, 1, 2, 3, 4, 5, 6, 'x'};
    TEST_ASSERT_EQUAL_MEMORY(exp2, b, 14);
}
void enc_bounds() {
    uint8_t b[MAX_FRAME]; char t[400]; memset(t, 'a', sizeof t);
    TEST_ASSERT_EQUAL(0, encChannelText(b, sizeof b, 0, 1, t, 161));
    TEST_ASSERT_EQUAL(167, encChannelText(b, sizeof b, 0, 1, t, 160));
    TEST_ASSERT_EQUAL(0, encChannelText(b, 100, 0, 1, t, 160));
    TEST_ASSERT_EQUAL(0, encChannelText(b, sizeof b, 0, 1, t, 0));
    const uint8_t pk[6] = {0};
    TEST_ASSERT_EQUAL(173, encDirectText(b, sizeof b, 0, 1, pk, t, 160));
    TEST_ASSERT_EQUAL(0, encDirectText(b, 172, 0, 1, pk, t, 160));
    t[3] = 0; TEST_ASSERT_EQUAL(0, encChannelText(b, sizeof b, 0, 1, t, 10));   // NUL inside
    TEST_ASSERT_EQUAL(0, encAppStart(b, 5, "x"));
    TEST_ASSERT_EQUAL(0, encDeviceQuery(b, 1));
    TEST_ASSERT_EQUAL(0, encDeviceQuery(nullptr, 9));
}

// ------------------------------------------------------------ decoder ----
static std::vector<uint8_t> selfInfo(const char* name) {
    std::vector<uint8_t> f(58, 0); f[0] = 5;
    for (const char* c = name; *c; c++) f.push_back(*c);
    return f;
}
static std::vector<uint8_t> sent(uint32_t ack, uint32_t to) {
    std::vector<uint8_t> f(10, 0); f[0] = 6; f[1] = 1;
    memcpy(&f[2], &ack, 4); memcpy(&f[6], &to, 4); return f;
}
static std::vector<uint8_t> confirmed(uint32_t ack) {
    std::vector<uint8_t> f(9, 0); f[0] = 0x82; memcpy(&f[1], &ack, 4); return f;
}
static std::vector<uint8_t> chanInfo(uint8_t idx) {
    std::vector<uint8_t> f(50, 0); f[0] = 18; f[1] = idx; strcpy((char*)&f[2], "Public"); return f;
}
static std::vector<uint8_t> timeFrame(uint32_t t) {
    std::vector<uint8_t> f(5, 0); f[0] = 9; memcpy(&f[1], &t, 4); return f;
}
static std::vector<uint8_t> devInfo() { std::vector<uint8_t> f(80, 0); f[0] = 13; f[1] = 9; return f; }
static std::vector<uint8_t> okF() { return {0}; }
static std::vector<uint8_t> errF(uint8_t c) { return {1, c}; }

void dec_valid() {
    Parsed p;
    auto f = selfInfo("Node1"); TEST_ASSERT_TRUE(decode(f.data(), f.size(), p));
    TEST_ASSERT_EQUAL(Kind::SelfInfo, p.kind); TEST_ASSERT_EQUAL_STRING("Node1", p.nodeName);
    f = sent(0xDEADBEEF, 4000); decode(f.data(), f.size(), p);
    TEST_ASSERT_EQUAL(Kind::Sent, p.kind); TEST_ASSERT_EQUAL_HEX32(0xDEADBEEF, p.ack); TEST_ASSERT_EQUAL(4000, p.timeoutMs);
    f = confirmed(77); decode(f.data(), f.size(), p); TEST_ASSERT_EQUAL(Kind::SendConfirmed, p.kind); TEST_ASSERT_EQUAL(77, p.ack);
    f = chanInfo(3); decode(f.data(), f.size(), p); TEST_ASSERT_EQUAL(Kind::ChannelInfo, p.kind); TEST_ASSERT_EQUAL_STRING("Public", p.chName);
    f = timeFrame(1700000000); decode(f.data(), f.size(), p); TEST_ASSERT_EQUAL(1700000000u, p.time);
    f = errF(2); decode(f.data(), f.size(), p); TEST_ASSERT_EQUAL(Kind::Err, p.kind); TEST_ASSERT_EQUAL(2, p.err);
    f = {0x83}; decode(f.data(), f.size(), p); TEST_ASSERT_EQUAL(Kind::Push, p.kind);
    f = {0x20, 1, 2}; decode(f.data(), f.size(), p); TEST_ASSERT_EQUAL(Kind::Other, p.kind);
}
void dec_truncated_and_fuzz() {
    std::vector<std::vector<uint8_t>> valid = {selfInfo("N"), sent(1, 2), confirmed(1), chanInfo(0), timeFrame(5), devInfo(), okF(), errF(2)};
    Parsed p;
    for (auto& v : valid) {
        TEST_ASSERT_TRUE(decode(v.data(), v.size(), p));
        size_t minLen = v[0] == 5 ? 58 : v[0] == 6 ? 10 : v[0] == 0x82 ? 9 : v[0] == 18 ? 50 : v[0] == 9 ? 5 : v[0] == 13 ? 2 : 1;
        for (size_t n = 0; n < v.size(); n++) {
            bool r = decode(v.data(), n, p);   // must not crash
            TEST_ASSERT_EQUAL(n >= minLen, r);
        }
    }
    TEST_ASSERT_FALSE(decode(nullptr, 5, p));
    uint8_t big[MAX_FRAME + 50]; memset(big, 0, sizeof big);
    TEST_ASSERT_FALSE(decode(big, MAX_FRAME + 1, p));
    srand(12345);
    for (int i = 0; i < 300000; i++) {
        uint8_t b[MAX_FRAME]; size_t n = rand() % (MAX_FRAME + 1);
        for (size_t k = 0; k < n; k++) b[k] = rand();
        if (n && (rand() & 1)) { static const uint8_t codes[] = {0, 1, 5, 6, 9, 13, 18, 0x82, 0x83}; b[0] = codes[rand() % 9]; }
        bool r = decode(b, n, p);
        TEST_ASSERT_TRUE(r || p.kind == Kind::Invalid);
        TEST_ASSERT_TRUE(strlen(p.nodeName) <= 32 && strlen(p.chName) <= 32);
    }
}

// --------------------------------------------------------------- text ----
static ofs::AlarmTransition tr(ofs::Transition k, ofs::AlarmType ty, ofs::Severity s, float hz, float rocof) {
    ofs::AlarmTransition t; t.kind = k; t.event.id = 1; t.event.type = ty; t.event.sev = s;
    t.event.startUp = 100; t.event.endUp = 292; t.event.peakHz = hz; t.event.peakRocof = rocof; return t;
}
static bool ascii(const char* s) { for (; *s; s++) if ((uint8_t)*s >= 0x80 || (uint8_t)*s < 0x20) return false; return true; }

void text_alarm() {
    char o[200]; TextCtx c; c.name = "Keller"; c.secOfDay = 14 * 3600 + 5 * 60 + 7;
    auto t = tr(ofs::Transition::Raised, ofs::AlarmType::Deviation, ofs::Severity::Level1, 49.187f, -0.61f);
    buildAlarmText(o, sizeof o, t, c);
    TEST_ASSERT_EQUAL_STRING("GRID ALARM level 1: 49.187 Hz (-0.813), RoCoF -0.61 Hz/s, 14:05:07 [Keller]", o);
    t.kind = ofs::Transition::Escalated; t.event.sev = ofs::Severity::Level2; t.event.peakHz = 47.5f;
    buildAlarmText(o, sizeof o, t, c); TEST_ASSERT_NOT_NULL(strstr(o, "level 2 (escalated)"));
    t = tr(ofs::Transition::Raised, ofs::AlarmType::Signal, ofs::Severity::Level2, 0, 0);
    buildAlarmText(o, sizeof o, t, c); TEST_ASSERT_EQUAL_STRING("MAINS FAILURE: no mains signal, 14:05:07 [Keller]", o);
    t = tr(ofs::Transition::Cleared, ofs::AlarmType::Deviation, ofs::Severity::Level1, 49.187f, -0.6f);
    buildAlarmText(o, sizeof o, t, c); TEST_ASSERT_EQUAL_STRING("ALL CLEAR: grid back to normal after 3 min 12 s, peak 49.187 Hz (-0.813) [Keller]", o);
    t.event.type = ofs::AlarmType::Signal; t.event.peakHz = 0;
    buildAlarmText(o, sizeof o, t, c); TEST_ASSERT_NOT_NULL(strstr(o, "mains signal back after 3 min"));
    buildTestText(o, sizeof o, c); TEST_ASSERT_EQUAL_STRING("TEST: test message from the grid frequency sensor, 14:05:07 [Keller]", o);
    c.secOfDay = -1; buildTestText(o, sizeof o, c); TEST_ASSERT_NULL(strstr(o, ":0"));
}
void text_limits_and_ascii() {
    char o[200]; TextCtx c;
    std::string name; for (int i = 0; i < 20; i++) name += "Köhler\xE2\x82\xAC";   // umlaut + euro sign
    c.name = name.c_str(); c.secOfDay = 86399;
    for (auto sev : {ofs::Severity::Alert, ofs::Severity::Level1, ofs::Severity::Level2})
        for (auto k : {ofs::Transition::Raised, ofs::Transition::Escalated, ofs::Transition::Cleared}) {
            auto t = tr(k, ofs::AlarmType::Rocof, sev, 47.123f, -12.34f);
            t.event.endUp = 100 + 400000;
            size_t n = buildAlarmText(o, sizeof o, t, c);
            TEST_ASSERT_EQUAL(strlen(o), n); TEST_ASSERT_TRUE(n <= MAX_MSG); TEST_ASSERT_TRUE(ascii(o));
            TEST_ASSERT_TRUE(strstr(o, "grid") != nullptr || strstr(o, "GRID") != nullptr || strstr(o, "mains") != nullptr);
        }
    // hostile values
    auto t = tr(ofs::Transition::Raised, ofs::AlarmType::Deviation, ofs::Severity::Level1, NAN, INFINITY);
    TEST_ASSERT_TRUE(buildAlarmText(o, sizeof o, t, c) <= MAX_MSG);
    TEST_ASSERT_TRUE(ascii(o));
    // tiny buffer
    char s[10]; TEST_ASSERT_TRUE(buildAlarmText(s, sizeof s, t, c) <= 9); TEST_ASSERT_EQUAL(0, buildAlarmText(s, 0, t, c));
    // name is shortened, the message body survives
    auto t2 = tr(ofs::Transition::Raised, ofs::AlarmType::Deviation, ofs::Severity::Level1, 49.187f, -0.61f);
    buildAlarmText(o, sizeof o, t2, c); TEST_ASSERT_NOT_NULL(strstr(o, "14:05:07") ? o : strstr(o, "23:59:59"));
}
void utf8_safe() {
    const char* s = "ab\xC3\xA4" "cd";   // a b ae c d  (ä = 2 bytes)
    TEST_ASSERT_EQUAL(2, utf8Fit(s, 6, 3));   // would cut the umlaut
    TEST_ASSERT_EQUAL(4, utf8Fit(s, 6, 4));
    TEST_ASSERT_EQUAL(6, utf8Fit(s, 6, 100));
    const char* e = "x\xE2\x82\xAC";       // euro, 3 bytes
    for (size_t m = 0; m < 5; m++) { size_t n = utf8Fit(e, 4, m); TEST_ASSERT_TRUE(n == 0 || n == 1 || n == 4); }
    TEST_ASSERT_EQUAL(1, utf8Fit("x\xE2\x82", 3, 10));   // truncated sequence at the end is dropped
    char o[32]; toAscii(o, sizeof o, "M\xC3\xBC" "ller \xC3\x9F \xF0\x9F\x98\x80!");
    TEST_ASSERT_EQUAL_STRING("Mueller ss ?!", o);
    // random fuzz: never splits a sequence
    srand(7);
    for (int i = 0; i < 20000; i++) {
        char b[24]; size_t n = rand() % 23; for (size_t k = 0; k < n; k++) b[k] = rand() % 3 ? (char)(0x80 | rand() % 64) : (char)(0xC0 | rand() % 64);
        size_t m = rand() % 26; size_t r = utf8Fit(b, n, m); TEST_ASSERT_TRUE(r <= n && r <= (m < n ? m : n));
    }
}

// ----------------------------------------------------- simulated node ----
static std::vector<uint8_t> contactFrame(const std::string& name, uint8_t type, uint8_t id) {
    std::vector<uint8_t> f(148, 0); f[0] = 3; memset(&f[1], id, 32); f[33] = type; memcpy(&f[100], name.data(), name.size()); return f;
}
struct Node {
    // behaviours
    bool connectOk = true, secureOk = true, discoverOk = true;
    bool silent = false;               // never answers any write
    int silentFrom = 0;                // answer only the first N writes, then silence
    bool useSilentFrom = false;
    bool noChannel = false, noContact = false;
    std::vector<std::string> channels;             // names by index, empty: default behaviour
    struct C { std::string name; uint8_t type, id; };
    std::vector<C> contacts;
    std::vector<uint8_t> lastPub; int lastChannel = -1;
    int dropSendReplies = 0;           // contact: number of direct sends without Sent reply
    int dropAcks = 0;                  // contact: number of direct sends whose ack never comes
    bool lateAckFromFirst = false;
    bool noise = false;                // unsolicited pushes before every reply
    int disconnectAtWrite = -1;        // link lost when this write arrives
    uint32_t nodeTime = 1700000123;
    // observation
    std::vector<std::vector<uint8_t>> inbox;   // messages waiting in the node
    int syncs = 0;
    int writes = 0; int directSends = 0; int channelSends = 0;
    std::vector<uint32_t> directTs; std::vector<uint8_t> directAttempts; std::string lastText;
    std::vector<std::vector<uint8_t>> out;   // pending notifications for the session
    bool lost = false;

    void push(std::vector<uint8_t> f) { out.push_back(std::move(f)); }
    void noisePush() {
        if (!noise) return;
        push({0x83}); push({0x80, 1, 2, 3}); std::vector<uint8_t> raw(40, 0x55); raw[0] = 0x88; push(raw);
        push({0x7F, 1}); push({});   // odd response code and an empty notification
    }
    void write(const uint8_t* d, size_t n) {
        int idx = writes++;
        if (idx == disconnectAtWrite) { lost = true; return; }
        if (silent || (useSilentFrom && idx >= silentFrom)) return;
        noisePush();
        switch (d[0]) {
            case 0x16: push(devInfo()); break;
            case 0x01: push(selfInfo("TestNode")); break;
            case 0x0A:
                syncs++;
                if (inbox.empty()) push({10}); else { push(inbox.front()); inbox.erase(inbox.begin()); }
                break;
            case 0x05: push(timeFrame(nodeTime)); break;
            case 0x04:
                push({2, (uint8_t)contacts.size(), 0, 0, 0});
                for (auto& c : contacts) push(contactFrame(c.name, c.type, c.id));
                push({4, 0, 0, 0, 0});
                break;
            case 0x1F:
                if (!channels.empty()) {
                    if (d[1] >= channels.size()) { push(errF(2)); break; }
                    auto f = chanInfo(d[1]); memset(&f[2], 0, 32); memcpy(&f[2], channels[d[1]].data(), channels[d[1]].size()); push(f);
                } else if (noChannel) push(errF(2)); else push(chanInfo(d[1])); break;
            case 0x03: {
                channelSends++; lastChannel = d[2]; lastText.assign((const char*)d + 7, n - 7);
                if (noChannel) push(errF(2)); else push(okF()); break;
            }
            case 0x02: {
                int k = directSends++; lastPub.assign(d + 7, d + 13);
                uint32_t ts; memcpy(&ts, d + 3, 4); directTs.push_back(ts); directAttempts.push_back(d[2]);
                lastText.assign((const char*)d + 13, n - 13);
                if (noContact) { push(errF(2)); break; }
                uint32_t ack = 0x1000 + k;
                if (k >= dropSendReplies) push(sent(ack, 2000));
                if (lateAckFromFirst) { if (k == 1) push(confirmed(0x1000)); break; }
                if (k >= dropAcks) push(confirmed(ack));
                break;
            }
            default: push(errF(1)); break;
        }
    }
};

struct RunResult { bool ok; Failure f; uint32_t elapsed; Session::State st; };
static RunResult run(Session& s, Node& n, const SessionCfg& cfg, uint32_t step = 100, uint32_t limit = 120000) {
    uint32_t now = 1000, t0 = now;
    s.start(cfg, now);
    uint8_t fr[MAX_FRAME]; size_t len;
    while (!s.finished() && now - t0 < limit) {
        Session::Act a = s.poll(now, fr, len);
        switch (a) {
            case Session::Act::Connect: if (n.connectOk) s.onConnected(true); else { /* connect blocks until timeout */ } break;
            case Session::Act::Secure: if (n.secureOk) s.onSecured(true); else s.onSecured(false); break;
            case Session::Act::Discover: s.onDiscovered(n.discoverOk); break;
            case Session::Act::Write: n.write(fr, len); break;
            case Session::Act::None: break;
        }
        if (n.lost) { s.onLinkLost(); n.lost = false; }
        for (auto& f : n.out) s.onFrame(f.data(), f.size(), now);
        n.out.clear();
        now += step;
    }
    return {s.ok(), s.failure(), now - t0, s.state()};
}
static SessionCfg chanCfg() { SessionCfg c; c.target = Target::Channel; c.channel = 1; strcpy(c.text, "GRID ALARM test"); return c; }
static SessionCfg contactCfg() {
    SessionCfg c; c.target = Target::Contact; for (int i = 0; i < 6; i++) c.pub[i] = 0xA0 + i; strcpy(c.text, "GRID ALARM contact");
    return c;
}

struct Listener {
    Node n; Session s; uint32_t now = 1000; std::vector<Parsed> got; std::vector<Failure> results;
    explicit Listener(SessionCfg c) { c.listen = true; s.start(c, now); }
    void go(uint32_t ms, uint32_t step = 50) {
        uint8_t fr[MAX_FRAME]; size_t len;
        for (uint32_t end = now + ms; now < end && !s.finished(); now += step) {
            switch (s.poll(now, fr, len)) {
                case Session::Act::Connect: s.onConnected(true); break;
                case Session::Act::Secure: s.onSecured(true); break;
                case Session::Act::Discover: s.onDiscovered(true); break;
                case Session::Act::Write: n.write(fr, len); break;
                default: break;
            }
            if (n.lost) { s.onLinkLost(); n.lost = false; }
            auto o = n.out; n.out.clear();
            for (auto& f : o) { s.onFrame(f.data(), f.size(), now); Parsed p; if (s.takeMessage(p)) got.push_back(p); }
            Failure r; if (s.takeResult(r)) results.push_back(r);
        }
    }
};
void sess_names() {
    TEST_ASSERT_EQUAL(2, nameMatch("Max", "Max")); TEST_ASSERT_EQUAL(1, nameMatch("Max", " max ")); TEST_ASSERT_EQUAL(0, nameMatch("Max", "Maxi"));
    TEST_ASSERT_EQUAL(0, nameMatch("", "Max")); TEST_ASSERT_EQUAL(1, nameMatch("J\xC3\xB6rg", "j\xC3\xB6rg"));
    for (int listen = 0; listen < 2; listen++) {
        { Node n; Session s; auto c = contactCfg(); strcpy(c.contactName, "Max");
          n.noise = true;
          for (int i = 0; i < 200; i++) n.contacts.push_back({"Person " + std::to_string(i), 1, 9});
          n.contacts.push_back({"max", 1, 0x11}); n.contacts.push_back({"Max", 2, 0x22}); n.contacts.push_back({"Max", 1, 0x33});
          if (listen) { Listener l(c); l.n = n; l.go(5000); TEST_ASSERT_TRUE(l.s.listening()); TEST_ASSERT_TRUE(l.s.resolved()); TEST_ASSERT_EQUAL_HEX8(0x33, l.s.pub()[5]); }
          else { auto r = run(s, n, c); TEST_ASSERT_TRUE(r.ok); TEST_ASSERT_EQUAL_HEX8(0x33, n.lastPub.at(0)); }   // exact name, person
        }
        { Node n; auto c = contactCfg(); strcpy(c.contactName, "Eva"); n.contacts = {{"Max", 1, 1}, {"Eva", 2, 2}};
          if (listen) { Listener l(c); l.n = n; l.go(5000); TEST_ASSERT_EQUAL(Failure::NoContact, l.s.failure()); }
          else { Session s; auto r = run(s, n, c); TEST_ASSERT_EQUAL(Failure::NoContact, r.f); TEST_ASSERT_EQUAL(0, n.directSends); } }
        { Node n; auto c = chanCfg(); strcpy(c.channelName, "Netz"); n.channels = {"Public", "", "netz"};
          if (listen) { Listener l(c); l.n = n; l.go(5000); TEST_ASSERT_TRUE(l.s.listening()); TEST_ASSERT_EQUAL(2, l.s.channel()); }
          else { Session s; auto r = run(s, n, c); TEST_ASSERT_TRUE(r.ok); TEST_ASSERT_EQUAL(2, n.lastChannel); } }
        { Node n; auto c = chanCfg(); strcpy(c.channelName, "Weg"); n.channels = {"Public", "Netz"};
          Session s; auto r = run(s, n, c); TEST_ASSERT_EQUAL(Failure::NoChannel, r.f); TEST_ASSERT_EQUAL(0, n.channelSends); }
    }
    Parsed p; auto f = contactFrame("Max", 1, 7);
    TEST_ASSERT_TRUE(decode(f.data(), f.size(), p)); TEST_ASSERT_EQUAL(Kind::Contact, p.kind); TEST_ASSERT_FALSE(decode(f.data(), 131, p));
}
void sess_channel_ok() {
    Node n; Session s; auto r = run(s, n, chanCfg());
    TEST_ASSERT_TRUE(r.ok); TEST_ASSERT_EQUAL(1, n.channelSends); TEST_ASSERT_EQUAL_STRING("GRID ALARM test", n.lastText.c_str());
    TEST_ASSERT_EQUAL(5, n.writes);   // query, app start, time, channel, text
    TEST_ASSERT_EQUAL(n.nodeTime, s.timestamp());
}
void sess_known_epoch_skips_time() {
    Node n; Session s; auto c = chanCfg(); c.epoch = 1800000000;
    auto r = run(s, n, c); TEST_ASSERT_TRUE(r.ok); TEST_ASSERT_EQUAL(4, n.writes); TEST_ASSERT_EQUAL(1800000000u, s.timestamp());
}
void sess_contact_ok() {
    Node n; Session s; auto r = run(s, n, contactCfg());
    TEST_ASSERT_TRUE(r.ok); TEST_ASSERT_EQUAL(1, n.directSends); TEST_ASSERT_EQUAL(0, n.directAttempts[0]);
}
void sess_contact_retry_same_ts() {
    Node n; n.dropAcks = 1;    // first send is acknowledged by the node but the ack never arrives
    n.dropAcks = 0; n.lateAckFromFirst = false;
    Node m; m.dropAcks = 1;
    // k>=dropAcks gives an ack, so the 2nd send is confirmed
    Session s; auto r = run(s, m, contactCfg());
    TEST_ASSERT_TRUE(r.ok); TEST_ASSERT_EQUAL(2, m.directSends);
    TEST_ASSERT_EQUAL(m.directTs[0], m.directTs[1]); TEST_ASSERT_EQUAL(0, m.directAttempts[0]); TEST_ASSERT_EQUAL(1, m.directAttempts[1]);
}
void sess_contact_no_sent_reply_retries() {
    Node n; n.dropSendReplies = 1; Session s; auto r = run(s, n, contactCfg());
    // no Sent reply: waitFor(replyMs) expires -> failure Timeout (the node did not take the message)
    TEST_ASSERT_FALSE(r.ok); TEST_ASSERT_EQUAL(Failure::Timeout, r.f);
}
void sess_contact_noack() {
    Node n; n.dropAcks = 99; Session s; auto r = run(s, n, contactCfg());
    TEST_ASSERT_FALSE(r.ok); TEST_ASSERT_EQUAL(Failure::NoAck, r.f); TEST_ASSERT_EQUAL(3, n.directSends);
    TEST_ASSERT_EQUAL(n.directTs[0], n.directTs[2]); TEST_ASSERT_EQUAL(2, n.directAttempts[2]);
    TEST_ASSERT_TRUE(r.elapsed <= 45000 + 200);
}
void sess_late_ack_of_first_attempt() {
    Node n; n.lateAckFromFirst = true; Session s; auto r = run(s, n, contactCfg());
    TEST_ASSERT_TRUE(r.ok); TEST_ASSERT_EQUAL(2, n.directSends);
}
void sess_errors() {
    { Node n; n.noChannel = true; Session s; auto r = run(s, n, chanCfg()); TEST_ASSERT_EQUAL(Failure::NoChannel, r.f); }
    { Node n; n.noContact = true; Session s; auto r = run(s, n, contactCfg()); TEST_ASSERT_EQUAL(Failure::NoContact, r.f); TEST_ASSERT_EQUAL(1, n.directSends); }
    { Node n; n.connectOk = false; Session s; auto r = run(s, n, chanCfg()); TEST_ASSERT_EQUAL(Failure::Connect, r.f); }
    { Node n; n.secureOk = false; Session s; auto r = run(s, n, chanCfg()); TEST_ASSERT_EQUAL(Failure::Pair, r.f); TEST_ASSERT_EQUAL(0, n.writes); }
    { Node n; n.discoverOk = false; Session s; auto r = run(s, n, chanCfg()); TEST_ASSERT_EQUAL(Failure::Discover, r.f); }
}
void sess_silence_at_each_step() {
    for (int from = 0; from < 5; from++) {
        Node n; n.useSilentFrom = true; n.silentFrom = from; Session s; auto r = run(s, n, chanCfg());
        TEST_ASSERT_FALSE(r.ok); TEST_ASSERT_EQUAL_MESSAGE(Failure::Timeout, r.f, "silence");
        TEST_ASSERT_TRUE(r.elapsed <= 12000);
    }
    Node n; n.silent = true; Session s; auto r = run(s, n, contactCfg()); TEST_ASSERT_EQUAL(Failure::Timeout, r.f);
}
void sess_disconnect_at_each_step() {
    for (int at = 0; at < 6; at++) {
        for (int mode = 0; mode < 2; mode++) {
            Node n; n.disconnectAtWrite = at; Session s; auto r = run(s, n, mode ? contactCfg() : chanCfg());
            if (at < (mode ? 4 : 5)) { TEST_ASSERT_FALSE(r.ok); TEST_ASSERT_EQUAL(Failure::Disconnected, r.f); }
        }
    }
    // after the end nothing changes
    Node n; Session s; run(s, n, chanCfg()); s.onLinkLost(); TEST_ASSERT_TRUE(s.ok());
}
void sess_noise_pushes() {
    for (int mode = 0; mode < 2; mode++) {
        Node n; n.noise = true; Session s; auto r = run(s, n, mode ? contactCfg() : chanCfg());
        TEST_ASSERT_TRUE_MESSAGE(r.ok, "noise");
    }
}
void sess_garbage_flood_fails_cleanly() {
    Session s; auto c = chanCfg(); s.start(c, 0);
    uint8_t fr[MAX_FRAME]; size_t len; s.poll(0, fr, len); s.onConnected(true); s.poll(1, fr, len); s.onSecured(true);
    s.poll(2, fr, len); s.onDiscovered(true); s.poll(3, fr, len);
    uint8_t g[4] = {0x20, 1, 2, 3};
    for (int i = 0; i < 100; i++) s.onFrame(g, 4, 10);
    TEST_ASSERT_TRUE(s.finished()); TEST_ASSERT_EQUAL(Failure::Protocol, s.failure());
}
void sess_events_out_of_order_ignored() {
    Session s; s.onConnected(true); s.onFrame((const uint8_t*)"\x00", 1, 0); s.onLinkLost();
    TEST_ASSERT_FALSE(s.ok());
    uint8_t fr[MAX_FRAME]; size_t len; TEST_ASSERT_EQUAL(Session::Act::None, s.poll(5, fr, len));
}
void sess_deadline() {
    Node n; Session s; auto c = contactCfg(); c.totalMs = 1500; n.dropAcks = 99;
    auto r = run(s, n, c); TEST_ASSERT_FALSE(r.ok); TEST_ASSERT_TRUE(r.f == Failure::Deadline || r.f == Failure::NoAck);
    TEST_ASSERT_TRUE(r.elapsed < 2500);
}
void sess_wraparound() {
    Session s; auto c = chanCfg(); s.start(c, 0xFFFFFF00u);
    uint8_t fr[MAX_FRAME]; size_t len;
    TEST_ASSERT_EQUAL(Session::Act::Connect, s.poll(0xFFFFFF10u, fr, len));
    TEST_ASSERT_EQUAL(Session::Act::None, s.poll(0xFFFFFF20u, fr, len)); TEST_ASSERT_FALSE(s.finished());
    s.poll(0x00005000u, fr, len); TEST_ASSERT_TRUE(s.finished());
}

// ---------------------------------------------------------- listening ----
static std::vector<uint8_t> chanMsg(uint8_t idx, const char* t, bool v3 = true) {
    std::vector<uint8_t> f = v3 ? std::vector<uint8_t>{17, 20, 0, 0} : std::vector<uint8_t>{8};
    f.insert(f.end(), {idx, 1, 0, 4, 3, 2, 1}); f.insert(f.end(), t, t + strlen(t)); return f;
}
static std::vector<uint8_t> contactMsg(const char* t, bool v3 = true) {
    std::vector<uint8_t> f = v3 ? std::vector<uint8_t>{16, 20, 0, 0} : std::vector<uint8_t>{7};
    f.insert(f.end(), {0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xFF, 0, 4, 3, 2, 1}); f.insert(f.end(), t, t + strlen(t)); return f;
}

void msg_decode() {
    for (int v3 = 0; v3 < 2; v3++) {
        Parsed p; auto c = chanMsg(5, "Max: get frequency", v3);
        TEST_ASSERT_TRUE(decode(c.data(), c.size(), p)); TEST_ASSERT_EQUAL(Kind::ChannelMsg, p.kind);
        TEST_ASSERT_EQUAL(5, p.chIdx); TEST_ASSERT_EQUAL_HEX32(0x01020304, p.time); TEST_ASSERT_EQUAL_STRING("Max: get frequency", p.text);
        auto d = contactMsg("get frequency", v3);
        TEST_ASSERT_TRUE(decode(d.data(), d.size(), p)); TEST_ASSERT_EQUAL(Kind::ContactMsg, p.kind);
        TEST_ASSERT_EQUAL_HEX8(0xA5, p.from[5]); TEST_ASSERT_EQUAL_HEX32(0x01020304, p.time); TEST_ASSERT_EQUAL_STRING("get frequency", p.text);
        for (size_t n = 1; n < c.size(); n++) decode(c.data(), n, p);     // truncated: must not read beyond
        TEST_ASSERT_FALSE(decode(c.data(), v3 ? 10 : 7, p)); TEST_ASSERT_FALSE(decode(d.data(), v3 ? 15 : 12, p));
        std::vector<uint8_t> big = chanMsg(1, std::string(160, 'x').c_str(), v3);
        TEST_ASSERT_TRUE(decode(big.data(), big.size(), p)); TEST_ASSERT_EQUAL(47, strlen(p.text));
    }
}
void freq_query_match() {
    TEST_ASSERT_TRUE((parseQuery("get frequency", false) == Query::Frequency)); TEST_ASSERT_TRUE((parseQuery("  Get  FREQUENCY ? ", false) == Query::Frequency));
    TEST_ASSERT_TRUE((parseQuery("Max: get frequency", true) == Query::Frequency)); TEST_ASSERT_TRUE((parseQuery("A: B: Get frequency", true) == Query::Frequency));
    TEST_ASSERT_FALSE((parseQuery("get frequency", true) == Query::Frequency));       // no sender
    TEST_ASSERT_FALSE((parseQuery("Max: get frequency now", true) == Query::Frequency)); TEST_ASSERT_FALSE((parseQuery("get freq", false) == Query::Frequency));
    TEST_ASSERT_FALSE((parseQuery("", false) == Query::Frequency)); TEST_ASSERT_FALSE((parseQuery("getfrequency", false) == Query::Frequency)); TEST_ASSERT_FALSE((parseQuery("x: ", true) == Query::Frequency));
}
void freq_text() {
    FreqReport r; r.valid = true; r.hz = 50.0123f; r.m15 = {true, 49.985f, 50.021f}; r.h1 = {true, 49.97f, 50.034f}; r.h24 = {true, 49.921f, 50.061f}; r.dataS = 90000;
    char b[MAX_MSG + 1]; TextCtx c; c.name = "FreqSensor-AAC4";
    TEST_ASSERT_TRUE(buildFreqText(b, sizeof b, r, c) <= MAX_MSG);
    TEST_ASSERT_EQUAL_STRING("50.012 Hz. Min/Max 15min 49.985/50.021, 1h 49.970/50.034, 24h 49.921/50.061 [FreqSensor-AAC4]", b);
    TEST_ASSERT_FALSE((parseQuery(b, false) == Query::Frequency)); TEST_ASSERT_FALSE((parseQuery((std::string("N: ") + b).c_str(), true) == Query::Frequency));   // no loop between sensors
    r.dataS = 7300; buildFreqText(b, sizeof b, r, c); TEST_ASSERT_TRUE(strstr(b, "(since 2 h)"));
    FreqReport e; buildFreqText(b, sizeof b, e, c);
    TEST_ASSERT_EQUAL_STRING("No mains signal. Min/Max 15min -, 1h -, 24h - (since 0 min) [FreqSensor-AAC4]", b);
}
void other_queries() {
    TEST_ASSERT_EQUAL(Query::Rocof, parseQuery("Get RoCoF?", false)); TEST_ASSERT_EQUAL(Query::Alarm, parseQuery("Max: get alarms", true));
    TEST_ASSERT_EQUAL(Query::Limits, parseQuery("get limits", false)); TEST_ASSERT_EQUAL(Query::Status, parseQuery("M: get status", true));
    TEST_ASSERT_EQUAL(Query::Help, parseQuery("get help", false)); TEST_ASSERT_EQUAL(Query::None, parseQuery("get", false));
    TEST_ASSERT_EQUAL(Query::None, parseQuery("get statusx", false)); TEST_ASSERT_EQUAL(Query::None, parseQuery(nullptr, false));
    char b[MAX_MSG + 1]; TextCtx c; c.name = "S1";
    auto check = [&](const char* want) {
        TEST_ASSERT_EQUAL_STRING(want, b);
        TEST_ASSERT_EQUAL(Query::None, parseQuery(b, false)); TEST_ASSERT_EQUAL(Query::None, parseQuery((std::string("N: ") + b).c_str(), true));
    };
    RocofReport r; r.valid = true; r.rocof = -0.0124f; r.hz = 49.99f; r.limit = 0.5f;
    buildRocofText(b, sizeof b, r, c); check("RoCoF -0.012 Hz/s at 49.990 Hz. Alarm from 0.50 Hz/s [S1]");
    r.valid = false; buildRocofText(b, sizeof b, r, c); check("No mains signal. Alarm from 0.50 Hz/s [S1]");
    AlarmReport a; a.nowUp = 7320;
    buildAlarmReport(b, sizeof b, a, c); check("No alarm since the start 2 h 2 min ago [S1]");
    a.any = true; a.event.type = ofs::AlarmType::Deviation; a.event.sev = ofs::Severity::Level1; a.event.startUp = 120; a.event.endUp = 165; a.event.peakHz = 49.187f;
    buildAlarmReport(b, sizeof b, a, c); check("No active alarm. Last: deviation, level 1, peak 49.187 Hz (-0.813), lasted 45 s, 2 h 0 min ago [S1]");
    a.event.active = true; a.event.type = ofs::AlarmType::Rocof; a.event.sev = ofs::Severity::Alert; a.event.peakRocof = 0.8f; a.event.startUp = 7300;
    buildAlarmReport(b, sizeof b, a, c); check("Alarm active: RoCoF, warning, peak +0.80 Hz/s, for 20 s [S1]");
    a.event.type = ofs::AlarmType::Signal; buildAlarmReport(b, sizeof b, a, c); check("Alarm active: mains failure, for 20 s [S1]");
    buildLimitsText(b, sizeof b, ofs::Limits(), c); check("Limits: warning 0.200, level 1 0.800, level 2 2.500 Hz, RoCoF 0.50 Hz/s [S1]");
    StatusReport st; st.signal = st.wifi = true; st.wifiRssi = -61; st.upS = 90061; st.heapFree = 20480; st.version = "2.0.0";
    buildStatusText(b, sizeof b, st, c); check("Measurement OK, uptime 25 h 1 min, WiFi -61 dBm, MQTT off, 20 KB free, v2.0.0 [S1]");
    buildHelpText(b, sizeof b, c); check("Commands: get + frequency, rocof, alarm, limits, status, help [S1]");
}
void listen_fetches_and_answers() {
    for (int mode = 0; mode < 2; mode++) {
        Listener l(mode ? contactCfg() : chanCfg());
        l.n.noise = false;
        l.n.inbox = {chanMsg(1, "Max: hallo"), contactMsg("get frequency"), {27, 0, 0}, chanMsg(1, "Max: get frequency")};
        l.go(3000);
        TEST_ASSERT_TRUE(l.s.ready()); TEST_ASSERT_TRUE(l.s.drained()); TEST_ASSERT_EQUAL(3, l.got.size()); TEST_ASSERT_EQUAL(5, l.n.syncs);
        TEST_ASSERT_TRUE(l.s.sendText("50.000 Hz", 0, l.now)); TEST_ASSERT_FALSE(l.s.sendText("x", 0, l.now));
        l.go(1000);
        TEST_ASSERT_EQUAL(1, l.results.size()); TEST_ASSERT_EQUAL(Failure::None, l.results[0]); TEST_ASSERT_EQUAL_STRING("50.000 Hz", l.n.lastText.c_str());
        // a new message announces itself
        l.n.inbox.push_back(contactMsg("get frequency")); l.n.push({0x83}); l.go(500);
        TEST_ASSERT_EQUAL(4, l.got.size());
        // days without a message: still connected, polls once a minute
        int before = l.n.syncs; l.go(3600000, 500); TEST_ASSERT_TRUE(l.s.ready() || l.s.listening());
        TEST_ASSERT_INT_WITHIN(2, 60, l.n.syncs - before);
    }
}
void listen_message_during_send() {
    Listener l(contactCfg()); l.go(2000); l.n.dropAcks = 1;
    l.s.sendText("a", 0, l.now); l.go(300);
    l.n.inbox.push_back(contactMsg("get frequency")); l.n.push({0x83}); l.go(5000);
    TEST_ASSERT_EQUAL(1, l.results.size()); TEST_ASSERT_EQUAL(Failure::None, l.results[0]); TEST_ASSERT_EQUAL(1, l.got.size());
}
void listen_failures() {
    { Listener l(contactCfg()); l.go(2000); l.n.dropAcks = 99; l.s.sendText("a", 0, l.now); l.go(60000);   // not delivered, link stays
      TEST_ASSERT_EQUAL(1, l.results.size()); TEST_ASSERT_EQUAL(Failure::NoAck, l.results[0]); TEST_ASSERT_FALSE(l.s.finished()); }
    { Listener l(contactCfg()); l.go(2000); l.n.noContact = true; l.s.sendText("a", 0, l.now); l.go(1000);
      TEST_ASSERT_EQUAL(Failure::NoContact, l.results.at(0)); TEST_ASSERT_FALSE(l.s.finished()); }
    { Listener l(chanCfg()); l.go(2000); l.n.silent = true; l.go(70000);                                  // dead link is noticed
      TEST_ASSERT_TRUE(l.s.finished()); TEST_ASSERT_EQUAL(Failure::Timeout, l.s.failure()); }
    { Listener l(chanCfg()); l.go(2000); l.s.onLinkLost(); TEST_ASSERT_EQUAL(Failure::Disconnected, l.s.failure()); }
}
void listen_timestamps_increase() {
    Listener l(contactCfg()); l.go(2000);
    for (int i = 0; i < 3; i++) { TEST_ASSERT_TRUE(l.s.sendText("a", 1800000000, l.now)); l.go(300); }
    TEST_ASSERT_EQUAL(3, l.n.directTs.size()); TEST_ASSERT_TRUE(l.n.directTs[0] < l.n.directTs[1] && l.n.directTs[1] < l.n.directTs[2]);
}

// ------------------------------------------------------------- outbox ----
static ofs::AlarmTransition ev(uint32_t id, ofs::Transition k, ofs::Severity s) {
    auto t = tr(k, ofs::AlarmType::Deviation, s, 49.0f, -0.5f); t.event.id = id; return t;
}
void box_severity_filter_and_clear() {
    Outbox o; o.configure({2, 300, true}); Job j;
    o.onTransition(ev(1, ofs::Transition::Raised, ofs::Severity::Alert), 0);
    TEST_ASSERT_FALSE(o.next(0, j)); TEST_ASSERT_EQUAL(0, o.queued());
    o.onTransition(ev(1, ofs::Transition::Cleared, ofs::Severity::Alert), 5);   // never announced
    TEST_ASSERT_FALSE(o.next(5, j));
    o.onTransition(ev(2, ofs::Transition::Raised, ofs::Severity::Level1), 10);
    TEST_ASSERT_TRUE(o.next(10, j)); TEST_ASSERT_EQUAL(ofs::Transition::Raised, j.t.kind);
    TEST_ASSERT_EQUAL(Outbox::Result::Sent, o.complete(true, true, 11));
    o.onTransition(ev(2, ofs::Transition::Cleared, ofs::Severity::Level1), 12);
    TEST_ASSERT_FALSE(o.next(12, j));                 // within the gap
    TEST_ASSERT_EQUAL(299, o.waitS(12));
    TEST_ASSERT_TRUE(o.next(311, j)); TEST_ASSERT_EQUAL(ofs::Transition::Cleared, j.t.kind);
    o.complete(true, true, 311);
    Outbox p; p.configure({2, 0, false});
    p.onTransition(ev(2, ofs::Transition::Raised, ofs::Severity::Level1), 0);
    p.onTransition(ev(2, ofs::Transition::Cleared, ofs::Severity::Level1), 1);
    TEST_ASSERT_TRUE(p.next(2, j)); TEST_ASSERT_EQUAL(ofs::Transition::Cleared, j.t.kind);  // never heard: one message that says it is over
}
void box_gap_escalation_coalesce() {
    Outbox o; o.configure({1, 300, true}); Job j;
    o.onTransition(ev(1, ofs::Transition::Raised, ofs::Severity::Level1), 100);
    TEST_ASSERT_TRUE(o.next(100, j)); o.complete(true, true, 101);
    // same severity again, within the gap
    o.onTransition(ev(2, ofs::Transition::Raised, ofs::Severity::Level1), 150);
    TEST_ASSERT_FALSE(o.next(150, j));
    // newest state replaces it
    o.onTransition(ev(2, ofs::Transition::Cleared, ofs::Severity::Level1), 200);
    TEST_ASSERT_EQUAL(1, o.queued());
    TEST_ASSERT_FALSE(o.next(400, j));
    TEST_ASSERT_TRUE(o.next(401, j)); TEST_ASSERT_EQUAL(ofs::Transition::Cleared, j.t.kind); TEST_ASSERT_EQUAL(2u, j.t.event.id);
    o.complete(true, true, 401);
    // escalation bypasses the gap
    o.onTransition(ev(3, ofs::Transition::Raised, ofs::Severity::Level1), 410);
    TEST_ASSERT_FALSE(o.next(410, j));
    o.onTransition(ev(3, ofs::Transition::Escalated, ofs::Severity::Level2), 420);
    TEST_ASSERT_TRUE(o.next(420, j)); TEST_ASSERT_EQUAL(ofs::Severity::Level2, j.t.event.sev);
    // update arrives while the job is in flight: it is kept, the in-flight result does not delete it
    o.onTransition(ev(3, ofs::Transition::Cleared, ofs::Severity::Level2), 425);
    o.complete(true, true, 430);
    TEST_ASSERT_EQUAL(1, o.queued());
    TEST_ASSERT_FALSE(o.next(431, j));   // gap restarted by the send at 430
    TEST_ASSERT_TRUE(o.next(731, j)); TEST_ASSERT_EQUAL(ofs::Transition::Cleared, j.t.kind);
}
void box_retry_ladder_and_giveup() {
    Outbox o; o.configure({1, 0, true}); Job j;
    o.onTransition(ev(1, ofs::Transition::Raised, ofs::Severity::Level2), 0);
    uint32_t now = 0; const uint32_t want[] = {10, 30, 60, 120, 300, 300, 300, 300, 300};
    for (uint32_t w : want) {
        TEST_ASSERT_TRUE(o.next(now, j));
        TEST_ASSERT_EQUAL(Outbox::Result::Retry, o.complete(false, true, now));
        TEST_ASSERT_EQUAL(w, o.waitS(now)); TEST_ASSERT_FALSE(o.next(now + w - 1, j));
        now += w;
    }
    // 10+30+60+120+300*5 = 1720 s so far; the next attempt would end beyond 30 min
    TEST_ASSERT_TRUE(o.next(now, j));
    TEST_ASSERT_EQUAL(Outbox::Result::GaveUp, o.complete(false, true, now));
    TEST_ASSERT_EQUAL(0, o.queued());
    // non-retryable and test jobs
    o.onTransition(ev(2, ofs::Transition::Raised, ofs::Severity::Level2), now + 1);
    TEST_ASSERT_TRUE(o.next(now + 1, j)); TEST_ASSERT_EQUAL(Outbox::Result::GaveUp, o.complete(false, false, now + 1));
    o.queueTest(now + 2); TEST_ASSERT_TRUE(o.next(now + 2, j)); TEST_ASSERT_EQUAL(Job::Kind::Test, j.kind);
    TEST_ASSERT_EQUAL(Outbox::Result::GaveUp, o.complete(false, true, now + 2));
}
void box_superseded_retry() {
    Outbox o; o.configure({1, 0, true}); Job j;
    o.onTransition(ev(1, ofs::Transition::Raised, ofs::Severity::Level1), 0);
    TEST_ASSERT_TRUE(o.next(0, j));
    o.onTransition(ev(1, ofs::Transition::Escalated, ofs::Severity::Level2), 1);   // newer while in flight
    o.complete(false, true, 5);                                                   // old one failed
    TEST_ASSERT_TRUE(o.next(5, j)); TEST_ASSERT_EQUAL(ofs::Severity::Level2, j.t.event.sev);   // new one due at once, fresh retry state
    o.complete(true, true, 6); TEST_ASSERT_EQUAL(0, o.queued());
    // test message ordering: alarm first
    o.queueTest(10); o.onTransition(ev(5, ofs::Transition::Raised, ofs::Severity::Level2), 10);
    TEST_ASSERT_TRUE(o.next(10, j)); TEST_ASSERT_EQUAL(Job::Kind::Alarm, j.kind); o.complete(true, true, 11);
    TEST_ASSERT_TRUE(o.next(11, j)); TEST_ASSERT_EQUAL(Job::Kind::Test, j.kind); o.complete(true, true, 12);
    TEST_ASSERT_EQUAL(0xFFFFFFFFu, o.waitS(12));
}
void box_random_stress() {
    srand(99);
    Outbox o; o.configure({1, 30, true}); Job j; uint32_t now = 0; bool fl = false;
    for (int i = 0; i < 100000; i++) {
        now += rand() % 40;
        int r = rand() % 5;
        if (r == 0) o.onTransition(ev(1 + rand() % 7, (ofs::Transition)(rand() % 3), (ofs::Severity)(rand() % 4)), now);
        else if (r == 1 && !fl && o.next(now, j)) fl = true;
        else if (r == 2 && fl) { o.complete(rand() & 1, rand() & 1, now); fl = false; }
        else if (r == 3 && (rand() % 50 == 0)) o.queueTest(now);
        TEST_ASSERT_TRUE(o.queued() <= Outbox::SLOTS + 1);
    }
}

static ofs::AlarmTransition evt(uint32_t id, ofs::AlarmType ty, ofs::Transition k, ofs::Severity s, float hz = 49.0f) {
    auto t = tr(k, ty, s, hz, -0.5f); t.event.id = id; return t;
}
void box_other_event_not_lost() {
    // RoCoF alarm in flight, Deviation Level2 raised, RoCoF clears before the session ends
    Outbox o; o.configure({1, 300, true}); Job j;
    o.onTransition(evt(1, ofs::AlarmType::Rocof, ofs::Transition::Raised, ofs::Severity::Level1), 0);
    TEST_ASSERT_TRUE(o.next(0, j));
    o.onTransition(evt(2, ofs::AlarmType::Deviation, ofs::Transition::Raised, ofs::Severity::Level2), 1);
    o.onTransition(evt(1, ofs::AlarmType::Rocof, ofs::Transition::Cleared, ofs::Severity::Level1), 2);
    TEST_ASSERT_EQUAL(2, o.queued());
    o.complete(true, true, 3);
    // Level2 is more severe than anything heard for an active event: gap does not apply
    TEST_ASSERT_TRUE(o.next(3, j)); TEST_ASSERT_EQUAL(2u, j.t.event.id); TEST_ASSERT_EQUAL(ofs::Severity::Level2, j.t.event.sev);
    o.complete(true, true, 4);
    // the clear of event 1 follows after the gap
    TEST_ASSERT_FALSE(o.next(5, j));
    TEST_ASSERT_TRUE(o.next(304, j)); TEST_ASSERT_EQUAL(1u, j.t.event.id); TEST_ASSERT_EQUAL(ofs::Transition::Cleared, j.t.kind);
}
void box_highest_severity_first_and_reset() {
    Outbox o; o.configure({1, 0, true}); Job j;
    o.onTransition(evt(1, ofs::AlarmType::Rocof, ofs::Transition::Raised, ofs::Severity::Alert), 0);
    o.onTransition(evt(2, ofs::AlarmType::Deviation, ofs::Transition::Raised, ofs::Severity::Level2), 0);
    o.onTransition(evt(3, ofs::AlarmType::Signal, ofs::Transition::Raised, ofs::Severity::Level1), 0);
    TEST_ASSERT_TRUE(o.next(0, j)); TEST_ASSERT_EQUAL(2u, j.t.event.id); o.complete(true, true, 0);
    TEST_ASSERT_TRUE(o.next(0, j)); TEST_ASSERT_EQUAL(3u, j.t.event.id); o.complete(true, true, 0);
    TEST_ASSERT_TRUE(o.next(0, j)); TEST_ASSERT_EQUAL(1u, j.t.event.id); o.complete(true, true, 0);
    // after everything is cleared, a new Level1 bypasses the gap again (start over)
    Outbox p; p.configure({1, 1000, true});
    p.onTransition(evt(1, ofs::AlarmType::Deviation, ofs::Transition::Raised, ofs::Severity::Level2), 0);
    TEST_ASSERT_TRUE(p.next(0, j)); p.complete(true, true, 0);
    p.onTransition(evt(1, ofs::AlarmType::Deviation, ofs::Transition::Cleared, ofs::Severity::Level2), 5);
    p.onTransition(evt(2, ofs::AlarmType::Rocof, ofs::Transition::Raised, ofs::Severity::Alert), 6);
    TEST_ASSERT_TRUE(p.next(6, j)); TEST_ASSERT_EQUAL(2u, j.t.event.id);   // event 1 is over: nothing active was heard, no gap
    p.complete(true, true, 6);
    TEST_ASSERT_FALSE(p.next(7, j));            // the clear of event 1 waits for the gap
    p.onTransition(evt(2, ofs::AlarmType::Rocof, ofs::Transition::Escalated, ofs::Severity::Level1), 7);
    TEST_ASSERT_TRUE(p.next(7, j)); TEST_ASSERT_EQUAL(2u, j.t.event.id);   // escalation beats the gap
}
void box_unheard_clear_is_one_summary() {
    Outbox o; o.configure({2, 300, true}); Job j;
    o.onTransition(evt(1, ofs::AlarmType::Deviation, ofs::Transition::Raised, ofs::Severity::Level1), 0);
    TEST_ASSERT_TRUE(o.next(0, j)); o.complete(true, true, 0);                // heard (gap starts)
    o.onTransition(evt(2, ofs::AlarmType::Rocof, ofs::Transition::Raised, ofs::Severity::Level1), 10);   // waits for the gap
    o.onTransition(evt(2, ofs::AlarmType::Rocof, ofs::Transition::Cleared, ofs::Severity::Level1), 20);
    o.onTransition(evt(9, ofs::AlarmType::Rocof, ofs::Transition::Cleared, ofs::Severity::Alert), 21);   // unknown event
    TEST_ASSERT_EQUAL(1, o.queued());
    TEST_ASSERT_TRUE(o.next(300, j));
    TEST_ASSERT_EQUAL(2u, j.t.event.id); TEST_ASSERT_EQUAL(ofs::Transition::Cleared, j.t.kind);
    o.complete(true, true, 300); TEST_ASSERT_EQUAL(0, o.queued());
    // clear switched off: heard events are not cleared, never heard ones still get their summary
    Outbox p; p.configure({2, 0, false});
    p.onTransition(evt(1, ofs::AlarmType::Deviation, ofs::Transition::Raised, ofs::Severity::Level1), 0);
    TEST_ASSERT_TRUE(p.next(0, j)); p.complete(true, true, 0);
    p.onTransition(evt(1, ofs::AlarmType::Deviation, ofs::Transition::Cleared, ofs::Severity::Level1), 5);
    TEST_ASSERT_EQUAL(0, p.queued());
}

// Property: with all deliveries eventually succeeding, the last delivered message of every
// announced event equals its final known state.
static void property_run(unsigned seed, bool clearOn, uint8_t minSev) {
    srand(seed);
    Outbox o; o.configure({minSev, (uint32_t)(rand() % 3 ? 30 : 0), clearOn}); Job j;
    struct Truth { bool announced = false; bool cleared = false; ofs::Severity maxSev = ofs::Severity::None; bool heardRaise = false;
                   bool lastValid = false; ofs::Transition lastKind = ofs::Transition::Raised; ofs::Severity lastSev = ofs::Severity::None; };
    Truth tr_[40]; uint32_t nextId = 1; uint32_t live[3] = {0, 0, 0};
    uint32_t now = 0; bool fl = false;
    auto step = [&](bool deliver) {
        if (!fl && o.next(now, j)) fl = true;
        if (fl && deliver) {
            o.complete(true, true, now); fl = false;
            Truth& t = tr_[j.t.event.id];
            t.lastValid = true; t.lastKind = j.t.kind; t.lastSev = j.t.event.sev;
        }
    };
    for (int i = 0; i < 3000 && nextId < 38; i++) {
        now += rand() % 20;
        int ty = rand() % 3;
        int r = rand() % 4;
        if (r == 0) {
            if (live[ty] == 0) {
                uint32_t id = nextId++; live[ty] = id;
                auto sv = (ofs::Severity)(1 + rand() % 3);
                o.onTransition(evt(id, (ofs::AlarmType)(ty + 1), ofs::Transition::Raised, sv), now);
                if ((uint8_t)sv >= minSev) { tr_[id].announced = true; tr_[id].maxSev = sv; }
            } else {
                uint32_t id = live[ty];
                if (rand() % 2) {
                    auto sv = (ofs::Severity)(1 + rand() % 3);
                    if ((uint8_t)sv > (uint8_t)tr_[id].maxSev) {
                        if ((uint8_t)sv >= minSev) tr_[id].announced = true;
                        tr_[id].maxSev = sv;
                        o.onTransition(evt(id, (ofs::AlarmType)(ty + 1), ofs::Transition::Escalated, sv), now);
                    }
                } else {
                    o.onTransition(evt(id, (ofs::AlarmType)(ty + 1), ofs::Transition::Cleared, tr_[id].maxSev == ofs::Severity::None ? ofs::Severity::Alert : tr_[id].maxSev), now);
                    tr_[id].cleared = true; live[ty] = 0;
                }
            }
        }
        step(rand() % 3 != 0);
    }
    // drain
    for (int i = 0; i < 100000 && (o.queued() || fl); i++) { now += 31; step(true); }
    TEST_ASSERT_EQUAL(0, o.queued());
    TEST_ASSERT_EQUAL(0u, o.dropped());
    for (uint32_t id = 1; id < nextId; id++) {
        Truth& t = tr_[id];
        if (!t.announced) continue;
        TEST_ASSERT_TRUE_MESSAGE(t.lastValid, "announced event never delivered");
        if (t.cleared) {
            if (clearOn) TEST_ASSERT_EQUAL(ofs::Transition::Cleared, t.lastKind);
            else TEST_ASSERT_TRUE(t.lastKind == ofs::Transition::Cleared || t.lastSev == t.maxSev);
        } else {
            TEST_ASSERT_EQUAL(t.maxSev, t.lastSev);
        }
    }
}
void box_property() {
    for (unsigned seed = 1; seed <= 300; seed++) { property_run(seed, true, 1 + seed % 3); property_run(seed + 1000, false, 1 + seed % 2); }
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(enc_frames); RUN_TEST(enc_bounds);
    RUN_TEST(dec_valid); RUN_TEST(dec_truncated_and_fuzz);
    RUN_TEST(text_alarm); RUN_TEST(text_limits_and_ascii); RUN_TEST(utf8_safe);
    RUN_TEST(msg_decode); RUN_TEST(freq_query_match); RUN_TEST(freq_text); RUN_TEST(other_queries); RUN_TEST(listen_fetches_and_answers);
    RUN_TEST(listen_message_during_send); RUN_TEST(listen_failures); RUN_TEST(listen_timestamps_increase);
    RUN_TEST(sess_names); RUN_TEST(sess_channel_ok); RUN_TEST(sess_known_epoch_skips_time); RUN_TEST(sess_contact_ok);
    RUN_TEST(sess_contact_retry_same_ts); RUN_TEST(sess_contact_no_sent_reply_retries); RUN_TEST(sess_contact_noack);
    RUN_TEST(sess_late_ack_of_first_attempt); RUN_TEST(sess_errors); RUN_TEST(sess_silence_at_each_step);
    RUN_TEST(sess_disconnect_at_each_step); RUN_TEST(sess_noise_pushes); RUN_TEST(sess_garbage_flood_fails_cleanly);
    RUN_TEST(sess_events_out_of_order_ignored); RUN_TEST(sess_deadline); RUN_TEST(sess_wraparound);
    RUN_TEST(box_severity_filter_and_clear); RUN_TEST(box_gap_escalation_coalesce);
    RUN_TEST(box_retry_ladder_and_giveup); RUN_TEST(box_superseded_retry); RUN_TEST(box_random_stress);
    RUN_TEST(box_other_event_not_lost); RUN_TEST(box_highest_severity_first_and_reset);
    RUN_TEST(box_unheard_clear_is_one_summary); RUN_TEST(box_property);
    return UNITY_END();
}
