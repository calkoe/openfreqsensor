#include "ui_menu.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

namespace ui {

namespace {

int clampInt(float x, int lo, int hi) {
    if (x != x) return 0;
    if (x < (float)lo) return lo;
    if (x > (float)hi) return hi;
    return (int)lroundf(x);
}
float clampF(float x, float lo, float hi) {
    if (x != x) return 0;
    return x < lo ? lo : (x > hi ? hi : x);
}

void fmtDur(char* o, size_t n, uint32_t s) {
    if (s < 60) snprintf(o, n, "%us", (unsigned)s);
    else if (s < 3600) snprintf(o, n, "%um%02us", (unsigned)(s / 60), (unsigned)(s % 60));
    else if (s < 86400) snprintf(o, n, "%uh%02um", (unsigned)(s / 3600), (unsigned)(s % 3600 / 60));
    else snprintf(o, n, "%ud%02uh", (unsigned)(s / 86400), (unsigned)(s % 86400 / 3600));
}
void fmtAgeLong(char* o, size_t n, uint32_t s) {
    if (s < 60) snprintf(o, n, "%u s ago", (unsigned)s);
    else if (s < 3600) snprintf(o, n, "%u min ago", (unsigned)(s / 60));
    else if (s < 86400) snprintf(o, n, "%u h ago", (unsigned)(s / 3600));
    else snprintf(o, n, "%u d ago", (unsigned)(s / 86400));
}
void fmtAgeShort(char* o, size_t n, uint32_t s) {
    if (s < 60) snprintf(o, n, "%us", (unsigned)s);
    else if (s < 3600) snprintf(o, n, "%um", (unsigned)(s / 60));
    else if (s < 86400) snprintf(o, n, "%uh", (unsigned)(s / 3600));
    else snprintf(o, n, "%ud", (unsigned)(s / 86400));
}
void fmtLim(char* o, size_t n, float lim) {
    if (lim < 1.0f) snprintf(o, n, "%dmHz", clampInt(lim * 1000.0f, 0, 999));
    else snprintf(o, n, "%.1fHz", (double)clampF(lim, 0, 99.9f));
}
uint32_t hashStr(const char* s) { uint32_t h = 2166136261u; while (*s) { h ^= (uint8_t)*s++; h *= 16777619u; } return h; }

const char* sevName(ofs::Severity s) {
    switch (s) { case ofs::Severity::Alert: return "Alert"; case ofs::Severity::Level1: return "Level 1"; case ofs::Severity::Level2: return "Level 2"; default: return "-"; }
}
const char* sevShort(ofs::Severity s) {
    switch (s) { case ofs::Severity::Alert: return "AL"; case ofs::Severity::Level1: return "L1"; case ofs::Severity::Level2: return "L2"; default: return "--"; }
}
const char* typeName(ofs::AlarmType t) {
    switch (t) { case ofs::AlarmType::Signal: return "No signal"; case ofs::AlarmType::Rocof: return "RoCoF"; case ofs::AlarmType::Deviation: return "Deviation"; default: return "Unknown"; }
}
const char* typeShort(ofs::AlarmType t) {
    switch (t) { case ofs::AlarmType::Signal: return "Sig"; case ofs::AlarmType::Rocof: return "RoC"; case ofs::AlarmType::Deviation: return "Dev"; default: return "---"; }
}
const char* netText(NetMode m) {
    switch (m) { case NetMode::Online: return "Connected"; case NetMode::Connecting: return "Connecting..."; case NetMode::Fallback: return "Unreachable"; default: return "Not set up"; }
}
const char* meshText(MeshMode m) {
    switch (m) { case MeshMode::Idle: return "Ready"; case MeshMode::Connecting: return "Connect..."; case MeshMode::Sending: return "Sending..."; case MeshMode::Error: return "Error"; default: return "Off"; }
}

const char* const kRoot[] = {"Messages", "WiFi / AP", "MeshCore", "System", "Standby"};
const char* const kWifi[] = {"Status", nullptr /* access point */, "Credentials", "New AP password", "Setup"};
const char* const kMesh[] = {"Status", "Test message"};
const char* const kSys[] = {"Info", "Restart", "Factory reset"};

}  // namespace

// ------------------------------------------------------------------ state

void Menu::push(Scr id, uint32_t now, uint32_t arg) {
    if (depth_ < MAX_DEPTH) st_[depth_++] = Frame{id, 0, 0, 0, arg};
    lastInput_ = now; scrollEpoch_ = now; chordPct_ = 0;
}
void Menu::pop(uint32_t now) {
    if (depth_ > 1) depth_--;
    lastInput_ = now; scrollEpoch_ = now; chordPct_ = 0;
}
void Menu::toMain(uint32_t now) { depth_ = 1; lastInput_ = now; scrollEpoch_ = now; chordPct_ = 0; credsWait_ = false; }

void Menu::post(ActType t, uint32_t arg) {
    if (qn_ >= 4) { for (int i = 1; i < 4; i++) q_[i - 1] = q_[i]; qn_ = 3; }
    q_[qn_++] = Action{t, arg};
}
bool Menu::popAction(Action& a) {
    if (!qn_) return false;
    a = q_[0];
    for (int i = 1; i < qn_; i++) q_[i - 1] = q_[i];
    qn_--;
    return true;
}

void Menu::showToast(const char* a, const char* b, uint32_t now, uint32_t ms) {
    snprintf(toast_[0], sizeof toast_[0], "%s", a);
    snprintf(toast_[1], sizeof toast_[1], "%s", b);
    toastUntil_ = now + ms;
    toastOn_ = true;
}

void Menu::actionResult(ActType t, bool ok, uint32_t now) {
    if (t == ActType::MeshTest) {
        if (ok) showToast("Test message", "is being sent", now);
        else showToast("MeshCore", "not available", now);
    }
}

void Menu::onTrigger(uint32_t now) {
    armed_ = true;
    swallow_ = true;
    toastOn_ = false;
    while (depth_ > 1 && isConfirm(top().id)) depth_--;   // confirmations are cancelled
    chordPct_ = 0;
    (void)now;
}

int Menu::itemCount(Scr id) {
    switch (id) {
        case Scr::MenuRoot: return 5;
        case Scr::WifiMenu: return 5;
        case Scr::MeshMenu: return 2;
        case Scr::SysMenu: return 3;
        case Scr::MsgList: { size_t n = env_.eventCount(); return n > 30000 ? 30000 : (int)n; }
        default: return 0;
    }
}

// ------------------------------------------------------------------ update

void Menu::update(const Model& in, uint32_t now) {
    m_ = in;
    sanitize(m_.ssid, sizeof m_.ssid, in.ssid); sanitize(m_.ip, sizeof m_.ip, in.ip);
    sanitize(m_.apSsid, sizeof m_.apSsid, in.apSsid); sanitize(m_.apIp, sizeof m_.apIp, in.apIp);
    sanitize(m_.meshNode, sizeof m_.meshNode, in.meshNode); sanitize(m_.meshError, sizeof m_.meshError, in.meshError);
    sanitize(m_.apPass, sizeof m_.apPass, in.apPass);
    sanitize(m_.version, sizeof m_.version, in.version); sanitize(m_.devName, sizeof m_.devName, in.devName);
    sanitize(m_.resetReason, sizeof m_.resetReason, in.resetReason);
    if (!started_) { started_ = true; startMs_ = now; lastInput_ = now; scrollEpoch_ = now; lastScan_ = now; lastGen_ = in.eventGen; }
    if (!wantsCreds()) memset(m_.apPass, 0, sizeof m_.apPass);   // never keep it elsewhere

    if (toastOn_ && (int32_t)(toastUntil_ - now) <= 0) toastOn_ = false;
    bool scanned = false;
    if (standby_) { lastInput_ = now; rescan_ = true; return; }
    if (rescan_ || in.eventGen != lastGen_ || now - lastScan_ >= 1000) {
        lastGen_ = in.eventGen; rescan_ = false; lastScan_ = now; scanned = true;
        if (alarm_.scan(env_, now)) onTrigger(now);
    }
    if (armed_ && alarm_.summary().unacked == 0) { armed_ = false; lastInput_ = now; scrollEpoch_ = now; }

    if (scanned) for (int i = 0; i < depth_; i++) if (st_[i].id == Scr::MsgList || st_[i].id == Scr::MsgDetail) relocate(st_[i]);

    if (credsWait_) {
        if (wantsCreds() && m_.apPass[0] && credsOldHash_ == 0) credsOldHash_ = hashStr(m_.apPass);
        if ((int32_t)(now - credsWaitUntil_) >= 0 || (credsOldHash_ && m_.apPass[0] && hashStr(m_.apPass) != credsOldHash_)) credsWait_ = false;
    }

    if (popupVisible()) { lastInput_ = now; return; }   // timeouts are frozen meanwhile
    if (depth_ > 1) {
        uint32_t idle = now - lastInput_;
        Scr id = top().id;
        uint32_t limit = isConfirm(id) ? CONFIRM_TIMEOUT_MS : (id == Scr::Creds ? CREDS_TIMEOUT_MS : MENU_TIMEOUT_MS);
        if (idle >= limit) { if (isConfirm(id)) pop(now); else toMain(now); }
    }
}

void Menu::relocate(Frame& f) {
    int n = itemCount(Scr::MsgList);
    f.page = 0;
    if (n == 0) { f.cur = 0; f.top = 0; return; }
    if (f.cur >= n) f.cur = (int16_t)(n - 1);
    if (f.cur < 0) f.cur = 0;
    ofs::AlarmEvent e;
    bool found = false;
    if (env_.eventAt((size_t)f.cur, e) && (e.id == f.arg || f.arg == 0)) { f.arg = e.id; found = true; }
    for (int d = 1; !found && d <= 16; d++) {
        for (int sgn = -1; sgn <= 1; sgn += 2) {
            int k = f.cur + sgn * d;
            if (k < 0 || k >= n) continue;
            if (env_.eventAt((size_t)k, e) && e.id == f.arg) { f.cur = (int16_t)k; found = true; break; }
        }
    }
    if (!found) {
        if (f.id == Scr::MsgDetail) f.page = 1;        // vanished from the ring
        else if (env_.eventAt((size_t)f.cur, e)) f.arg = e.id;
    }
    if (f.cur < f.top) f.top = f.cur;
    if (f.cur > f.top + 3) f.top = (int16_t)(f.cur - 3);
    if (f.top < 0) f.top = 0;
}

// ------------------------------------------------------------------ input

void Menu::navigate(Frame& f, int dir, uint32_t now) {
    switch (f.id) {
        case Scr::Main: push(Scr::MenuRoot, now); return;
        case Scr::MenuRoot: case Scr::WifiMenu: case Scr::MeshMenu: case Scr::SysMenu: case Scr::MsgList: {
            int n = itemCount(f.id);
            if (n <= 0) return;
            int c = f.cur + dir;
            if (c < 0) c = n - 1;
            if (c >= n) c = 0;
            f.cur = (int16_t)c;
            if (f.cur < f.top) f.top = f.cur;
            if (f.cur > f.top + 3) f.top = (int16_t)(f.cur - 3);
            if (f.top < 0) f.top = 0;
            if (f.id == Scr::MsgList) { ofs::AlarmEvent e; f.arg = env_.eventAt((size_t)f.cur, e) ? e.id : 0; }
            scrollEpoch_ = now;
            return;
        }
        case Scr::MsgDetail: {
            int n = itemCount(Scr::MsgList);
            int c = f.cur + dir;
            if (c < 0 || c >= n) return;
            ofs::AlarmEvent e;
            if (!env_.eventAt((size_t)c, e)) return;
            f.cur = (int16_t)c; f.arg = e.id; f.page = 0; scrollEpoch_ = now;
            return;
        }
        case Scr::SysInfo: case Scr::Setup: {
            int c = f.cur + dir;
            if (c < 0 || c > 2) return;
            f.cur = (int16_t)c; scrollEpoch_ = now;
            return;
        }
        case Scr::NewPwConfirm: case Scr::Reboot: f.cur = f.cur ? 0 : 1; return;
        default: return;
    }
}

void Menu::select(uint32_t now) {
    Frame& f = top();
    switch (f.id) {
        case Scr::Main: push(Scr::MenuRoot, now); return;
        case Scr::MenuRoot: {
            static const Scr t[4] = {Scr::MsgList, Scr::WifiMenu, Scr::MeshMenu, Scr::SysMenu};
            if (f.cur == 4) { standby_ = true; toMain(now); post(ActType::Standby, 1); return; }
            Scr id = t[f.cur & 3];
            push(id, now);
            if (id == Scr::MsgList) relocate(top());
            return;
        }
        case Scr::MsgList: {
            ofs::AlarmEvent e;
            if (itemCount(Scr::MsgList) > 0 && env_.eventAt((size_t)f.cur, e)) {
                int16_t c = f.cur;
                push(Scr::MsgDetail, now, e.id);
                top().cur = c;
            }
            return;
        }
        case Scr::WifiMenu:
            switch (f.cur) {
                case 0: push(Scr::WifiStatus, now); break;
                case 1: post(ActType::SetAp, m_.apUp ? 0 : 1); break;
                case 2: push(Scr::Creds, now); break;
                case 3: push(Scr::NewPwConfirm, now); break;
                default: push(Scr::Setup, now); if (!m_.apUp) post(ActType::SetAp, 1); break;
            }
            return;
        case Scr::MeshMenu:
            if (f.cur == 0) push(Scr::MeshStatus, now); else post(ActType::MeshTest, 0);
            return;
        case Scr::SysMenu:
            push(f.cur == 0 ? Scr::SysInfo : (f.cur == 1 ? Scr::Reboot : Scr::FactoryReset), now);
            return;
        case Scr::NewPwConfirm:
            if (f.cur == 1) {
                post(ActType::NewApPass, 0);
                pop(now);                                  // back to the WLAN menu, then show the result
                push(Scr::Creds, now);
                credsWait_ = true; credsWaitUntil_ = now + 4000; credsOldHash_ = 0;
            } else pop(now);
            return;
        case Scr::Reboot:
            if (f.cur == 1) { post(ActType::Reboot, 0); pop(now); showToast("Restart", "in progress...", now, 5000); }
            else pop(now);
            return;
        case Scr::FactoryReset: return;                    // only the UP+DOWN chord confirms
        default: pop(now); return;
    }
}

void Menu::onButton(const BtnEvent& e, uint32_t now) {
    lastInput_ = now;
    if (standby_) {
        if (e.type == Ev::Short || e.type == Ev::Long || e.type == Ev::Repeat || e.type == Ev::ChordDone) {
            standby_ = false;
            toMain(now);
            post(ActType::Standby, 0);
        }
        return;
    }
    if (popupVisible()) {
        if (e.btn == Btn::Mute && (e.type == Ev::Short || e.type == Ev::Long)) {
            uint32_t id = e.type == Ev::Long ? 0 : alarm_.summary().top.id;
            post(ActType::Ack, id);
            alarm_.ignore(id, now + 1500, now);
            lastScan_ = now;
            if (alarm_.scan(env_, now)) onTrigger(now);
            if (armed_ && alarm_.summary().unacked == 0) { armed_ = false; }
            lastInput_ = now; scrollEpoch_ = now;
        }
        return;                                            // every other press is consumed
    }
    if (e.type == Ev::ChordProgress || e.type == Ev::ChordDone || e.type == Ev::ChordCancel) {
        if (m_.otaActive || toastOn_) return;
        if (top().id != Scr::FactoryReset) return;
        if (e.type == Ev::ChordProgress) chordPct_ = e.pct;
        else if (e.type == Ev::ChordCancel) chordPct_ = 0;
        else { chordPct_ = 100; post(ActType::FactoryReset, 0); showToast("Factory reset", "in progress...", now, 10000); pop(now); }
        return;
    }
    if (toastOn_) { toastOn_ = false; return; }   // dismissing press is consumed
    if (m_.otaActive) return;
    if (e.btn == Btn::Mute) {
        if (e.type == Ev::Long) { if (depth_ > 1) pop(now); }
        else if (e.type == Ev::Short) select(now);
        return;
    }
    if (e.type == Ev::Short || e.type == Ev::Repeat) navigate(top(), e.btn == Btn::Up ? -1 : 1, now);
}

// ------------------------------------------------------------------ render

void Menu::render(Screen& s, uint32_t now) {
    s.clear();
    s.ascii = m_.lcdAscii;
    if (standby_) { renderStandby(s); return; }
    if (popupVisible()) { renderPopup(s, now); return; }
    if (toastOn_) { s.center(1, toast_[0]); s.center(2, toast_[1]); return; }
    if (m_.otaActive) {
        s.center(0, "Firmware update");
        s.center(1, "Update running");
        s.center(2, "Do not unplug");
        return;
    }
    if (started_ && now - startMs_ < 2000) {
        s.center(0, "OpenFreqSensor 2");
        char v[24]; snprintf(v, sizeof v, "Version %s", m_.version);
        s.center(1, v);
        s.center(3, "Starting...");
        return;
    }
    Frame& f = top();
    switch (f.id) {
        case Scr::Main: renderMain(s, now); break;
        case Scr::MenuRoot: case Scr::WifiMenu: case Scr::MeshMenu: case Scr::SysMenu: renderList(s, f, now); break;
        case Scr::MsgList: renderMsgList(s, f, now); break;
        case Scr::MsgDetail: renderDetail(s, f, now); break;
        case Scr::WifiStatus: renderWifiStatus(s, now); break;
        case Scr::Creds: renderCreds(s, now); break;
        case Scr::Setup: renderSetup(s, f, now); break;
        case Scr::MeshStatus: renderMeshStatus(s, now); break;
        case Scr::SysInfo: renderSysInfo(s, f, now); break;
        case Scr::NewPwConfirm: case Scr::Reboot: renderConfirm(s, f, now); break;
        case Scr::FactoryReset: renderFactory(s); break;
    }
}

// Bar graph, 100 pixels wide, scaled to the alert limit. Pixels 49 and 50 (on both sides of
// the gap between cell 9 and 10) are always lit: the exact centre, 50 Hz. The bar grows from
// there. A thin line shows the range from the lowest to the highest value of the last 15 min.
// The display has room for four extra glyphs here, so every pattern has its fixed slot.
void Menu::renderBar(Screen& s, float dev, float lim) {
    auto px = [&](float d) { return clampInt(d / lim * 49.0f, -49, 49); };
    auto pos = [&](int p) { return p >= 0 ? 50 + p : 49 + p; };
    const int bar = px(dev), b0 = bar >= 0 ? 50 : 49 + bar, b1 = bar >= 0 ? 50 + bar : 49;
    int r0 = 1, r1 = 0;   // empty
    if (m_.rangeValid) {
        int lo = px(m_.f15Min - 50.0f), hi = px(m_.f15Max - 50.0f);
        if (lo > bar) lo = bar;   // the range is updated less often than the value
        if (hi < bar) hi = bar;
        r0 = pos(lo); r1 = pos(hi);
    }
    auto draw = [&](int c, uint8_t* g) {
        uint8_t thick = 0, thin = 0;
        for (int b = 0; b < 5; b++) {
            const int x = c * 5 + b; const uint8_t bit = (uint8_t)(0x10 >> b);
            if ((x >= b0 && x <= b1) || x == 49 || x == 50) thick |= bit;
            if (x >= r0 && x <= r1) thin |= bit;
        }
        for (int k = 0; k < 8; k++) g[k] = k == 3 ? thick | thin : thick;
    };
    // Slots: centre cells, end of the bar, one end of the range. If the ends need more
    // than that, the outer one is rounded to a whole cell.
    const int tip = (bar >= 0 ? b1 : b0) / 5;
    auto partial = [&](int c) { uint8_t g[8]; draw(c, g); return c != 9 && c != 10 && c != tip && g[3] != 0 && g[3] != 0x1F; };
    if (r0 <= r1 && tip != 9 && tip != 10 && partial(r0 / 5) && partial(r1 / 5) && r0 / 5 != r1 / 5) {
        if (49 - r0 > r1 - 50) r0 = (r0 + 2) / 5 * 5;
        else r1 = (r1 + 3) / 5 * 5 - 1;
    }
    bool rangeSlot = false;
    for (int c = 0; c < COLS; c++) {
        uint8_t g[8]; draw(c, g);
        if (c != 9 && c != 10) {
            if (g[0] == 0x1F) { s.setCell(2, c, FULL_BLOCK); continue; }
            if (g[3] == 0) continue;                                      // blank
            if (g[0] == 0 && g[3] == 0x1F) { s.setCell(2, c, '-'); continue; }   // same row of the ROM font
        }
        const int slot = c == 9 ? G_BLOCK : c == 10 ? G_UNDERLINE
                       : c == tip || rangeSlot ? G_PARTIAL : (rangeSlot = true, G_CURSOR);
        memcpy(s.cg[slot], g, 8);
        s.setCell(2, c, (uint8_t)slot);
    }
}

void Menu::renderMain(Screen& s, uint32_t now) {
    const bool blink = (now / 500) & 1;
    // status icons, right aligned
    if (m_.staUp) s.setCell(0, 16, G_WIFI);
    else if (m_.net == NetMode::Connecting) s.setCell(0, 16, blink ? G_WIFI : ' ');
    else if (m_.apUp) s.setCell(0, 16, 'A');
    if (m_.mqttEnabled) s.setCell(0, 17, m_.mqttConnected ? G_MQTT : (blink ? G_MQTT : ' '));
    if (m_.timeSynced) s.setCell(0, 18, G_CLOCK);
    if (m_.mesh == MeshMode::Idle || m_.mesh == MeshMode::Sending) s.setCell(0, 19, G_BLE);
    else if (m_.mesh == MeshMode::Connecting || m_.mesh == MeshMode::Error) s.setCell(0, 19, blink ? G_BLE : ' ');

    const AlarmWatch::Summary& a = alarm_.summary();
    bool showHint = a.unacked > 0 && ((now / 2000) & 1);
    float lim = (m_.limAlert > 0.001f && m_.limAlert < 100.0f) ? m_.limAlert : 0.2f;

    if (m_.signalValid && m_.fDisplay == m_.fDisplay) {
        float f = clampF(m_.fDisplay, 0, 999.999f);
        s.printf(0, 0, "%.3f Hz", (double)f);
        float dev = f - 50.0f;
        char l[24], r[24];
        snprintf(l, sizeof l, "%+d mHz", clampInt(dev * 1000.0f, -99999, 99999));
        snprintf(r, sizeof r, "%+.2f Hz/s", (double)clampF(m_.rocof, -99.99f, 99.99f));
        s.lr(1, l, r);
        renderBar(s, dev, lim);
        if (showHint) {
            s.linef(3, "! %u unacked", (unsigned)a.unacked);
        } else {
            char lm[16]; fmtLim(lm, sizeof lm, lim);
            char l3[20], r3[20]; snprintf(l3, sizeof l3, "-%s", lm); snprintf(r3, sizeof r3, "+%s", lm);
            s.lr(3, l3, r3);
            s.put(3, 9, "50");   // below the centre line
            s.put(3, 9, "0");
        }
    } else {
        bool noSignal = !m_.settling && (m_.everValid || m_.upS > 15);
        if (m_.measureRunning && noSignal) {
            s.put(0, 0, "No signal");
            s.put(1, 0, "Check mains input");
            s.put(2, 0, "and sensor");
        } else {
            s.put(0, 0, "Starting measurement");
            s.put(1, 0, ((now / 400) % 4 == 0) ? "." : ((now / 400) % 4 == 1) ? ".." : ((now / 400) % 4 == 2) ? "..." : "");
        }
        if (a.unacked > 0) s.linef(3, "! %u unacked", (unsigned)a.unacked);
    }
}

void Menu::label(Scr id, int i, char* out, size_t n) {
    const char* t = "";
    switch (id) {
        case Scr::MenuRoot: t = kRoot[i % 5]; break;
        case Scr::MeshMenu: t = kMesh[i & 1]; break;
        case Scr::SysMenu: t = kSys[i % 3]; break;
        case Scr::WifiMenu:
            if (i == 1) { snprintf(out, n, "Access point: %s", m_.apUp ? "on" : "off"); return; }
            t = kWifi[i % 5];
            break;
        default: break;
    }
    snprintf(out, n, "%s", t);
}

void Menu::renderList(Screen& s, const Frame& f, uint32_t now) {
    int n = itemCount(f.id);
    for (int r = 0; r < ROWS; r++) {
        int i = f.top + r;
        if (i >= n) break;
        char buf[40]; label(f.id, i, buf, sizeof buf);
        s.setCell(r, 0, i == f.cur ? G_CURSOR : ' ');
        if (i == f.cur) s.scroll(r, 1, 18, buf, now, scrollEpoch_); else s.put(r, 1, buf, 18);
    }
    if (f.top > 0) s.setCell(0, 19, '^');
    if (f.top + 4 < n) s.setCell(3, 19, 'v');
}

void Menu::renderMsgList(Screen& s, const Frame& f, uint32_t now) {
    int n = itemCount(Scr::MsgList);
    if (n == 0) {
        s.center(1, "No messages");
        s.center(3, "Hold MUTE: back");
        return;
    }
    for (int r = 0; r < ROWS; r++) {
        int i = f.top + r;
        if (i >= n) break;
        ofs::AlarmEvent e;
        if (!env_.eventAt((size_t)i, e)) break;
        char l[32], rr[12], age[12];
        uint32_t a = m_.upS >= e.startUp ? m_.upS - e.startUp : 0;
        fmtAgeShort(age, sizeof age, a);
        snprintf(l, sizeof l, "%c#%u %s %s", e.acked ? ' ' : '*', (unsigned)e.id, typeShort(e.type), sevShort(e.sev));
        snprintf(rr, sizeof rr, "%s", age);
        s.setCell(r, 0, i == f.cur ? G_CURSOR : ' ');
        s.lr(r, 1, 18, l, rr);
    }
    (void)now;
    if (f.top > 0) s.setCell(0, 19, '^');
    if (f.top + 4 < n) s.setCell(3, 19, 'v');
}

void Menu::renderDetail(Screen& s, Frame& f, uint32_t now) {
    ofs::AlarmEvent e;
    int n = itemCount(Scr::MsgList);
    if (f.page == 1 || f.cur >= n || !env_.eventAt((size_t)f.cur, e) || e.id != f.arg) {
        s.center(1, "Message no longer");
        s.center(2, "available");
        return;
    }
    (void)now;
    s.lr(0, typeName(e.type), sevName(e.sev));
    char t[32], pos[32];
    snprintf(pos, sizeof pos, "%d/%d", f.cur + 1, n);
    LocalTime lt;
    if (m_.epoch0 != 0 && m_.timeSynced && env_.localTime(m_.epoch0 + e.startUp, lt))
        snprintf(t, sizeof t, "%02d.%02d.%02d %02d:%02d", lt.day % 100, lt.mon % 100, lt.year % 100, lt.hour % 100, lt.min % 100);
    else fmtAgeLong(t, sizeof t, m_.upS >= e.startUp ? m_.upS - e.startUp : 0);
    s.lr(1, t, pos);
    if (e.type == ofs::AlarmType::Signal || e.peakHz <= 0.0f) s.line(2, "Peak: no signal");
    else if (e.type == ofs::AlarmType::Rocof) s.linef(2, "Peak %+.2f Hz/s", (double)clampF(e.peakRocof, -99.99f, 99.99f));
    else s.linef(2, "Peak %.3f Hz", (double)clampF(e.peakHz, 0, 999.999f));
    char d[16], l[24];
    uint32_t end = e.active ? m_.upS : e.endUp;
    fmtDur(d, sizeof d, end >= e.startUp ? end - e.startUp : 0);
    snprintf(l, sizeof l, e.active ? "active %s" : "lasted %s", d);
    s.lr(3, l, e.acked ? "acked" : "open");
}

void Menu::renderPopup(Screen& s, uint32_t now) {
    const AlarmWatch::Summary& a = alarm_.summary();
    const ofs::AlarmEvent& e = a.top;
    char l[32];
    snprintf(l, sizeof l, "%s %s", sevName(e.sev), typeName(e.type));
    s.line(0, l);
    if (e.type == ofs::AlarmType::Signal || e.peakHz <= 0.0f) s.line(1, "no signal");
    else if (e.type == ofs::AlarmType::Rocof) s.linef(1, "%+.2f Hz/s", (double)clampF(e.peakRocof, -99.99f, 99.99f));
    else s.linef(1, "%.3f Hz", (double)clampF(e.peakHz, 0, 999.999f));
    char d[16], r[32];
    uint32_t end = e.active ? m_.upS : e.endUp;
    fmtDur(d, sizeof d, end >= e.startUp ? end - e.startUp : 0);
    snprintf(l, sizeof l, e.active ? "active %s" : "ended (%s)", d);
    r[0] = 0;
    if (a.unacked > 1) snprintf(r, sizeof r, "%u open", (unsigned)a.unacked);
    s.lr(2, l, r);
    s.line(3, a.unacked > 1 ? "MUTE:ack hold:all" : "MUTE: acknowledge");
    if (e.active && ((now / 500) & 1)) { s.setCell(0, 19, '!'); }
}

void Menu::renderWifiStatus(Screen& s, uint32_t now) {
    s.put(0, 0, "WiFi: "); s.put(0, 6, netText(m_.net));
    s.put(1, 0, "SSID: "); s.scroll(1, 6, 14, m_.ssid[0] ? m_.ssid : "-", now, scrollEpoch_);
    s.linef(2, "IP: %s", m_.staUp && m_.ip[0] ? m_.ip : "-");
    char l[24], r[16];
    if (m_.staUp) snprintf(l, sizeof l, "%d dBm", (int)m_.rssi); else snprintf(l, sizeof l, "- dBm");
    if (m_.apUp) snprintf(r, sizeof r, "AP on (%u)", (unsigned)m_.apClients); else snprintf(r, sizeof r, "AP off");
    s.lr(3, l, r);
}

void Menu::renderCreds(Screen& s, uint32_t now) {
    if (credsWait_) {
        s.center(1, "New password");
        s.center(2, "being generated...");
        return;
    }
    s.put(0, 0, "SSID: "); s.scroll(0, 6, 14, m_.apSsid[0] ? m_.apSsid : "-", now, scrollEpoch_);
    s.put(1, 0, "Pass: "); s.scroll(1, 6, 14, m_.apPass[0] ? m_.apPass : "-", now, scrollEpoch_);
    char url[48]; snprintf(url, sizeof url, "http://%s", m_.apUp && m_.apIp[0] ? m_.apIp : (m_.ip[0] ? m_.ip : "-"));
    s.scroll(2, 0, 20, url, now, scrollEpoch_);
    if (m_.apUp) s.linef(3, "AP on, clients: %u", (unsigned)m_.apClients);
    else s.line(3, "AP is off!");
}

void Menu::renderSetup(Screen& s, const Frame& f, uint32_t now) {
    char h[16]; snprintf(h, sizeof h, "%d/3", f.cur + 1);
    s.lr(0, "Setup", h);
    switch (f.cur) {
        case 0:
            s.put(1, 0, "Connect phone/PC to:");
            s.scroll(2, 0, 20, m_.apUp && m_.apSsid[0] ? m_.apSsid : "AP starting...", now, scrollEpoch_);
            s.put(3, 0, "Pass: Credentials");
            break;
        case 1: {
            s.put(1, 0, "Open in browser:");
            char url[48]; snprintf(url, sizeof url, "http://%s", m_.apUp && m_.apIp[0] ? m_.apIp : "192.168.4.1");
            s.scroll(2, 0, 20, url, now, scrollEpoch_);
            s.put(3, 0, "enter WiFi there");
            break;
        }
        default:
            s.put(1, 0, netText(m_.net));
            s.scroll(2, 0, 20, m_.ssid[0] ? m_.ssid : "-", now, scrollEpoch_);
            s.linef(3, "IP: %s", m_.staUp && m_.ip[0] ? m_.ip : "none yet");
            break;
    }
}

void Menu::renderMeshStatus(Screen& s, uint32_t now) {
    s.put(0, 0, "MeshCore: "); s.put(0, 10, meshText(m_.mesh));
    if (m_.mesh == MeshMode::Off) { s.put(1, 0, "Enable it in the"); s.put(2, 0, "web settings."); return; }
    s.put(1, 0, "Node: "); s.scroll(1, 6, 14, m_.meshNode[0] ? m_.meshNode : "-", now, scrollEpoch_);
    s.linef(2, "Sent %u Fail %u Q%u", (unsigned)(m_.meshSent % 100000), (unsigned)(m_.meshFailed % 100000), (unsigned)m_.meshQueued);
    if (m_.mesh == MeshMode::Error && m_.meshError[0]) s.scroll(3, 0, 20, m_.meshError, now, scrollEpoch_);
    else if (m_.meshLastOkUp) { char a[16]; fmtAgeLong(a, sizeof a, m_.upS >= m_.meshLastOkUp ? m_.upS - m_.meshLastOkUp : 0); s.linef(3, "Last OK: %s", a); }
    else s.put(3, 0, "Nothing sent yet");
}

void Menu::renderSysInfo(Screen& s, const Frame& f, uint32_t now) {
    char h[16]; snprintf(h, sizeof h, "%d/3", f.cur + 1);
    switch (f.cur) {
        case 0:
            s.lr(0, "System", h);
            s.linef(1, "Version: %s", m_.version);
            s.put(2, 0, "Name: "); s.scroll(2, 6, 14, m_.devName, now, scrollEpoch_);
            s.linef(3, "Boot no.: %u", (unsigned)m_.bootCount);
            break;
        case 1: {
            s.lr(0, "Uptime/heap", h);
            char d[16]; fmtDur(d, sizeof d, m_.upS);
            s.linef(1, "Uptime: %s", d);
            s.linef(2, "Heap free: %u kB", (unsigned)(m_.heapFree / 1024));
            s.linef(3, "Heap min:  %u kB", (unsigned)(m_.heapMin / 1024));
            break;
        }
        default:
            s.lr(0, "Reset/network", h);
            s.put(1, 0, "Reset: "); s.scroll(1, 7, 13, m_.resetReason[0] ? m_.resetReason : "-", now, scrollEpoch_);
            s.linef(2, "IP: %s", m_.staUp && m_.ip[0] ? m_.ip : "-");
            if (m_.staUp) s.linef(3, "WiFi: %d dBm", (int)m_.rssi); else s.line(3, "WiFi: offline");
            break;
    }
}

void Menu::renderConfirm(Screen& s, const Frame& f, uint32_t) {
    if (f.id == Scr::NewPwConfirm) {
        s.put(0, 0, "Generate new AP"); s.put(1, 0, "password?"); s.put(2, 0, "(AP restarts)");
    } else {
        s.put(0, 0, "Restart?"); s.put(1, 0, "Sensor will restart.");
    }
    s.put(3, 1, "No"); s.put(3, 12, "Yes");
    s.setCell(3, f.cur ? 11 : 0, G_CURSOR);
}

void Menu::renderStandby(Screen& s) {
    s.center(0, "Sensor in standby");
    s.center(1, m_.staUp || m_.apUp || m_.mqttConnected ? "Disconnecting..." : "Ready to unplug");
    s.center(2, "Press any key");
    s.center(3, "to activate");
}

void Menu::renderFactory(Screen& s) {
    s.put(0, 0, "Factory reset!");
    s.put(1, 0, "All settings");
    s.put(2, 0, "will be erased.");
    if (chordPct_ == 0) { s.put(3, 0, "Hold UP+DOWN 3s"); return; }
    int cells = chordPct_ * COLS / 100;
    for (int c = 0; c < COLS; c++) s.setCell(3, c, c < cells ? G_BLOCK : G_UNDERLINE);
}

}  // namespace ui
