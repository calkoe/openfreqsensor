// MQTT in its own task. Everything that can block (DNS, TCP, TLS) happens here.
#include "mqtt_link.h"
#include <Arduino.h>
#include <PubSubClient.h>
#include <WiFi.h>
#include <esp_system.h>
#include <math.h>
#include <new>
#include <string.h>
#include <sys/time.h>
#include "app_state.h"
#include "board.h"
#include "config_store.h"
#include "net_core.h"
#include "ota.h"
#include "syslog.h"
#include "tls_client.h"

// Optional certificate bundle (embed_files = data/x509_crt_bundle.bin). Without it
// TlsMode::Verify refuses to connect; it never falls back to an insecure mode.
extern const uint8_t ofsCaBundle[] asm("_binary_data_x509_crt_bundle_bin_start") __attribute__((weak));

namespace mqtt_link {
namespace {

constexpr float AMP_SCALE = 138.0f;           // ADC counts -> old FFT unit
constexpr uint32_t BACKOFF_MIN_MS = 5000, BACKOFF_MAX_MS = 300000;
constexpr uint32_t HEAP_RESERVE = 14 * 1024;    // must stay free for everybody else

struct TelItem {
    uint64_t timeMs;
    float freq, amp, residual, rocof;
    uint8_t alertType;   // 0 none, 1 AMPL, 2 ROCOF, 3 range, 4 L1, 5 L2
    bool valid, alert;
};

QueueHandle_t telQ = nullptr, alarmQ = nullptr;
TaskHandle_t taskH = nullptr;
volatile bool g_enabled = false, g_connected = false;
volatile uint32_t g_interval = 250;
volatile uint32_t g_dropped = 0;
uint64_t lastEnqUp = 0;

config::Ref cur;       // mqtt task only
config::Ref fresh;
MqttStatus st;

PubSubClient psc;
Client* netClient = nullptr;
bool netIsTls = false;

char topicTel[100], topicStatus[112], topicAlarm[110], clientId[20], sensorEsc[140], nameEsc[80];
char payload[860];

uint32_t rngState = 1;
uint32_t rnd() { rngState ^= rngState << 13; rngState ^= rngState >> 17; rngState ^= rngState << 5; return rngState; }

const char* alertName(uint8_t t) {
    static const char* const n[] = {"none", "AMPL", "ROCOF", "ALERT_RANGE_THRESHOLD",
                                    "LEVEL1_EMERGENCY_THRESHOLD", "LEVEL2_EMERGENCY_THRESHOLD"};
    return n[t < 6 ? t : 0];
}

uint8_t alertCode(const ofs::AlarmEvent* a) {
    if (!a || !a->active) return 0;
    switch (a->type) {
        case ofs::AlarmType::Signal: return 1;
        case ofs::AlarmType::Rocof: return 2;
        case ofs::AlarmType::Deviation:
            return a->sev == ofs::Severity::Level2 ? 5 : a->sev == ofs::Severity::Level1 ? 4 : 3;
        default: return 0;
    }
}

void jsonEscape(const char* in, char* out, size_t cap) {
    size_t o = 0;
    for (; *in && o + 7 < cap; in++) {
        unsigned char c = (unsigned char)*in;
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char)c; }
        else if (c < 0x20) o += snprintf(out + o, cap - o, "\\u%04x", c);
        else out[o++] = (char)c;
    }
    out[o] = 0;
}

void buildTopics() {
    char base[97];
    strlcpy(base, cur->mqttTopic[0] ? cur->mqttTopic : "freqsensor", sizeof base);
    size_t l = strlen(base);
    while (l > 1 && base[l - 1] == '/') base[--l] = 0;
    snprintf(topicTel, sizeof topicTel, "%s", base);
    snprintf(topicStatus, sizeof topicStatus, "%s/status", base);
    snprintf(topicAlarm, sizeof topicAlarm, "%s/alarm", base);
    jsonEscape(cur->devName, nameEsc, sizeof nameEsc);
    jsonEscape(cur->sensorId[0] ? cur->sensorId : cur->devName, sensorEsc, sizeof sensorEsc);
}

// ---- rate limited log ------------------------------------------------------------------
netcore::RepeatLimiter limiter(600000);
void logRl(uint16_t key, syslog::Level lvl, const char* msg, int arg) {
    uint32_t n = limiter.add(key, millis());
    if (!n) return;
    if (n > 1) syslog::write(lvl, "mqtt", "%s %d (%ux in 10 min)", msg, arg, (unsigned)n);
    else syslog::write(lvl, "mqtt", "%s %d", msg, arg);
}

// PubSubClient polls available() in a tight loop while it waits for an answer.
struct PlainClient : WiFiClient {
    int available() override { int n = WiFiClient::available(); if (n <= 0) vTaskDelay(1); return n; }
};

