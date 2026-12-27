// Start-up order and supervisor. The real work happens in the tasks:
// measure and ui on core 1, net, mqtt, http and mesh on core 0.
#include <Arduino.h>
#include <esp_task_wdt.h>
#include "lcd_driver.h"
#include "app_state.h"
#include "board.h"
#include "config_store.h"
#include "data_store.h"
#include "measure_task.h"
#include "mesh_link.h"
#include "mqtt_link.h"
#include "net_manager.h"
#include "ota.h"
#include "push_link.h"
#include "syslog.h"
#include "ui_task.h"
#include "web_server.h"

// Tasks that may legitimately wait for the network are not on the hardware
// watchdog. They only trigger a restart if they are stuck far beyond their
// longest timeout. Missing WiFi alone never does.
static const struct { TaskId id; const char* name; uint32_t limitMs; } SUPERVISED[] = {
    {TaskId::Net, "net", 120000},
    {TaskId::Mqtt, "mqtt", 300000},
    {TaskId::Mesh, "mesh", 300000},
};
constexpr uint32_t WDT_S = 15;
constexpr uint32_t CONFIRM_MS = 60000;       // healthy time before an update is kept
constexpr uint32_t GIVE_UP_MS = 300000;      // new image never became healthy
constexpr uint32_t LOW_HEAP = 10000, LOW_HEAP_MS = 60000;
constexpr uint32_t REPORT_MS = 6 * 3600 * 1000;

static bool webUp = false;

SET_LOOP_TASK_STACK_SIZE(4608);

void setup() {
    setCpuFrequencyMhz(board::CPU_MHZ);
    Serial.begin(115200);
    syslog::begin();
    LOGI("sys", "OpenFreqSensor %s (%s)", OFS_VERSION, ota::runningPartition());
    const bool display = lcd::begin();
    if (!display) LOGI("lcd", "No display, the sensor works without it");
    config::begin(display);

    esp_task_wdt_init(WDT_S, true);
    esp_task_wdt_add(nullptr);

    // Large buffers first, while the heap is not fragmented.
    LOGI("sys", "Heap at start %u, block %u", (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
    if (!store::begin(config::current()->meshOn)) LOGE("sys", "No memory for the history");
    push_link::begin();
    // Measurement and local alarm do not depend on anything below.
    ui::begin();
    measure::begin();
    mesh_link::begin();   // reserves or releases the Bluetooth memory
    net::begin();
    mqtt_link::begin();
    LOGI("sys", "Heap after start %u, block %u", (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
}

static void superviseTasks() {
    for (auto& s : SUPERVISED) {
        if (!app::taskHandle(s.id) || app::beatAgeMs(s.id) < s.limitMs) continue;
        LOGE("sys", "Task %s stuck for %u s", s.name, (unsigned)(app::beatAgeMs(s.id) / 1000));
        app::requestReboot("Task stuck");
    }
}

static void superviseHeap(uint32_t now) {
    static uint32_t lowSince = 0;
    if (ESP.getFreeHeap() >= LOW_HEAP) { lowSince = 0; return; }
    if (!lowSince) { lowSince = now | 1; LOGW("sys", "Memory low: %u bytes", (unsigned)ESP.getFreeHeap()); }
    else if (now - lowSince > LOW_HEAP_MS) app::requestReboot("Out of memory");
}

// Optional: alarms that are over do not need a person to acknowledge them.
static void autoAck() {
    static uint32_t gen = 0xFFFFFFFF;
    static uint16_t afterMin = 0;
    if (config::generation() != gen) {
        gen = config::generation();
        afterMin = config::current()->ackAfterMin;
    }
    if (!afterMin) return;
    if (size_t n = store::ackEnded(afterMin * 60u)) LOGI("sys", "%u message(s) acknowledged automatically", (unsigned)n);
}

// Keeps a new image only if measurement, UI and network task work. WiFi itself
// is no condition: an outage must not roll back a good update.
static void superviseUpdate(uint32_t now) {
    static uint32_t healthySince = 0;
    static bool settled = false;
    if (settled) return;
    bool healthy = app::measure.get().running && webUp && app::beatAgeMs(TaskId::Ui) < 2000 &&
                   app::beatAgeMs(TaskId::Net) < 15000;
    if (!healthy) healthySince = 0;
    else if (!healthySince) healthySince = now ? now : 1;
    if (healthySince && (int32_t)(now - healthySince) > (int32_t)CONFIRM_MS) {
        settled = true;
        if (ota::pendingVerify()) { ota::confirm(); LOGI("ota", "Firmware confirmed"); }
    } else if (now > GIVE_UP_MS && ota::pendingVerify()) {
        settled = true;
        app::requestReboot("New firmware does not run properly");  // bootloader rolls back
    }
}

void loop() {
    esp_task_wdt_reset();
    const uint32_t now = millis();

    static uint32_t lastWebTry = 0;
    if (!webUp && (!lastWebTry || now - lastWebTry > 5000)) {  // needs the TCP/IP stack of the net task
        lastWebTry = now | 1;
        webUp = app::net.get().state != NetState::Unconfigured || app::net.get().apUp ? web::begin() : false;
    }

    static uint32_t lastCheck = 0, lastReport = 60000 - REPORT_MS;  // first report after 1 min
    if (now - lastCheck >= 1000) {
        lastCheck = now;
        superviseTasks();
        superviseHeap(now);
        superviseUpdate(now);
        autoAck();
    }
    if (now - lastReport >= REPORT_MS) {
        lastReport = now;
        MeasureStatus m = app::measure.get();
        LOGI("sys", "Heap %u, min %u, block %u, gaps %u, rate %.1f", (unsigned)ESP.getFreeHeap(),
             (unsigned)ESP.getMinFreeHeap(), (unsigned)ESP.getMaxAllocHeap(), (unsigned)m.overflows, m.sampleRate);
    }
    push_link::service();
    app::serviceRequests();
    vTaskDelay(pdMS_TO_TICKS(50));
}
