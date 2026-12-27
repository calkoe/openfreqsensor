#include "app_state.h"
#include <atomic>
#include <sys/time.h>
#include "config_store.h"
#include "syslog.h"

namespace app {

Snapshot<MeasureStatus> measure;
Snapshot<NetStatus> net;
Snapshot<MqttStatus> mqtt;
Snapshot<MeshStatus> mesh;
Snapshot<PushStatus> push;
Snapshot<UiStatus> ui;

static std::atomic<uint32_t> e0{0};
static std::atomic<uint32_t> beats[(int)TaskId::COUNT];
static std::atomic<TaskHandle_t> handles[(int)TaskId::COUNT];
static std::atomic<uint32_t> rebootAt{0};
static std::atomic<bool> factory{false};

uint32_t epoch0() { return e0; }

void setClockSynced() {
    timeval tv; gettimeofday(&tv, nullptr);
    int64_t ms = (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000 - (int64_t)upMs();
    uint32_t v = (ms + 500) / 1000;
    uint32_t old = e0;
    // Do not let sub-second corrections make displayed times jitter.
    if (!old || (v > old ? v - old : old - v) > 1) e0 = v;
}

void beat(TaskId id) { beats[(int)id] = millis(); }
uint32_t beatAgeMs(TaskId id) { uint32_t b = beats[(int)id]; return millis() - b; }
void registerTask(TaskId id, TaskHandle_t h) { beat(id); handles[(int)id] = h; }
TaskHandle_t taskHandle(TaskId id) { return handles[(int)id]; }

static SemaphoreHandle_t heavy() {
    static SemaphoreHandle_t m = xSemaphoreCreateMutex();
    return m;
}
bool heavyLock(uint32_t t) { return xSemaphoreTake(heavy(), pdMS_TO_TICKS(t)) == pdTRUE; }
void heavyUnlock() { xSemaphoreGive(heavy()); }

static std::atomic<bool> standby_{false};
void setStandby(bool on) { standby_ = on; }
bool standby() { return standby_; }

void requestReboot(const char* reason) {
    if (rebootAt) return;  // the first request counts, do not postpone it
    LOGI("sys", "Restart requested: %s", reason);
    rebootAt = (millis() + 500) | 1;
}
void requestFactoryReset() { factory = true; requestReboot("Factory reset"); }

void serviceRequests() {
    uint32_t at = rebootAt;
    if (!at || (int32_t)(millis() - at) < 0) return;
    if (factory) config::factoryReset();
    ESP.restart();
}

}  // namespace app