bool smallStack = false;

// ---- connection --------------------------------------------------------------------------
void freeClient() {
    if (netClient) {
        psc.disconnect();   // only with a client: PubSubClient dereferences it unconditionally
        netClient->stop();
        delete netClient;   // releases the TLS context and its buffers
        netClient = nullptr;
    }
}

bool settingsDiffer() {
    return fresh->mqttOn != cur->mqttOn || fresh->mqttTls != cur->mqttTls || fresh->mqttPort != cur->mqttPort ||
           strcmp(fresh->mqttHost, cur->mqttHost) || strcmp(fresh->mqttUser, cur->mqttUser) ||
           strcmp(fresh->mqttPass, cur->mqttPass) || strcmp(fresh->mqttTopic, cur->mqttTopic) ||
           strcmp(fresh->sensorId, cur->sensorId) || strcmp(fresh->devName, cur->devName);
}

void publishStatus() {
    st.enabled = g_enabled;
    st.connected = g_connected;
    st.dropped = g_dropped;
    app::mqtt.set(st);
}

void loadSettings() {
    cur = config::current();
    g_enabled = cur->mqttOn && cur->mqttHost[0];
    g_interval = cur->mqttIntervalMs;
    buildTopics();
}

// Returns true when connected. May block (DNS, TCP, TLS handshake, CONNACK).
bool tryConnect(uint32_t& errorCode) {
    errorCode = 0;
    TlsMode mode = (TlsMode)cur->mqttTls;
    bool tls = mode != TlsMode::Off;
    if (tls) {
        if (smallStack) { errorCode = 1006; return false; }   // MeshCore was on at the start: restart needed
        if (ESP.getMaxAllocHeap() < TlsClient::BLOCK_NEEDED || ESP.getFreeHeap() < TlsClient::HEAP_NEEDED + HEAP_RESERVE) { errorCode = 1001; return false; }
        if (mode == TlsMode::Verify && !ofsCaBundle) { errorCode = 1002; return false; }
        if (mode == TlsMode::Verify && !app::epoch0()) { errorCode = 1003; return false; }  // certificate dates
    }
    freeClient();
    if (tls) {
        TlsClient* c = new (std::nothrow) TlsClient();
        if (!c) { errorCode = 1004; return false; }
        if (mode == TlsMode::Verify) c->verifyWith(ofsCaBundle, app::epoch0() + app::upS());
        netClient = c;
    } else {
        WiFiClient* c = new (std::nothrow) PlainClient();
        if (!c) { errorCode = 1004; return false; }
        c->setTimeout(8);
        netClient = c;
    }
    netIsTls = tls;
    psc.setClient(*netClient);
    psc.setServer(cur->mqttHost, cur->mqttPort);
    psc.setKeepAlive(30);
    psc.setSocketTimeout(8);

    if (tls && !app::heavyLock(20000)) { freeClient(); errorCode = 1005; return false; }
    app::beat(TaskId::Mqtt);
    bool ok = cur->mqttUser[0]
                  ? psc.connect(clientId, cur->mqttUser, cur->mqttPass, topicStatus, 1, true, "offline")
                  : psc.connect(clientId, nullptr, nullptr, topicStatus, 1, true, "offline");
    if (tls) app::heavyUnlock();   // released right after the handshake
    app::beat(TaskId::Mqtt);
    if (!ok) {
        errorCode = (uint32_t)psc.state();
        if (netIsTls) {
            int e = static_cast<TlsClient*>(netClient)->lastError();
            if (e) errorCode = (uint32_t)e;
        }
        freeClient();
        return false;
    }
    psc.publish(topicStatus, "online", true);
    return true;
}

// ---- payloads -----------------------------------------------------------------------------
bool sendTelemetry(const TelItem& t) {
    NetStatus ns = app::net.get();
    uint32_t freeHeap = ESP.getFreeHeap();
    float heapUsage = 100.0f * (1.0f - (float)freeHeap / (float)ESP.getHeapSize());
    float dev = t.valid ? fabsf(t.freq - ofs::NOMINAL_HZ) : 0.0f;
    int n = snprintf(payload, sizeof payload,
        "{\"device\":\"OpenFreqSensor\",\"name\":\"%s\",\"sensorId\":\"%s\",\"time\":%llu,\"freq\":%.3f,\"amp\":%.1f,\"quality\":%.3f,\"alert\":%s,"
        "\"alertType\":\"%s\",\"deviation\":%.3f,\"ramp\":%.9f,\"analyzingDelay\":250,"
        "\"freeHeap\":%u,\"heapUsage\":%.1f,\"cpuFreq\":%u,\"wifiRSSI\":%d,\"rocof\":%.6f,\"valid\":%s}",
        nameEsc, sensorEsc, (unsigned long long)t.timeMs, t.freq, t.amp, t.residual, t.alert ? "true" : "false",
        alertName(t.alertType), dev, fabsf(t.rocof), (unsigned)freeHeap, heapUsage,
        (unsigned)ESP.getCpuFreqMHz(), (int)ns.rssi, t.rocof, t.valid ? "true" : "false");
    if (n <= 0 || n >= (int)sizeof payload) return true;  // cannot happen; do not kill the connection
    return psc.publish(topicTel, payload);
}

