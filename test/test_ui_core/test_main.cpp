#include <unity.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>
#include "ui_menu.h"

using namespace ui;
using ofs::AlarmEvent; using ofs::AlarmType; using ofs::Severity;

void setUp() {}
void tearDown() {}

// ---------------------------------------------------------------- helpers

static std::string rowStr(const Screen& s, int r) {
    std::string o;
    for (int c = 0; c < COLS; c++) {
        uint8_t v = s.cell[r][c];
        if (v <= 7) { static const char g[8] = {'w', 'm', 'c', 'b', '#', '_', '>', '='}; o += g[v]; }
        else switch (v) {
            case 0xE1: o += "ä"; break; case 0xEF: o += "ö"; break; case 0xF5: o += "ü"; break;
            case 0xE2: o += "ß"; break; case 0xDF: o += "°"; break; case 0xE4: o += "µ"; break;
            default: o += (char)v;
        }
    }
    return o;
}
static std::string allText(const Screen& s) { std::string o; for (int r = 0; r < ROWS; r++) o += rowStr(s, r) + "\n"; return o; }
static bool has(const std::string& t, const char* needle) { return t.find(needle) != std::string::npos; }

struct FakeEnv : UiEnv {
    std::vector<AlarmEvent> ev;      // oldest first
    bool synced = true;
    size_t eventCount() override { return ev.size(); }
    bool eventAt(size_t i, AlarmEvent& o) override { if (i >= ev.size()) return false; o = ev[ev.size() - 1 - i]; return true; }
    bool localTime(uint32_t epoch, LocalTime& t) override {
        if (!synced) return false;
        uint32_t d = epoch / 86400, s = epoch % 86400;
        t = LocalTime{2026, 1 + (int)(d % 12), 1 + (int)(d % 28), (int)(s / 3600), (int)(s % 3600 / 60), (int)(s % 60)};
        return true;
    }
    AlarmEvent& add(AlarmType ty, Severity sv, uint32_t startUp, bool active, bool acked = false, float peak = 49.5f) {
        AlarmEvent e; e.id = ev.empty() ? 1 : ev.back().id + 1; e.type = ty; e.sev = sv; e.startUp = startUp;
        e.endUp = active ? 0 : startUp + 7; e.active = active; e.acked = acked; e.peakHz = peak; e.peakRocof = -0.83f;
        ev.push_back(e); return ev.back();
    }
    void ack(uint32_t id) { for (auto& e : ev) if (id == 0 || e.id == id) e.acked = true; }
};

struct Rig {
    FakeEnv env;
    Menu menu{env};
    Model m;
    uint32_t now = 100000, gen = 0;
    std::vector<Action> acts;
    Rig() {
        m.measureRunning = true; m.signalValid = true; m.everValid = true; m.fDisplay = 50.012f; m.rocof = 0.03f;
        m.net = NetMode::Online; m.staUp = true; m.timeSynced = true; m.apUp = false; m.rssi = -62;
        strcpy(m.ssid, "HeimNetz"); strcpy(m.ip, "192.168.178.44"); strcpy(m.apSsid, "FreqSensor-A1B2"); strcpy(m.apIp, "192.168.4.1");
        strcpy(m.version, "2.0.0"); strcpy(m.devName, "FreqSensor"); strcpy(m.resetReason, "Power-on");
        m.heapFree = 143000; m.heapMin = 98000; m.bootCount = 12; m.epoch0 = 1760000000; m.upS = now / 1000;
        m.mqttEnabled = true; m.mqttConnected = true; m.mesh = MeshMode::Idle; strcpy(m.meshNode, "MC-Node-7");
        m.meshSent = 12; m.meshFailed = 1; m.meshLastOkUp = 20;
        tick(0); tick(3000);   // past the splash
    }
    void tick(uint32_t dt) { now += dt; m.upS = now / 1000; m.eventGen = ++gen; menu.update(m, now); }
    void press(Btn b, Ev t = Ev::Short, uint8_t pct = 0) { menu.onButton(BtnEvent{b, t, pct}, now); drain(); tick(10); }
    void ok() { press(Btn::Mute); }
    void back() { press(Btn::Mute, Ev::Long); }
    void up() { press(Btn::Up); }
    void down() { press(Btn::Down); }
    void drain() { Action a; while (menu.popAction(a)) { acts.push_back(a); if (a.type == ActType::Ack) env.ack(a.arg); } }
    Screen scr() { Screen s; menu.render(s, now); return s; }
    std::string text() { return allText(scr()); }
    void dump(const char* title) {
        Screen s = scr();
        printf("\n--- %s\n+--------------------+\n", title);
        for (int r = 0; r < ROWS; r++) printf("|%s|\n", rowStr(s, r).c_str());
        printf("+--------------------+\n");
    }
    void enter(int root, int item) { ok(); for (int i = 0; i < root; i++) down(); ok(); for (int i = 0; i < item; i++) down(); ok(); }
};

// ---------------------------------------------------------------- text

static std::vector<uint8_t> cells(const char* s, bool ascii = false) { uint8_t b[200]; size_t n = toCells(s, ascii, b, 200); return std::vector<uint8_t>(b, b + n); }

