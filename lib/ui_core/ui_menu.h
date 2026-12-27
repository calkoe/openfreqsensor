// Menu controller: input = button events + Model + time, output = Screen + actions.
#pragma once
#include "ofs_types.h"
#include "ui_alarm.h"
#include "ui_buttons.h"
#include "ui_text.h"

namespace ui {

enum class NetMode : uint8_t { Unconfigured, Connecting, Online, Fallback };
enum class MeshMode : uint8_t { Off, Idle, Connecting, Sending, Error };

// Everything that is displayed (except the event list, see UiEnv).
struct Model {
    // measurement
    bool measureRunning = false;
    bool signalValid = false;      // current estimate is valid
    bool everValid = false;        // a valid value was seen since boot
    bool settling = false;         // signal present, value not stable yet
    float fDisplay = 0;            // Hz
    float rocof = 0;               // Hz/s
    float limAlert = 0.2f;         // Hz, scale of the bar graph
    bool rangeValid = false;       // lowest and highest value of the last 15 min
    float f15Min = 0, f15Max = 0;  // Hz
    uint32_t upS = 0;
    uint32_t epoch0 = 0;           // Unix time at uptime 0, 0 = clock not synced
    // network
    NetMode net = NetMode::Unconfigured;
    bool staUp = false, apUp = false, timeSynced = false;
    uint8_t apClients = 0;
    int8_t rssi = 0;
    char ssid[33] = "", ip[16] = "", apSsid[33] = "", apIp[16] = "";
    bool mqttEnabled = false, mqttConnected = false;
    // mesh
    MeshMode mesh = MeshMode::Off;
    char meshNode[33] = "", meshError[48] = "";
    uint8_t meshQueued = 0;
    uint32_t meshSent = 0, meshFailed = 0, meshLastOkUp = 0;
    // access point password: ONLY filled while Menu::wantsCreds() is true
    char apPass[65] = "";
    // system
    char version[16] = "", devName[33] = "", resetReason[40] = "";
    uint32_t heapFree = 0, heapMin = 0;
    uint16_t bootCount = 0;
    bool otaActive = false;
    // settings
    bool buzOn = true;
    uint16_t buzMaxS = 60;
    uint8_t buzMinSev = 1;
    bool lcdAscii = false;
    // changes whenever an event changed
    uint32_t eventGen = 0;
};

enum class ActType : uint8_t { None, Ack, SetAp, NewApPass, MeshTest, Reboot, FactoryReset, Standby };
struct Action { ActType type = ActType::None; uint32_t arg = 0; };   // Ack: id (0 = all), SetAp, Standby: 1/0

enum class Scr : uint8_t {
    Main, MenuRoot,
    MsgList, MsgDetail,
    WifiMenu, WifiStatus, Creds, NewPwConfirm, Setup,
    MeshMenu, MeshStatus,
    SysMenu, SysInfo, Reboot, FactoryReset,
};

class Menu {
public:
    static constexpr uint32_t MENU_TIMEOUT_MS = 30000, CONFIRM_TIMEOUT_MS = 10000, CREDS_TIMEOUT_MS = 120000;

    explicit Menu(UiEnv& env) : env_(env) {}

    void update(const Model& m, uint32_t nowMs);
    void onButton(const BtnEvent& e, uint32_t nowMs);
    void render(Screen& s, uint32_t nowMs);

    bool popAction(Action& a);
    void actionResult(ActType t, bool ok, uint32_t nowMs);
    uint16_t buzzerHz(uint32_t nowMs) { return standby_ ? 0 : alarm_.buzzerHz(nowMs, m_.buzOn, m_.buzMinSev, m_.buzMaxS); }
    bool takeSwallow() { bool s = swallow_; swallow_ = false; return s; }

    bool wantsCreds() const { return top().id == Scr::Creds; }
    bool standby() const { return standby_; }
    bool popupVisible() const { return !standby_ && armed_ && alarm_.summary().unacked > 0; }
    Scr screen() const { return top().id; }
    int depth() const { return depth_; }
    int cursor() const { return top().cur; }
    uint32_t unacked() const { return alarm_.summary().unacked; }

private:
    struct Frame { Scr id; int16_t cur; int16_t top; uint8_t page; uint32_t arg; };
    static constexpr int MAX_DEPTH = 8;

    UiEnv& env_;
    AlarmWatch alarm_;
    Model m_;
    Frame st_[MAX_DEPTH] = {{Scr::Main, 0, 0, 0, 0}};
    int depth_ = 1;
    bool started_ = false, armed_ = false, swallow_ = false, rescan_ = true;
    uint32_t startMs_ = 0, lastInput_ = 0, scrollEpoch_ = 0, lastScan_ = 0, lastGen_ = 0;
    bool toastOn_ = false;         // the time alone would become "active" again after 24.9 days
    uint32_t toastUntil_ = 0;
    char toast_[2][21] = {"", ""};
    uint32_t credsWaitUntil_ = 0, credsOldHash_ = 0;
    bool credsWait_ = false;
    bool standby_ = false;         // deactivated, any key ends it
    uint8_t chordPct_ = 0;
    Action q_[4];
    int qn_ = 0;

    const Frame& top() const { return st_[depth_ - 1]; }
    Frame& top() { return st_[depth_ - 1]; }
    void push(Scr id, uint32_t now, uint32_t arg = 0);
    void pop(uint32_t now);
    void toMain(uint32_t now);
    void post(ActType t, uint32_t arg);
    void showToast(const char* a, const char* b, uint32_t now, uint32_t ms = 1800);
    void onTrigger(uint32_t now);
    int itemCount(Scr id);
    void label(Scr id, int i, char* out, size_t n);
    void navigate(Frame& f, int dir, uint32_t now);
    void select(uint32_t now);
    void relocate(Frame& f);
    bool isConfirm(Scr id) const { return id == Scr::NewPwConfirm || id == Scr::Reboot || id == Scr::FactoryReset; }

    void renderMain(Screen& s, uint32_t now);
    void renderBar(Screen& s, float dev, float lim);
    void renderList(Screen& s, const Frame& f, uint32_t now);
    void renderMsgList(Screen& s, const Frame& f, uint32_t now);
    void renderDetail(Screen& s, Frame& f, uint32_t now);
    void renderPopup(Screen& s, uint32_t now);
    void renderWifiStatus(Screen& s, uint32_t now);
    void renderCreds(Screen& s, uint32_t now);
    void renderSetup(Screen& s, const Frame& f, uint32_t now);
    void renderMeshStatus(Screen& s, uint32_t now);
    void renderSysInfo(Screen& s, const Frame& f, uint32_t now);
    void renderConfirm(Screen& s, const Frame& f, uint32_t now);
    void renderFactory(Screen& s);
    void renderStandby(Screen& s);
};

}  // namespace ui