bool sendAlarm(const ofs::AlarmTransition& t) {
    static const char* const kind[] = {"raised", "escalated", "cleared"};
    uint32_t e0 = app::epoch0();
    const ofs::AlarmEvent& a = t.event;
    unsigned long long start = e0 ? ((unsigned long long)e0 + a.startUp) * 1000ULL : 0ULL;
    unsigned long long end = (e0 && !a.active) ? ((unsigned long long)e0 + a.endUp) * 1000ULL : 0ULL;
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    unsigned long long now = e0 ? (unsigned long long)tv.tv_sec * 1000ULL + tv.tv_usec / 1000 : 0ULL;
    int n = snprintf(payload, sizeof payload,
        "{\"device\":\"OpenFreqSensor\",\"name\":\"%s\",\"sensorId\":\"%s\",\"kind\":\"%s\",\"id\":%u,\"type\":\"%s\",\"severity\":\"%s\","
        "\"time\":%llu,\"start\":%llu,\"end\":%llu,\"peakHz\":%.3f,\"peakRocof\":%.4f,"
        "\"active\":%s,\"acked\":%s}",
        nameEsc, sensorEsc, kind[(uint8_t)t.kind < 3 ? (uint8_t)t.kind : 0], (unsigned)a.id, ofs::alarmTypeName(a.type),
        ofs::severityName(a.sev), now, start, end, a.peakHz, a.peakRocof, a.active ? "true" : "false",
        a.acked ? "true" : "false");
    if (n <= 0 || n >= (int)sizeof payload) return true;
    return psc.publish(topicAlarm, payload);
}

// ---- task ----------------------------------------------------------------------------------
void mqttTask(void*) {
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(clientId, sizeof clientId, "ofs-%02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    rngState = esp_random() | 1;

    uint32_t gen = config::generation();
    loadSettings();
    bool wasUp = false;
    uint32_t backoff = BACKOFF_MIN_MS, nextTry = millis(), connectedAt = 0, lastLoop = 0;
    bool connected = false;

    for (;;) {
        app::beat(TaskId::Mqtt);
        uint32_t now = millis();

        if (config::generation() != gen) {
            gen = config::generation();
            fresh = config::current();
            if (settingsDiffer()) {
                if (connected) { psc.publish(topicStatus, "offline", true); }
                freeClient();
                connected = false;
                g_connected = false;
                cur = fresh;
                g_enabled = cur->mqttOn && cur->mqttHost[0];
                g_interval = cur->mqttIntervalMs;
                buildTopics();
                backoff = BACKOFF_MIN_MS;
                nextTry = now;
                LOGI("mqtt", "Settings applied");
            } else {
                cur = fresh;
                g_interval = cur->mqttIntervalMs;
            }
            fresh = config::Ref();
        }

        bool netUp = app::net.get().staUp;
        const bool standby = app::standby();
        bool want = g_enabled && netUp && !ota::active() && !standby;
        if (!want) {
            if (standby && connected) {   // orderly goodbye: last alarm states, then "offline"
                ofs::AlarmTransition at;
                while (xQueueReceive(alarmQ, &at, 0) == pdTRUE && sendAlarm(at)) {}
                psc.publish(topicStatus, "offline", true);
                LOGI("mqtt", "Signed off (sensor in standby)");
                limiter = netcore::RepeatLimiter(600000);
            }
            if (connected || netClient) {
                freeClient();
                connected = false;
                g_connected = false;
            }
            nextTry = now;   // an old value would count as "in the future" after 24.9 days
            wasUp = netUp;
            // do not keep stale data around while offline
            xQueueReset(telQ);
            publishStatus();
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
            continue;
        }
        if (!wasUp) { wasUp = true; nextTry = now + 1000 + rnd() % 3000; }

        if (!connected) {
            if ((int32_t)(now - nextTry) < 0) {
                uint32_t w = nextTry - now;
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(w > 500 ? 500 : w));
                continue;
            }
            uint32_t err = 0;
            if (tryConnect(err)) {
                connected = true;
                g_connected = true;
                connectedAt = millis();
                st.lastError = 0;
                st.reconnects++;
                backoff = BACKOFF_MIN_MS;
                logRl(0x01, syslog::Level::Info, "MQTT connected, free heap", (int)ESP.getFreeHeap());
            } else {
                st.lastError = (int)err;
                uint32_t d = backoff;
                d = d * (80 + rnd() % 41) / 100;
                nextTry = millis() + d;
                if (backoff < BACKOFF_MAX_MS) backoff = backoff * 2 > BACKOFF_MAX_MS ? BACKOFF_MAX_MS : backoff * 2;
                logRl(0x02, syslog::Level::Warn, "MQTT connection failed, code", (int)err);
            }
            publishStatus();
            continue;
        }

        // connected: service the socket, keepalive and half-open detection live in PubSubClient
        bool alive = psc.loop() && psc.connected();
        app::beat(TaskId::Mqtt);

        ofs::AlarmTransition at;
        while (alive && xQueuePeek(alarmQ, &at, 0) == pdTRUE) {
            if (sendAlarm(at)) { xQueueReceive(alarmQ, &at, 0); st.published++; }
            else alive = false;   // stays queued and is resent after the reconnect
        }
        TelItem ti;
        while (alive && xQueueReceive(telQ, &ti, 0) == pdTRUE) {
            if (sendTelemetry(ti)) st.published++;
            else alive = false;
        }
        app::beat(TaskId::Mqtt);

        if (!alive) {
            st.lastError = (int)psc.state();
            logRl(0x03, syslog::Level::Warn, "MQTT disconnected, state", st.lastError);
            freeClient();
            connected = false;
            g_connected = false;
            // a connection that lived a while starts the backoff over
            if ((uint32_t)(millis() - connectedAt) > 60000) backoff = BACKOFF_MIN_MS;
            nextTry = millis() + backoff * (80 + rnd() % 41) / 100;
            if (backoff < BACKOFF_MAX_MS) backoff = backoff * 2 > BACKOFF_MAX_MS ? BACKOFF_MAX_MS : backoff * 2;
        }
        if ((uint32_t)(now - lastLoop) >= 1000 || !alive) { lastLoop = now; publishStatus(); }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
    }
}

