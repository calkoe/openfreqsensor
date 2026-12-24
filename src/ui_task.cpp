// UI task: buttons, LCD, buzzer. All logic lives in lib/ui_core (host tested);
// this file only connects it to the snapshots and the other modules.
#include "ui_task.h"
#include <esp_task_wdt.h>
#include <string.h>
#include <time.h>
#include "app_state.h"
#include "board.h"
#include "config_store.h"
#include "data_store.h"
#include "lcd_driver.h"
#include "mesh_link.h"
#include "net_manager.h"
#include "ota.h"
#include "syslog.h"
#include "ui_menu.h"

namespace {

constexpr uint8_t LEDC_CH = 0;
constexpr uint32_t TICK_MS = 10, MODEL_MS = 50, RENDER_MS = 250, STATUS_MS = 1000;

// ---- event window: the menu asks for single events, the store hands out pages
class StoreEnv : public ui::UiEnv {
public:
    void sync() {
        uint32_t g = store::eventGeneration();
        if (g != gen_ || ++age_ >= 100) { gen_ = g; age_ = 0; have_ = 0; count_ = store::eventCount(); }
    }
    size_t eventCount() override { return count_; }
    bool eventAt(size_t idx, ofs::AlarmEvent& out) override {
        if (idx >= count_) return false;
        if (idx < base_ || idx >= base_ + have_) {
            ofs::AlarmEvent page[W];
            size_t pos = 0; uint32_t before = 0;
            for (;;) {
                size_t n = store::events(before, page, W);
                if (n == 0) return false;
                if (idx < pos + n) { memcpy(win_, page, n * sizeof(ofs::AlarmEvent)); base_ = pos; have_ = n; break; }
                pos += n; before = page[n - 1].id;
            }
        }
        out = win_[idx - base_];
        return true;
    }
    bool localTime(uint32_t epoch, ui::LocalTime& t) override {
        time_t tt = (time_t)epoch; struct tm tm;
        if (!localtime_r(&tt, &tm)) return false;
        t = ui::LocalTime{tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec};
        return true;
    }
private:
    static constexpr size_t W = 8;
    ofs::AlarmEvent win_[W];
    size_t base_ = 0, have_ = 0, count_ = 0, age_ = 0;
    uint32_t gen_ = 0xFFFFFFFFu;
};

StoreEnv g_env;
ui::Menu g_menu(g_env);
ui::Buttons g_buttons;
ui::Model g_model;
config::Ref g_cfg;
uint32_t g_cfgGen = 0xFFFFFFFFu;
uint32_t g_buzFreq = 0;

// Only touches LEDC on changes. Silent: the pin is detached and driven LOW,
// a permanently attached channel hums at duty 0.
void setBuzzer(uint32_t freq) {
    if (freq == g_buzFreq) return;
    g_buzFreq = freq;
    if (freq == 0) {
        ledcWriteTone(LEDC_CH, 0);
        ledcDetachPin(board::PIN_BUZZER);
        pinMode(board::PIN_BUZZER, OUTPUT);
        digitalWrite(board::PIN_BUZZER, LOW);
    } else {
        ledcAttachPin(board::PIN_BUZZER, LEDC_CH);
        ledcWriteTone(LEDC_CH, freq);
    }
}

void copyStr(char* d, size_t n, const char* s) { strlcpy(d, s, n); }

void buildModel(ui::Model& m, bool credsWanted, bool& everValid) {
    const uint32_t nowUp = app::upS();
    MeasureStatus ms = app::measure.get();
    m.measureRunning = ms.running;
    bool fresh = ms.running && (app::upMs() - ms.estUpMs) < 3000;
    m.signalValid = fresh && ms.est.valid();
    if (app::standby()) everValid = false;
    if (m.signalValid) everValid = true;
    m.settling = fresh && !ms.est.valid() && (ms.est.flags & ofs::EST_GAP);
    m.everValid = everValid;
    m.fDisplay = ms.est.fDisplay;
    m.rocof = ms.est.rocof;
    static uint32_t rangeUp = 0xFFFFFFFF;
    if (nowUp != rangeUp) { rangeUp = nowUp; m.rangeValid = store::range(15 * 60, m.f15Min, m.f15Max); }   // once per second
    m.upS = nowUp;
    m.epoch0 = app::epoch0();

    NetStatus n = app::net.get();
    m.net = (ui::NetMode)n.state;                     // same order as NetState
    m.staUp = n.staUp; m.apUp = n.apUp; m.timeSynced = n.timeSynced;
    m.apClients = n.apClients; m.rssi = n.rssi;
    copyStr(m.ssid, sizeof m.ssid, n.ssid); copyStr(m.ip, sizeof m.ip, n.ip);
    copyStr(m.apSsid, sizeof m.apSsid, n.apSsid); copyStr(m.apIp, sizeof m.apIp, n.apIp);

    MqttStatus q = app::mqtt.get();
    m.mqttEnabled = q.enabled; m.mqttConnected = q.connected;

    MeshStatus h = app::mesh.get();
    m.mesh = (ui::MeshMode)h.state;                   // same order as MeshState
    copyStr(m.meshNode, sizeof m.meshNode, h.node); copyStr(m.meshError, sizeof m.meshError, h.lastError);
    m.meshQueued = h.queued; m.meshSent = h.sent; m.meshFailed = h.failed; m.meshLastOkUp = h.lastOkUp;

    uint32_t g = config::generation();
    if (g != g_cfgGen) { g_cfgGen = g; g_cfg = config::current(); }
    m.limAlert = g_cfg->limAlert;
    m.buzOn = g_cfg->buzOn; m.buzMaxS = g_cfg->buzMaxS; m.buzMinSev = g_cfg->buzMinSev; m.lcdAscii = g_cfg->lcdAscii;
    copyStr(m.devName, sizeof m.devName, g_cfg->devName);
    // the access point password is only handed over while it is on display
    if (credsWanted) copyStr(m.apPass, sizeof m.apPass, g_cfg->apPass); else m.apPass[0] = 0;

    copyStr(m.version, sizeof m.version, OFS_VERSION);
    copyStr(m.resetReason, sizeof m.resetReason, syslog::resetReason());
    m.heapFree = ESP.getFreeHeap(); m.heapMin = ESP.getMinFreeHeap();
    m.bootCount = syslog::bootCount();
    m.otaActive = ota::active();
    m.eventGen = store::eventGeneration();
}

void execute(const ui::Action& a, uint32_t now) {
    switch (a.type) {
        case ui::ActType::Ack: store::ack(a.arg); LOGI("ui", "Message acknowledged (%u)", (unsigned)a.arg); break;
        case ui::ActType::SetAp: LOGI("ui", "AP from display %s", a.arg ? "on" : "off"); net::setAp(a.arg != 0); break;
        case ui::ActType::NewApPass: LOGI("ui", "New AP password requested"); net::newApPassword(); break;
        case ui::ActType::MeshTest: g_menu.actionResult(a.type, mesh_link::sendTest(), now); break;
        case ui::ActType::Reboot: app::requestReboot("Restart from display"); break;
        case ui::ActType::FactoryReset: LOGW("ui", "Factory reset from display"); app::requestFactoryReset(); break;
        case ui::ActType::Standby: LOGI("ui", "Sensor %s", a.arg ? "in standby" : "active again"); app::setStandby(a.arg != 0); break;
        default: break;
    }
}

void taskMain(void*) {
    // watchdog: the supervisor creates it normally; start it ourselves if not
    if (esp_task_wdt_add(nullptr) == ESP_ERR_INVALID_STATE) { esp_task_wdt_init(10, true); esp_task_wdt_add(nullptr); }

    pinMode(board::PIN_UP, INPUT_PULLUP);
    pinMode(board::PIN_DOWN, INPUT_PULLUP);
    pinMode(board::PIN_MUTE, INPUT_PULLUP);
    pinMode(board::PIN_BUZZER, OUTPUT);
    digitalWrite(board::PIN_BUZZER, LOW);
    ledcSetup(LEDC_CH, 2000, 8);

    bool lcdOk = lcd::begin();
    LOGI("ui", "LCD %s", lcdOk ? "found" : "missing (buttons and buzzer keep working)");

    const uint32_t t0 = millis();
    uint32_t beepUntil = t0 + 150;                    // startup beep, no blocking
    uint32_t btnNext = t0, modelNext = t0, lastPresent = 0, statusNext = t0 + STATUS_MS;
    bool everValid = false, force = true, prevPopup = false;
    ui::Screen scr, last;
    TickType_t wake = xTaskGetTickCount();

    for (;;) {
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(TICK_MS));
        esp_task_wdt_reset();
        app::beat(TaskId::Ui);
        const uint32_t now = millis();

        // buttons: every 10 ms of elapsed time exactly once (also after a slow pass)
        bool u = !digitalRead(board::PIN_UP), d = !digitalRead(board::PIN_DOWN), mu = !digitalRead(board::PIN_MUTE);
        for (int guard = 0; (int32_t)(now - btnNext) >= 0 && guard < 5; guard++) {
            btnNext += TICK_MS;
            ui::BtnEvent ev[6];
            size_t n = g_buttons.tick(u, d, mu, ev, 6);
            for (size_t i = 0; i < n; i++) { g_menu.onButton(ev[i], now); force = true; }
        }
        if ((int32_t)(now - btnNext) > 100) btnNext = now;     // far behind: resync

        if ((int32_t)(now - modelNext) >= 0 || force) {
            modelNext = now + MODEL_MS;
            g_env.sync();
            buildModel(g_model, g_menu.wantsCreds(), everValid);
            g_menu.update(g_model, now);
        }
        if (g_menu.takeSwallow()) g_buttons.swallow();          // a press that was held when the popup came up

        ui::Action a;
        while (g_menu.popAction(a)) execute(a, now);

        // buzzer (works without LCD, also during OTA)
        uint32_t hz = g_menu.buzzerHz(now);
        if (!hz && (int32_t)(beepUntil - now) > 0) hz = 1000;
        setBuzzer(hz);

        // screen: at most 4 Hz, immediately after input or a popup change
        bool popup = g_menu.popupVisible();
        if (force || popup != prevPopup || now - lastPresent >= RENDER_MS) {
            prevPopup = popup;
            g_menu.render(scr, now);
            if (!(scr == last) || force) { lcd::show(scr); last = scr; }
            lastPresent = now; force = false;
        }
        lcd::service(now);

        if ((int32_t)(now - statusNext) >= 0) {
            statusNext = now + STATUS_MS;
            UiStatus st; st.lcdPresent = lcd::isPresent(); st.i2cErrors = lcd::errors(); st.buzzerActive = g_buzFreq != 0;
            app::ui.set(st);
        }
    }
}

}  // namespace

namespace ui {

void begin() {
    TaskHandle_t h = nullptr;
    xTaskCreatePinnedToCore(taskMain, "ui", 4096, nullptr, board::PRIO_UI, &h, 1);
    app::registerTask(TaskId::Ui, h);
}

}  // namespace ui
