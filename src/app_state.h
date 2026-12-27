// Shared runtime state. Each status struct has exactly one writer task; every
// task may read a consistent copy at any time without blocking.
#pragma once
#include <Arduino.h>
#include <esp_timer.h>
#include "ofs_types.h"

template <typename T>
class Snapshot {
public:
    void set(const T& v) { portENTER_CRITICAL(&mux_); v_ = v; portEXIT_CRITICAL(&mux_); }
    T get() const { portENTER_CRITICAL(&mux_); T c = v_; portEXIT_CRITICAL(&mux_); return c; }
private:
    mutable portMUX_TYPE mux_ = portMUX_INITIALIZER_UNLOCKED;
    T v_{};
};

struct MeasureStatus {           // writer: measure task
    ofs::Estimate est;           // latest estimate (20 Hz)
    uint64_t estUpMs = 0;
    float sampleRate = 0;        // measured against esp_timer, Hz
    uint32_t overflows = 0;      // lost DMA blocks (gaps)
    uint32_t suspects = 0;
    uint16_t adcMin = 0, adcMax = 0;  // raw range during the last second
    bool running = false;        // sampling hardware delivers data
};

enum class NetState : uint8_t { Unconfigured, Connecting, Online, Fallback };
struct NetStatus {               // writer: net task
    NetState state = NetState::Unconfigured;
    bool staUp = false;          // connected AND has an IP address
    bool apUp = false;
    bool timeSynced = false;
    uint8_t apClients = 0;
    int8_t rssi = 0;
    char ssid[33] = "";          // connected or configured network
    char ip[16] = "";
    char apSsid[33] = "";
    char apIp[16] = "";
    uint32_t staSinceUp = 0;     // uptime (s) of the current connection
    uint32_t reconnects = 0;
    uint8_t lastReason = 0;      // wifi_err_reason_t of the last disconnect
};

struct MqttStatus {              // writer: mqtt task
    bool enabled = false;
    bool connected = false;
    int lastError = 0;           // PubSubClient::state()
    uint32_t reconnects = 0;
    uint32_t published = 0;
    uint32_t dropped = 0;
};

enum class MeshState : uint8_t { Off, Idle, Connecting, Sending, Error };
struct MeshStatus {              // writer: mesh task
    MeshState state = MeshState::Off;
    bool linked = false;         // connected to the node right now (listening)
    char node[33] = "";
    int8_t rssi = 0;
    uint8_t queued = 0;
    uint32_t sent = 0;
    uint32_t failed = 0;
    uint32_t lastOkUp = 0;       // uptime (s), 0 = never
    char lastError[48] = "";     // for display
};

struct PushStatus {              // writer: main loop
    struct Account {
        bool on = false;
        uint8_t queued = 0;
        uint32_t sent = 0, failed = 0;
        uint32_t lastOkUp = 0;   // uptime (s), 0 = never
        char lastError[48] = "";
    } acc[3];
    bool sending = false;
};

struct UiStatus {                // writer: ui task
    bool lcdPresent = false;
    uint32_t i2cErrors = 0;
    bool buzzerActive = false;
};

// Heartbeats of the tasks, checked by the supervisor in main.cpp.
enum class TaskId : uint8_t { Measure, Ui, Net, Mqtt, Mesh, COUNT };

namespace app {

extern Snapshot<MeasureStatus> measure;
extern Snapshot<NetStatus> net;
extern Snapshot<MqttStatus> mqtt;
extern Snapshot<MeshStatus> mesh;
extern Snapshot<PushStatus> push;
extern Snapshot<UiStatus> ui;

inline uint64_t upMs() { return esp_timer_get_time() / 1000; }
inline uint32_t upS() { return esp_timer_get_time() / 1000000; }

// Unix time that corresponds to uptime 0; 0 while the clock is not synced.
// epoch(event) = epoch0() + event.startUp
uint32_t epoch0();
void setClockSynced();           // net task, after every NTP sync

void beat(TaskId id);            // call at least every 10 s (mqtt: see main.cpp)
uint32_t beatAgeMs(TaskId id);
void registerTask(TaskId id, TaskHandle_t h);
TaskHandle_t taskHandle(TaskId id);

// TLS handshakes and BLE sessions need a lot of heap at the same time, so only
// one of them may run at once. Hold it for the handshake / BLE session only.
bool heavyLock(uint32_t timeoutMs);
void heavyUnlock();

// Standby ("Sensor deaktivieren"): set by the ui task. Measurement and alarms
// pause, mqtt says goodbye, then net switches the radio off. Not stored.
void setStandby(bool on);
bool standby();

// Orderly restart: logs the reason, waits ~500 ms for responses to go out.
void requestReboot(const char* reason);
void requestFactoryReset();      // erases settings, then restarts
void serviceRequests();          // supervisor only

}  // namespace app