void test_conversion() {
    auto c = cells("äöüß°µ");
    uint8_t exp[] = {0xE1, 0xEF, 0xF5, 0xE2, 0xDF, 0xE4};
    TEST_ASSERT_EQUAL(6, c.size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(exp, c.data(), 6);
    auto u = cells("ÄÖÜ");
    TEST_ASSERT_EQUAL(6, u.size());
    TEST_ASSERT_EQUAL('A', u[0]); TEST_ASSERT_EQUAL('e', u[1]); TEST_ASSERT_EQUAL('O', u[2]); TEST_ASSERT_EQUAL('U', u[4]);
    TEST_ASSERT_EQUAL(1, cells("€").size()); TEST_ASSERT_EQUAL('?', cells("€")[0]);
    TEST_ASSERT_EQUAL('?', cells("\xC3")[0]);        // truncated sequence
    TEST_ASSERT_EQUAL(2, cells("\xC3\x28").size());  // invalid continuation: '?' then '('
    auto a = cells("äöüß", true);
    TEST_ASSERT_EQUAL(8, a.size());
    TEST_ASSERT_EQUAL_STRING("aeoeuess", std::string(a.begin(), a.end()).c_str());
    TEST_ASSERT_EQUAL('/', cells("\\")[0]);
    TEST_ASSERT_EQUAL(G_WIFI, cells(UI_S_WIFI)[0]);
    TEST_ASSERT_EQUAL(G_PARTIAL, cells(UI_S_PARTIAL)[0]);
}

void test_lines_always_20_cells() {
    // conversion happens before truncation: Ä expands to "Ae", the line must still be exactly 20 valid cells
    Screen s; s.line(0, "ÄÄÄÄÄÄÄÄÄÄÄÄÄÄÄÄÄÄ");
    for (int c = 0; c < COLS; c++) TEST_ASSERT_TRUE(validCell(s.cell[0][c]));
    TEST_ASSERT_EQUAL('A', s.cell[0][18]); TEST_ASSERT_EQUAL('e', s.cell[0][19]);
    s.line(1, "kurz"); TEST_ASSERT_EQUAL(' ', s.cell[1][19]);
    s.ascii = true; s.line(2, "üüüüüüüüüüüüüüüüüüüüüüüüü"); TEST_ASSERT_EQUAL('e', s.cell[2][19]);
    s.lr(3, "sehr sehr langer linker Text", "rechts"); TEST_ASSERT_EQUAL('s', s.cell[3][19]);
    char b[16]; sanitize(b, sizeof b, "a\001b\n"); TEST_ASSERT_EQUAL_STRING("a?b?", b);
}

void test_scroll_after_one_second() {
    Screen s;
    const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZ";
    s.scroll(0, 0, 10, t, 5000, 5000); TEST_ASSERT_EQUAL('A', s.cell[0][0]);
    s.scroll(0, 0, 10, t, 5990, 5000); TEST_ASSERT_EQUAL('A', s.cell[0][0]);
    s.scroll(0, 0, 10, t, 6000 + 500 * 5, 5000); TEST_ASSERT_EQUAL('D', s.cell[0][0]);
    for (uint32_t k = 0; k < 400; k++) {             // always stays inside the text
        s.scroll(0, 0, 10, t, 6000 + 137 * k, 5000);
        TEST_ASSERT_TRUE(s.cell[0][0] >= 'A' && s.cell[0][0] <= 'Q');
    }
    s.scroll(1, 0, 10, "kurz", 99999, 5000); TEST_ASSERT_EQUAL('k', s.cell[1][0]);
}

// ---------------------------------------------------------------- buttons

struct BtnRig {
    Buttons b; std::vector<BtnEvent> ev;
    void run(int ticks, bool up, bool down, bool mute) {
        for (int i = 0; i < ticks; i++) { BtnEvent o[6]; size_t n = b.tick(up, down, mute, o, 6); for (size_t k = 0; k < n; k++) ev.push_back(o[k]); }
    }
    int count(Ev e, Btn bt) { int n = 0; for (auto& x : ev) if (x.type == e && x.btn == bt) n++; return n; }
};

void test_buttons_short_and_long() {
    BtnRig r; r.run(5, false, false, true); TEST_ASSERT_EQUAL(0, r.ev.size()); r.run(5, false, false, false);
    TEST_ASSERT_EQUAL(1, r.count(Ev::Short, Btn::Mute));
    BtnRig l; l.run(79, false, false, true); TEST_ASSERT_EQUAL(0, l.ev.size());
    l.run(5, false, false, true); TEST_ASSERT_EQUAL(1, l.count(Ev::Long, Btn::Mute));
    l.run(10, false, false, false); TEST_ASSERT_EQUAL(0, l.count(Ev::Short, Btn::Mute));   // no short after long
}

void test_buttons_debounce_bounce() {
    BtnRig r;
    for (int i = 0; i < 200; i++) r.run(1, false, false, (i & 1));      // pure chatter: never stable
    TEST_ASSERT_EQUAL(0, r.ev.size());
    BtnRig q;                                                           // bouncing press and release
    bool pat[] = {1, 0, 1, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0};
    for (bool p : pat) q.run(1, p, false, false);
    q.run(10, false, false, false);
    TEST_ASSERT_EQUAL(1, q.count(Ev::Short, Btn::Up));
    TEST_ASSERT_EQUAL(1, q.ev.size());
    BtnRig z; z.run(2, true, false, false); z.run(20, false, false, false);   // 20 ms blip is rejected
    TEST_ASSERT_EQUAL(0, z.ev.size());
}

void test_buttons_repeat() {
    BtnRig r; r.run(48 + 3, true, false, false); TEST_ASSERT_EQUAL(0, r.count(Ev::Repeat, Btn::Up));
    r.run(100, true, false, false);
    int n = r.count(Ev::Repeat, Btn::Up);
    TEST_ASSERT_TRUE(n >= 6 && n <= 8);
    r.run(10, false, false, false); TEST_ASSERT_EQUAL(0, r.count(Ev::Short, Btn::Up));
}

void test_buttons_chord() {
    BtnRig r; r.run(3 + 100, true, true, false);
    TEST_ASSERT_EQUAL(0, r.count(Ev::Short, Btn::Up) + r.count(Ev::Repeat, Btn::Up) + r.count(Ev::Repeat, Btn::Down));
    TEST_ASSERT_TRUE(r.count(Ev::ChordProgress, Btn::Up) > 10);
    TEST_ASSERT_EQUAL(0, r.count(Ev::ChordDone, Btn::Up));
    r.run(250, true, true, false);
    TEST_ASSERT_EQUAL(1, r.count(Ev::ChordDone, Btn::Up));
    r.run(10, false, false, false);
    TEST_ASSERT_EQUAL(0, r.count(Ev::ChordCancel, Btn::Up));
    TEST_ASSERT_EQUAL(0, r.count(Ev::Short, Btn::Up) + r.count(Ev::Short, Btn::Down));
    BtnRig c; c.run(3 + 100, true, true, false); c.run(10, false, false, false);
    TEST_ASSERT_EQUAL(1, c.count(Ev::ChordCancel, Btn::Up));
    TEST_ASSERT_EQUAL(0, c.count(Ev::ChordDone, Btn::Up));
    // progress is monotonic and ends at 100
    int last = -1; for (auto& e : r.ev) if (e.type == Ev::ChordProgress) { TEST_ASSERT_TRUE(e.pct >= last); last = e.pct; }
    TEST_ASSERT_EQUAL(100, last);
}

// ---------------------------------------------------------------- golden screens

void test_golden_screens() {
    Rig r;
    r.env.add(AlarmType::Deviation, Severity::Alert, 100, false, true, 49.74f);
    r.env.add(AlarmType::Rocof, Severity::Level1, 4000, false, true);
    r.env.add(AlarmType::Signal, Severity::Level2, 6000, false, true, 0);
    r.env.add(AlarmType::Deviation, Severity::Level2, 40, false, true, 51.213f);
    r.tick(0);
    printf("\n===== GOLDEN SCREENS (w=WiFi m=MQTT c=clock b=BLE, bar row: #_>= are drawn glyphs) =====\n");
    r.dump("Main screen normal");
    r.m.fDisplay = 50.14f; r.m.rocof = -0.12f; r.tick(0); r.dump("Main screen +140 mHz (scale 200 mHz)");
    r.m.fDisplay = 49.93f; r.m.limAlert = 2.5f; r.m.apUp = true; r.m.staUp = false; r.m.net = NetMode::Fallback; r.m.mqttConnected = false; r.tick(0);
    r.dump("Main screen -70 mHz (scale 2.5 Hz), AP on, MQTT offline");
    r.m.limAlert = 0.2f; r.m.staUp = true; r.m.net = NetMode::Online; r.m.apUp = false; r.m.mqttConnected = true;
    r.m.signalValid = false; r.tick(0); r.dump("No signal");
    r.m.everValid = false; r.m.measureRunning = true; r.m.upS = 3; r.menu.update(r.m, r.now); r.dump("Starting measurement");
    r.m.signalValid = true; r.m.everValid = true; r.tick(0);

    r.ok(); r.dump("Menu root");
    r.ok(); r.dump("Messages (newest first)");
    r.ok(); r.dump("Message detail 1 (clock synced)");
    r.down(); r.dump("Message detail 2");
    r.env.synced = false; r.m.timeSynced = false; r.m.epoch0 = 0; r.tick(0); r.dump("Message detail 2 (clock NOT synced)");
    r.env.synced = true; r.m.timeSynced = true; r.m.epoch0 = 1760000000; r.tick(0);
    r.back(); r.back(); r.down();
    r.ok(); r.dump("WiFi / AP menu");
    r.ok(); r.dump("WiFi status"); r.back();
    r.down(); r.dump("WiFi menu, cursor access point (off)");
    r.m.apUp = true; r.m.apClients = 2; r.tick(0); r.dump("WiFi menu, access point on");
    r.down(); r.ok(); strcpy(r.m.apPass, "k7Qm-Xv3pRt9"); r.tick(0); r.dump("Credentials (AP password)"); r.m.apPass[0] = 0; r.back();
    r.down(); r.ok(); r.dump("New AP password: confirmation (default No)"); r.back();
    r.down(); r.ok(); r.dump("Setup 1/3"); r.down(); r.dump("Setup 2/3"); r.down(); r.dump("Setup 3/3"); r.back();
    r.back(); r.down(); r.ok(); r.dump("MeshCore menu"); r.ok(); r.dump("MeshCore Status");
    r.m.mesh = MeshMode::Error; strcpy(r.m.meshError, "Node not found (timeout)"); r.tick(0); r.dump("MeshCore status error");
    r.m.mesh = MeshMode::Idle; r.tick(0); r.back(); r.down(); r.ok();
    r.menu.actionResult(ActType::MeshTest, true, r.now); r.dump("Test message (toast)"); r.tick(2000);
    r.back(); r.down(); r.ok(); r.dump("System menu"); r.ok(); r.dump("System Info 1/3"); r.down(); r.dump("System Info 2/3"); r.down(); r.dump("System Info 3/3"); r.back();
    r.down(); r.ok(); r.dump("Restart: confirmation (default No)"); r.down(); r.dump("Restart: cursor on Yes"); r.back();
    r.down(); r.ok(); r.dump("Factory reset"); r.menu.onButton({Btn::Up, Ev::ChordProgress, 40}, r.now); r.dump("Factory reset 40%");
    r.menu.onButton({Btn::Up, Ev::ChordCancel, 0}, r.now); r.back(); r.back(); r.back();
    r.env.add(AlarmType::Deviation, Severity::Level1, r.m.upS, true, false, 49.18f);
    r.env.add(AlarmType::Deviation, Severity::Alert, r.m.upS, true, false, 49.78f); r.tick(0);
    r.dump("Alarm popup (level 1 active, 2 open)");
    r.env.ev[r.env.ev.size() - 2].active = false; r.env.ev[r.env.ev.size() - 2].endUp = r.m.upS + 3; r.tick(4000); r.dump("Alarm popup ended");
    r.press(Btn::Mute, Ev::Long); r.m.otaActive = true; r.tick(10); r.dump("OTA active");
    r.m.otaActive = false; r.tick(10);
    r.m.lcdAscii = true; strcpy(r.m.ssid, "Büro-Straße"); r.tick(0); r.ok(); r.down(); r.ok(); r.ok();
    r.dump("ASCII mode (WiFi status, SSID with umlauts)");
}

// Pixels of the bar row: 2 = bar or centre line, 1 = thin range line, 0 = dark.
static std::string barPixels(const Screen& s) {
    std::string o;
    for (int c = 0; c < COLS; c++) {
        uint8_t v = s.cell[2][c], g[8] = {0};
        if (v == FULL_BLOCK) memset(g, 0x1F, 8);
        else if (v == '-') g[3] = 0x1F;
        else if (v < 8) memcpy(g, s.cg[v], 8);
        else TEST_ASSERT_EQUAL(' ', v);
        for (int b = 0; b < 5; b++) o += (g[0] >> (4 - b) & 1) ? '2' : (g[3] >> (4 - b) & 1) ? '1' : '0';
    }
    return o;
}

void test_bar_graph() {
    Rig r;
    Screen s;
    for (int bar = -60; bar <= 60; bar++) for (int lo = -60; lo <= 60; lo += 3) for (int hi = lo; hi <= 60; hi += 3) {
        const float px = 0.2f / 49;
        r.m.fDisplay = 50 + bar * px; r.m.f15Min = 50 + lo * px; r.m.f15Max = 50 + hi * px; r.m.rangeValid = true;
        r.menu.update(r.m, 0); s.clear(); r.menu.render(s, 0);
        const std::string p = barPixels(s);
        TEST_ASSERT_TRUE(p[49] == '2' && p[50] == '2');                 // the centre is always there
        auto lim = [](int v) { return v < -49 ? -49 : v > 49 ? 49 : v; };
        auto pos = [](int v) { return v >= 0 ? 50 + v : 49 + v; };
        const int b = lim(bar), from = b >= 0 ? 50 : pos(b), to = b >= 0 ? pos(b) : 49;
        for (int x = 0; x < 100; x++) TEST_ASSERT_EQUAL_MESSAGE((x >= from && x <= to) || x == 49 || x == 50, p[x] == '2', "bar exact");
        int l = 99, h = 0;
        for (int x = 0; x < 100; x++) if (p[x] != '0') { l = x < l ? x : l; h = x; }
        const int el = pos(lim(lo < bar ? lo : bar)), eh = pos(lim(hi > bar ? hi : bar));
        TEST_ASSERT_INT_WITHIN(2, el < 49 ? el : 49, l);                // ends of the range: at most 2 pixels off
        TEST_ASSERT_INT_WITHIN(2, eh > 50 ? eh : 50, h);
    }
    printf("\n%s\n", barPixels(s).c_str());
    for (float d : {0.0f, 0.02f, -0.035f, 0.12f}) {
        r.m.fDisplay = 50 + d; r.m.f15Min = 49.962f; r.m.f15Max = 50.047f; r.menu.update(r.m, 0); s.clear(); r.menu.render(s, 0);
        printf("%+.3f %s\n", (double)d, barPixels(s).c_str());
    }
}

// ---------------------------------------------------------------- behaviour

void test_popup_returns_to_exact_screen() {
    Rig r;
    r.env.add(AlarmType::Deviation, Severity::Alert, 50, false, true);
    r.env.add(AlarmType::Deviation, Severity::Alert, 60, false, true);
    r.ok(); r.down(); r.ok(); r.down();                  // WLAN-Menue, Cursor 1
    TEST_ASSERT_EQUAL((int)Scr::WifiMenu, (int)r.menu.screen()); TEST_ASSERT_EQUAL(1, r.menu.cursor());
    r.env.add(AlarmType::Deviation, Severity::Level2, r.m.upS, true); r.tick(0);
    TEST_ASSERT_TRUE(r.menu.popupVisible());
    r.up(); r.down(); r.press(Btn::Up, Ev::Repeat);     // other buttons are consumed
    TEST_ASSERT_TRUE(r.menu.popupVisible());
    size_t n = r.env.ev.size();
    r.ok();
    TEST_ASSERT_FALSE(r.menu.popupVisible());
    TEST_ASSERT_EQUAL((int)Scr::WifiMenu, (int)r.menu.screen()); TEST_ASSERT_EQUAL(1, r.menu.cursor());
    TEST_ASSERT_EQUAL(n, r.env.ev.size());
    TEST_ASSERT_TRUE(r.env.ev.back().acked);
    TEST_ASSERT_EQUAL((int)ActType::Ack, (int)r.acts.back().type);
    TEST_ASSERT_EQUAL(r.env.ev.back().id, r.acts.back().arg);
    TEST_ASSERT_TRUE(r.menu.takeSwallow());
}

void test_popup_shows_most_severe_and_count_and_ended() {
    Rig r;
    r.env.add(AlarmType::Deviation, Severity::Level2, 1, false, false, 47.0f);
    r.env.add(AlarmType::Deviation, Severity::Alert, 2, true, false, 49.8f);
    r.env.add(AlarmType::Rocof, Severity::Alert, 3, true, false);
    r.tick(0);
    std::string t = r.text();
    TEST_ASSERT_TRUE(has(t, "Level 2")); TEST_ASSERT_TRUE(has(t, "3 open")); TEST_ASSERT_TRUE(has(t, "ended"));
    r.ok();                                                     // acknowledges the Level2 one only
    TEST_ASSERT_TRUE(r.menu.popupVisible());
    TEST_ASSERT_TRUE(has(r.text(), "2 open"));
    r.press(Btn::Mute, Ev::Long);                               // acknowledges all
    TEST_ASSERT_FALSE(r.menu.popupVisible());
    TEST_ASSERT_EQUAL(3, r.env.ev.size());
}

void test_popup_new_and_escalated_events() {
    Rig r;
    r.env.add(AlarmType::Deviation, Severity::Alert, 5, true); r.tick(0);
    TEST_ASSERT_TRUE(r.menu.popupVisible()); r.ok(); TEST_ASSERT_FALSE(r.menu.popupVisible());
    r.tick(5000); TEST_ASSERT_FALSE(r.menu.popupVisible());             // stays quiet
    r.env.add(AlarmType::Deviation, Severity::Level1, 9, true); r.tick(0);
    TEST_ASSERT_TRUE(r.menu.popupVisible());                            // new event
    r.env.ev.back().sev = Severity::Level2; r.tick(0);
    TEST_ASSERT_TRUE(has(r.text(), "Level 2"));                         // escalation is shown
    r.ok(); TEST_ASSERT_FALSE(r.menu.popupVisible());
    r.env.ev.back().acked = true; r.tick(2000);
    // an event that ends without acknowledgement keeps the popup
    r.env.add(AlarmType::Rocof, Severity::Alert, 20, true); r.tick(0); TEST_ASSERT_TRUE(r.menu.popupVisible());
    r.env.ev.back().active = false; r.tick(3000);
    TEST_ASSERT_TRUE(r.menu.popupVisible()); TEST_ASSERT_TRUE(has(r.text(), "ended"));
}

void test_timeouts() {
    Rig r;
    r.ok(); TEST_ASSERT_EQUAL((int)Scr::MenuRoot, (int)r.menu.screen());
    r.tick(29000); TEST_ASSERT_EQUAL((int)Scr::MenuRoot, (int)r.menu.screen());
    r.tick(1500); TEST_ASSERT_EQUAL((int)Scr::Main, (int)r.menu.screen());
    r.enter(3, 1);                                              // Neustart
    TEST_ASSERT_EQUAL((int)Scr::Reboot, (int)r.menu.screen());
    r.tick(9000); TEST_ASSERT_EQUAL((int)Scr::Reboot, (int)r.menu.screen());
    r.tick(1500); TEST_ASSERT_EQUAL((int)Scr::SysMenu, (int)r.menu.screen());   // = Nein
    TEST_ASSERT_TRUE(r.acts.empty());
    r.back(); r.back(); r.enter(1, 2);                          // Zugangsdaten
    TEST_ASSERT_EQUAL((int)Scr::Creds, (int)r.menu.screen());
    r.tick(100000); TEST_ASSERT_EQUAL((int)Scr::Creds, (int)r.menu.screen());
    r.tick(25000); TEST_ASSERT_EQUAL((int)Scr::Main, (int)r.menu.screen());
}

void test_confirmation_defaults_and_cancelled_by_alarm() {
    Rig r;
    r.enter(3, 1);                                              // Neustart
    r.ok();                                                     // default Nein
    TEST_ASSERT_TRUE(r.acts.empty());
    TEST_ASSERT_EQUAL((int)Scr::SysMenu, (int)r.menu.screen());
    r.ok(); r.down(); r.ok();                                   // Neustart -> Ja
    TEST_ASSERT_EQUAL((int)ActType::Reboot, (int)r.acts.back().type);
    Rig q;
    q.enter(3, 1); q.down();                                    // cursor on Ja
    q.env.add(AlarmType::Deviation, Severity::Level1, q.m.upS, true); q.tick(0);
    TEST_ASSERT_EQUAL((int)Scr::SysMenu, (int)q.menu.screen());  // confirmation gone
    q.ok();                                                     // this press only silences
    TEST_ASSERT_EQUAL(1, q.acts.size()); TEST_ASSERT_EQUAL((int)ActType::Ack, (int)q.acts[0].type);
    Rig f; f.enter(3, 2); TEST_ASSERT_EQUAL((int)Scr::FactoryReset, (int)f.menu.screen());
    f.menu.onButton({Btn::Up, Ev::ChordProgress, 60}, f.now);
    f.env.add(AlarmType::Signal, Severity::Level2, f.m.upS, true); f.tick(0);
    TEST_ASSERT_EQUAL((int)Scr::SysMenu, (int)f.menu.screen());
    f.menu.onButton({Btn::Up, Ev::ChordDone, 100}, f.now); f.drain();         // popup consumes it
    for (auto& a : f.acts) TEST_ASSERT_NOT_EQUAL((int)ActType::FactoryReset, (int)a.type);
}

void test_factory_reset_chord() {
    Rig r; r.enter(3, 2);
    r.menu.onButton({Btn::Up, Ev::ChordProgress, 50}, r.now); r.ok(); r.up(); r.down();
    TEST_ASSERT_TRUE(r.acts.empty());
    r.menu.onButton({Btn::Up, Ev::ChordDone, 100}, r.now); r.drain();
    TEST_ASSERT_EQUAL(1, r.acts.size()); TEST_ASSERT_EQUAL((int)ActType::FactoryReset, (int)r.acts[0].type);
    Rig q; q.menu.onButton({Btn::Up, Ev::ChordDone, 100}, q.now); q.drain(); TEST_ASSERT_TRUE(q.acts.empty());
}

void test_actions() {
    Rig r; r.enter(1, 1);                                       // Access Point
    TEST_ASSERT_EQUAL((int)ActType::SetAp, (int)r.acts.back().type); TEST_ASSERT_EQUAL(1, r.acts.back().arg);
    r.m.apUp = true; r.tick(0); r.ok(); TEST_ASSERT_EQUAL(0, r.acts.back().arg);
    r.down(); r.down(); r.ok();                                 // Neues AP-Passwort
    TEST_ASSERT_EQUAL((int)Scr::NewPwConfirm, (int)r.menu.screen());
    r.down(); r.ok();
    TEST_ASSERT_EQUAL((int)ActType::NewApPass, (int)r.acts.back().type);
    TEST_ASSERT_EQUAL((int)Scr::Creds, (int)r.menu.screen());
    TEST_ASSERT_TRUE(has(r.text(), "generated"));
    strcpy(r.m.apPass, "OLDPASSWORD1"); r.tick(10);
    TEST_ASSERT_TRUE(has(r.text(), "generated"));
    strcpy(r.m.apPass, "NEWPASSWORD2"); r.tick(10);
    TEST_ASSERT_TRUE(has(r.text(), "NEWPASSWORD2"));
    Rig m; m.enter(2, 1); TEST_ASSERT_EQUAL((int)ActType::MeshTest, (int)m.acts.back().type);
    Rig e; e.enter(1, 4); TEST_ASSERT_EQUAL((int)Scr::Setup, (int)e.menu.screen());
    TEST_ASSERT_EQUAL((int)ActType::SetAp, (int)e.acts.back().type);
}

void test_credentials_only_on_creds_screen() {
    Rig r; strcpy(r.m.apPass, "SecretPw12345"); r.tick(10);
    TEST_ASSERT_FALSE(has(r.text(), "Secret"));
    r.enter(1, 2); TEST_ASSERT_EQUAL((int)Scr::Creds, (int)r.menu.screen());
    TEST_ASSERT_TRUE(r.menu.wantsCreds());
    TEST_ASSERT_TRUE(has(r.text(), "SecretPw12345"));
    r.env.add(AlarmType::Deviation, Severity::Alert, 5, true); r.tick(0);          // popup covers it
    TEST_ASSERT_FALSE(has(r.text(), "Secret"));
    r.ok(); r.back(); TEST_ASSERT_FALSE(r.menu.wantsCreds());
    TEST_ASSERT_FALSE(has(r.text(), "Secret"));
}

void test_buzzer() {
    Rig r; r.m.buzMaxS = 10; r.m.buzMinSev = 2; r.tick(0);
    TEST_ASSERT_EQUAL(0, r.menu.buzzerHz(r.now));
    r.env.add(AlarmType::Deviation, Severity::Alert, 5, true); r.tick(0);       // below minSev
    TEST_ASSERT_EQUAL(0, r.menu.buzzerHz(r.now));
    r.m.buzMinSev = 1; r.tick(0);
    int on = 0; for (int i = 0; i < 40; i++) { if (r.menu.buzzerHz(r.now)) on++; r.now += 50; }
    TEST_ASSERT_TRUE(on > 0 && on < 20);                                        // slow pulses
    r.env.add(AlarmType::Deviation, Severity::Level2, 6, true); r.tick(0);
    bool a = false, b = false;
    for (int i = 0; i < 40; i++) { int f = r.menu.buzzerHz(r.now); if (f == 2600) a = true; if (f == 1800) b = true; TEST_ASSERT_TRUE_MESSAGE(f != 0, "Level2 must be continuous"); r.now += 25; }
    TEST_ASSERT_TRUE(a && b);
    r.tick(11000);                                                              // max duration per event exceeded
    TEST_ASSERT_EQUAL(0, r.menu.buzzerHz(r.now));
    r.env.add(AlarmType::Rocof, Severity::Level2, 20, true); r.tick(0);         // a new event sounds again
    TEST_ASSERT_TRUE(r.menu.buzzerHz(r.now) > 0);
    r.m.buzOn = false; r.tick(0); TEST_ASSERT_EQUAL(0, r.menu.buzzerHz(r.now));
    r.m.buzOn = true; r.tick(0); TEST_ASSERT_TRUE(r.menu.buzzerHz(r.now) > 0);
    r.press(Btn::Mute, Ev::Long); TEST_ASSERT_EQUAL(0, r.menu.buzzerHz(r.now)); // ack silences at once
}

void test_buzzer_restarts_on_escalation() {
    Rig r; r.m.buzMaxS = 10; r.m.buzMinSev = 1; r.tick(0);
    r.env.add(AlarmType::Deviation, Severity::Alert, 5, true); r.tick(0);
    r.tick(11000); TEST_ASSERT_EQUAL(0, r.menu.buzzerHz(r.now));
    r.env.ev.back().sev = Severity::Level1; r.tick(0);
    bool any = false; for (int i = 0; i < 20; i++) { if (r.menu.buzzerHz(r.now)) any = true; r.now += 20; }
    TEST_ASSERT_TRUE(any);
}

void test_main_screen() {
    Rig r; r.m.limAlert = 0.8f; r.tick(0);
    std::string t = r.text();
    TEST_ASSERT_TRUE(has(t, "-800mHz")); TEST_ASSERT_TRUE(has(t, "+800mHz")); TEST_ASSERT_TRUE(has(t, "50.012 Hz"));
    const std::string dark(49, '0'), lit(49, '2');
    r.m.fDisplay = 50.8f; r.tick(0); TEST_ASSERT_TRUE(barPixels(r.scr()) == dark + "22" + lit);   // the limit fills one side
    r.m.fDisplay = 49.2f; r.tick(0); TEST_ASSERT_TRUE(barPixels(r.scr()) == lit + "22" + dark);
    r.m.fDisplay = 59.0f; r.tick(0); TEST_ASSERT_TRUE(barPixels(r.scr()) == dark + "22" + lit);   // far beyond: clamped
    r.m.signalValid = false; r.tick(0); TEST_ASSERT_TRUE(has(r.text(), "No signal"));
    Rig q; q.m.signalValid = false; q.m.everValid = false; q.m.upS = 2; q.menu.update(q.m, q.now);
    TEST_ASSERT_TRUE(has(q.text(), "Starting measurement"));
}

void test_every_key_opens_menu() {
    Rig r; r.ok(); r.ok(); TEST_ASSERT_EQUAL((int)Scr::MsgList, (int)r.menu.screen());
    TEST_ASSERT_TRUE(has(r.text(), "No messages"));
    r.back(); TEST_ASSERT_EQUAL((int)Scr::MenuRoot, (int)r.menu.screen());
    r.back(); TEST_ASSERT_EQUAL((int)Scr::Main, (int)r.menu.screen());
    r.up(); TEST_ASSERT_EQUAL((int)Scr::MenuRoot, (int)r.menu.screen()); r.back();
    r.down(); TEST_ASSERT_EQUAL((int)Scr::MenuRoot, (int)r.menu.screen()); TEST_ASSERT_EQUAL(0, r.menu.cursor());
}

void test_standby() {
    const Btn keys[] = {Btn::Up, Btn::Down, Btn::Mute};
    for (Btn k : keys) {
        Rig r; r.ok(); r.up(); r.ok();                      // last entry: one step up from the first
        TEST_ASSERT_TRUE(r.menu.standby());
        TEST_ASSERT_EQUAL((int)ActType::Standby, (int)r.acts.back().type); TEST_ASSERT_EQUAL(1, r.acts.back().arg);
        TEST_ASSERT_TRUE(has(r.text(), "Disconnecting..."));
        r.m.staUp = r.m.mqttConnected = false; r.tick(10); r.dump("Standby");
        TEST_ASSERT_TRUE(has(r.text(), "Ready to unplug"));
        r.env.add(AlarmType::Signal, Severity::Level2, r.m.upS, true);
        r.tick(600000);                                     // no timeout, no popup, no buzzer
        TEST_ASSERT_TRUE(r.menu.standby()); TEST_ASSERT_FALSE(r.menu.popupVisible());
        TEST_ASSERT_EQUAL(0, r.menu.buzzerHz(r.now));
        r.env.ev.back().acked = true;
        r.press(k);
        TEST_ASSERT_FALSE(r.menu.standby()); TEST_ASSERT_EQUAL((int)Scr::Main, (int)r.menu.screen());
        TEST_ASSERT_EQUAL((int)ActType::Standby, (int)r.acts.back().type); TEST_ASSERT_EQUAL(0, r.acts.back().arg);
    }
}

void test_message_detail_follows_event() {
    Rig r;
    for (int i = 0; i < 6; i++) r.env.add(AlarmType::Deviation, Severity::Alert, 10 + i, false, true);
    r.tick(0); r.ok(); r.ok(); r.down(); r.down(); r.down(); r.ok();    // menu, list; detail of the 4th newest
    TEST_ASSERT_EQUAL((int)Scr::MsgDetail, (int)r.menu.screen());
    TEST_ASSERT_TRUE(has(r.text(), "4/6"));
    r.env.add(AlarmType::Rocof, Severity::Alert, 30, false, true); r.tick(1100);
    TEST_ASSERT_TRUE(has(r.text(), "5/7"));                      // moved down by one, same event
}

void test_ota_screen() {
    Rig r; r.m.otaActive = true; r.tick(0);
    TEST_ASSERT_TRUE(has(r.text(), "Update running"));
    r.env.add(AlarmType::Deviation, Severity::Level2, 1, true); r.tick(0);       // alarm still wins and the buzzer works
    TEST_ASSERT_TRUE(r.menu.popupVisible()); TEST_ASSERT_TRUE(r.menu.buzzerHz(r.now) > 0);
}

// ---------------------------------------------------------------- random walk

static uint64_t rs = 0x9E3779B97F4A7C15ull;
static uint32_t rnd() { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return (uint32_t)(rs >> 16); }

static void fill(char* d, size_t n, int mode) {
    static const char* pool[] = {"ÄÖÜäöüß°µ", "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789", "\xC3\x28\xFF\xFE\x01\x08", "€€€€", "x", "", "\\~|"};
    d[0] = 0;
    size_t len = mode == 0 ? rnd() % n : n - 1;
    while (strlen(d) + 70 < len || (strlen(d) + 12 < len && mode == 0)) strncat(d, pool[rnd() % 7], n - strlen(d) - 1);
    if (mode == 1) while (strlen(d) + 1 < n) strncat(d, "Ä", n - strlen(d) - 1);
}

void test_random_walk_million_inputs() {
    Rig r;
    const char* pw = "ZqXk7PdW9m#Rv";
    strcpy(r.m.apPass, pw);
    r.now = 0xFFFFFF00u - 5000;                                  // the millisecond counter wraps during the run
    uint64_t inputs = 0, steps = 0;
    int maxDepth = 0; bool sawCreds = false, sawPopup = false, sawDetail = false;
    while (inputs < 1000000) {
        steps++;
        uint32_t op = rnd() % 100;
        if (op < 60) {
            Btn b = (Btn)(rnd() % 3); Ev t = (Ev)(rnd() % 6);
            r.menu.onButton(BtnEvent{b, t, (uint8_t)(rnd() % 101)}, r.now);
            inputs++;
            size_t before = r.env.ev.size();
            r.drain();
            if (r.env.ev.size() != before) TEST_FAIL_MESSAGE("event count changed by an action");
        } else if (op < 78) {
            r.now += rnd() % 10 == 0 ? rnd() % 60000 : rnd() % 700;
        } else if (op < 86) {
            if (r.env.ev.size() < 999) {
                static const AlarmType ty[] = {AlarmType::Signal, AlarmType::Rocof, AlarmType::Deviation};
                r.env.add(ty[rnd() % 3], (Severity)(1 + rnd() % 3), r.m.upS - (rnd() % 100), rnd() % 2, rnd() % 4 == 0, (rnd() % 5) ? 49.0f + (rnd() % 3000) / 1000.0f : 0.0f);
            } else if (rnd() % 20 == 0) r.env.ev.erase(r.env.ev.begin(), r.env.ev.begin() + 500);
            if (rnd() % 10 == 0) r.env.ev.clear();
        } else if (op < 90) {
            if (!r.env.ev.empty()) {
                auto& e = r.env.ev[rnd() % r.env.ev.size()];
                if (rnd() % 2) { if (e.sev != Severity::Level2) e.sev = (Severity)((int)e.sev + 1); } else { e.active = false; e.endUp = e.startUp + rnd() % 100000; }
            }
        } else {
            Model& m = r.m;
            m.signalValid = rnd() % 2; m.everValid = rnd() % 2; m.measureRunning = rnd() % 2; m.otaActive = rnd() % 8 == 0;
            static const float fv[] = {50.0f, 49.0f, 52.5f, 0.0f, -1e30f, 1e30f, 0.0f / 0.0f, 1.0f / 0.0f, 50.2f, 49.99f};
            m.fDisplay = fv[rnd() % 10]; m.rocof = fv[rnd() % 10];
            m.limAlert = (rnd() % 3) ? fv[rnd() % 10] : 0.2f;
            m.heapFree = rnd(); m.heapMin = rnd(); m.bootCount = (uint16_t)rnd();
            m.epoch0 = rnd() % 2 ? 1760000000u : 0; m.timeSynced = rnd() % 2; r.env.synced = rnd() % 4 != 0;
            m.net = (NetMode)(rnd() % 4); m.staUp = rnd() % 2; m.apUp = rnd() % 2; m.mesh = (MeshMode)(rnd() % 5);
            m.rssi = (int8_t)rnd(); m.apClients = (uint8_t)rnd(); m.meshSent = rnd(); m.meshFailed = rnd(); m.meshLastOkUp = rnd();
            m.meshQueued = (uint8_t)rnd(); m.mqttEnabled = rnd() % 2; m.mqttConnected = rnd() % 2; m.lcdAscii = rnd() % 2;
            m.buzOn = rnd() % 2; m.buzMinSev = 1 + rnd() % 3; m.buzMaxS = 5 + rnd() % 600;
            fill(m.ssid, sizeof m.ssid, rnd() % 2); fill(m.ip, sizeof m.ip, rnd() % 2); fill(m.apSsid, sizeof m.apSsid, rnd() % 2);
            fill(m.apIp, sizeof m.apIp, rnd() % 2); fill(m.meshNode, sizeof m.meshNode, rnd() % 2); fill(m.meshError, sizeof m.meshError, rnd() % 2);
            fill(m.version, sizeof m.version, rnd() % 2); fill(m.devName, sizeof m.devName, rnd() % 2); fill(m.resetReason, sizeof m.resetReason, rnd() % 2);
        }
        // uptime: usually consistent with the clock, sometimes extreme
        r.m.upS = rnd() % 200 == 0 ? (rnd() % 2 ? 0xFFFFFFFFu : rnd()) : r.now / 1000;
        strcpy(r.m.apPass, pw);
        r.m.eventGen = (uint32_t)steps;
        r.menu.update(r.m, r.now);
        Screen s; r.menu.render(s, r.now);
        for (int rr = 0; rr < ROWS; rr++) for (int c = 0; c < COLS; c++)
            if (!validCell(s.cell[rr][c])) { printf("bad cell %02x at %d,%d screen %d\n", s.cell[rr][c], rr, c, (int)r.menu.screen()); TEST_FAIL_MESSAGE("invalid LCD code"); }
        if (r.menu.depth() < 1 || r.menu.depth() > 8) TEST_FAIL_MESSAGE("depth");
        if (r.menu.depth() > maxDepth) maxDepth = r.menu.depth();
        if (r.menu.wantsCreds()) sawCreds = true;
        if (r.menu.popupVisible()) sawPopup = true;
        if (r.menu.screen() == Scr::MsgDetail) sawDetail = true;
        if (!r.menu.wantsCreds() || r.menu.popupVisible()) {
            std::string t = allText(s);
            for (size_t i = 0; i + 5 <= strlen(pw); i++)
                if (t.find(std::string(pw + i, 5)) != std::string::npos) { printf("%s", t.c_str()); TEST_FAIL_MESSAGE("password leaked"); }
        }
    }
    printf("\nrandom walk: %llu inputs, %llu steps, max depth %d, creds=%d popup=%d detail=%d\n", (unsigned long long)inputs, (unsigned long long)steps, maxDepth, sawCreds, sawPopup, sawDetail);
    TEST_ASSERT_TRUE(sawCreds && sawPopup && sawDetail);
}

void test_buzzer_ends_with_many_unacked() {
    FakeEnv env; AlarmWatch w; uint32_t now = 1000;
    for (int i = 0; i < 64; i++) env.add(AlarmType::Deviation, Severity::Level2, i, false);
    TEST_ASSERT_TRUE(w.scan(env, now));
    for (int i = 0; i < 70; i++) { now += 1000; TEST_ASSERT_FALSE(w.scan(env, now)); w.buzzerHz(now, true, 1, 60); }
    TEST_ASSERT_EQUAL(0, w.buzzerHz(now, true, 1, 60));
    // still silent after the millisecond counter wrapped
    now += 0xFFFFFFFFu - 69000u; w.scan(env, now);
    TEST_ASSERT_EQUAL(0, w.buzzerHz(now, true, 1, 60));
}

// millis() passes 2^31 after 24.9 days and wraps after 49.7 days.
static void test_runs_for_months() {
    Rig r;
    for (int day = 1; day <= 120; day++) {
        r.tick(86400000u);
        TEST_ASSERT_TRUE(has(r.text(), "50.012"));
        r.ok(); TEST_ASSERT_TRUE(has(r.text(), "Messages"));
        r.back(); TEST_ASSERT_TRUE(has(r.text(), "50.012"));
    }
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_conversion);
    RUN_TEST(test_lines_always_20_cells);
    RUN_TEST(test_scroll_after_one_second);
    RUN_TEST(test_buttons_short_and_long);
    RUN_TEST(test_buttons_debounce_bounce);
    RUN_TEST(test_buttons_repeat);
    RUN_TEST(test_buttons_chord);
    RUN_TEST(test_golden_screens);
    RUN_TEST(test_bar_graph);
    RUN_TEST(test_popup_returns_to_exact_screen);
    RUN_TEST(test_popup_shows_most_severe_and_count_and_ended);
    RUN_TEST(test_popup_new_and_escalated_events);
    RUN_TEST(test_timeouts);
    RUN_TEST(test_confirmation_defaults_and_cancelled_by_alarm);
    RUN_TEST(test_factory_reset_chord);
    RUN_TEST(test_actions);
    RUN_TEST(test_credentials_only_on_creds_screen);
    RUN_TEST(test_buzzer);
    RUN_TEST(test_buzzer_restarts_on_escalation);
    RUN_TEST(test_main_screen);
    RUN_TEST(test_every_key_opens_menu);
    RUN_TEST(test_standby);
    RUN_TEST(test_message_detail_follows_event);
    RUN_TEST(test_ota_screen);
    RUN_TEST(test_buzzer_ends_with_many_unacked);
    RUN_TEST(test_runs_for_months);
    RUN_TEST(test_random_walk_million_inputs);
    return UNITY_END();
}