void notifyTask() { if (taskH) xTaskNotifyGive(taskH); }

}  // namespace

void begin() {
    telQ = xQueueCreate(8, sizeof(TelItem));
    alarmQ = xQueueCreate(16, sizeof(ofs::AlarmTransition));
    // TLS needs the big stack. With MeshCore it is not available, and both only change
    // roles with a restart (see tryConnect).
    cur = config::current();
    smallStack = cur->meshOn;
    xTaskCreatePinnedToCore(mqttTask, "mqtt", smallStack ? 4608 : 9216, nullptr, board::PRIO_MQTT, &taskH, 0);
    app::registerTask(TaskId::Mqtt, taskH);
}

void telemetry(const ofs::Estimate& est, uint64_t upMs, const ofs::AlarmEvent* active) {
    if (!g_enabled || !g_connected || !telQ) return;       // no data is collected while there is no link
    uint32_t e0 = app::epoch0();
    if (!e0) return;                                       // clock not synced yet
    uint32_t iv = g_interval;
    if (lastEnqUp && upMs + 5 < lastEnqUp + iv) return;    // interval; 5 ms tolerance
    // Keep the average rate even if the interval is no multiple of the measuring interval.
    lastEnqUp = lastEnqUp && upMs < lastEnqUp + 2 * iv ? lastEnqUp + iv : upMs;
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    int64_t nowMs = (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
    int64_t age = (int64_t)app::upMs() - (int64_t)upMs;
    if (age < 0) age = 0;
    TelItem t;
    t.timeMs = (uint64_t)(nowMs - age);                    // time of the sample, not of sending
    t.freq = est.fDisplay;
    t.amp = est.amplitude * AMP_SCALE;
    t.residual = est.residual;
    t.rocof = est.rocof;
    t.valid = est.valid();
    t.alertType = alertCode(active);
    t.alert = t.alertType != 0;
    if (xQueueSend(telQ, &t, 0) != pdTRUE) {               // full: drop the oldest
        TelItem dummy;
        xQueueReceive(telQ, &dummy, 0);
        g_dropped = g_dropped + 1;
        xQueueSend(telQ, &t, 0);
    }
    notifyTask();
}

void alarm(const ofs::AlarmTransition& t) {
    if (!alarmQ || !g_enabled) return;
    if (xQueueSend(alarmQ, &t, 0) != pdTRUE) {             // only a full queue loses the oldest alarm
        ofs::AlarmTransition dummy;
        xQueueReceive(alarmQ, &dummy, 0);
        g_dropped = g_dropped + 1;
        xQueueSend(alarmQ, &t, 0);
    }
    notifyTask();
}

}  // namespace mqtt_link
