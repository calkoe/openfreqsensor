// MeshCore alarm link: BLE central that connects to a nearby MeshCore
// companion node only when a message has to be sent, then disconnects.
//
// Threading: everything (scan, delivery, status) runs in one task on core 0.
// NimBLE callbacks run in the NimBLE host task and only set flags or put
// frames into a queue. Policy (filter, gap, retry) lives in lib/meshcore_proto.
#include "mesh_link.h"
#include <NimBLEDevice.h>
#include <esp_bt.h>
#include <freertos/queue.h>
#include <string.h>
#include <time.h>
#include <algorithm>
#include "app_state.h"
#include "board.h"
#include "config_store.h"
#include "mesh_outbox.h"
#include "mesh_session.h"
#include "ota.h"
#include "settings.h"
#include "syslog.h"

namespace mesh_link {
namespace {

constexpr const char* SVC_UUID = "6E400001-B5A3-F393-E0A9-E50E24DCCA9E";
constexpr const char* RX_UUID = "6E400002-B5A3-F393-E0A9-E50E24DCCA9E";  // we write here
constexpr const char* TX_UUID = "6E400003-B5A3-F393-E0A9-E50E24DCCA9E";  // node notifies here

constexpr uint32_t SCAN_MS = 8000;
constexpr size_t SCAN_MAX = 12;
constexpr uint32_t LOCK_WAIT_MS = 60000;
// Checked before Bluetooth is started, which itself takes about 20 KB.
constexpr uint32_t MIN_FREE_HEAP = 30 * 1024, MIN_BLOCK = 12 * 1024;
constexpr uint32_t STACK = 6144, STACK_OFF = 3072;   // switched off: only drains the queue

enum class MsgType : uint8_t { Alarm, Test, Scan };
struct Msg {
    MsgType type = MsgType::Alarm;
    ofs::AlarmTransition t;
};
struct Frm {
    uint8_t len;
    uint8_t d[mcp::MAX_FRAME];
};

QueueHandle_t cmdQ = nullptr;     // Msg, 8 entries
QueueHandle_t rxQ = nullptr;      // Frm, notifications of the node
bool bleReady = false;            // Bluetooth may be used (its static memory is still reserved)
bool taskOk = false;              // task and queues exist; API is inert otherwise
bool bleReleased = false;         // memory given back, needs a reboot to come back

// Written by NimBLE callbacks, read by the task. Plain flags are enough: one
// writer at a time and the task polls them.
volatile bool sigAuthDone = false, sigLinkLost = false, sigPasskeyAsked = false;
volatile uint32_t sigPin = 0;     // never logged

// Scan results (task writes, other tasks read)
portMUX_TYPE scanMux = portMUX_INITIALIZER_UNLOCKED;
volatile ScanState scanSt = ScanState::Idle;
Node scanRes[SCAN_MAX];
size_t scanN = 0;
volatile bool scanRequested = false;

Settings cfg;                     // task-private copy
uint32_t cfgGen = 0xFFFFFFFF;
mcp::Outbox outbox;
MeshStatus st;
NimBLEClient* client = nullptr;
NimBLERemoteCharacteristic* chRx = nullptr;
NimBLERemoteCharacteristic* chTx = nullptr;

// ------------------------------------------------------------- helpers ----

struct RateLog {
    uint32_t last = 0; uint16_t suppressed = 0;
    bool allow() {
        uint32_t now = app::upS();
        if (last != 0 && now - last < 10) { suppressed++; return false; }
        last = now;
        return true;
    }
};
RateLog failLog;

void publish() {
    st.queued = outbox.queued();
    app::mesh.set(st);
}
void setError(const char* msg) { strlcpy(st.lastError, msg, sizeof st.lastError); }

const char* failText(mcp::Failure f) {
    switch (f) {
        case mcp::Failure::Connect: return "Node nicht gefunden";
        case mcp::Failure::Pair: return "PIN falsch";
        case mcp::Failure::Discover: return "MeshCore-Dienst fehlt";
        case mcp::Failure::Protocol: return "Protokollfehler";
        case mcp::Failure::Timeout: return "Keine Antwort vom Node";
        case mcp::Failure::NoChannel: return "Kanal nicht vorhanden";
        case mcp::Failure::NoContact: return "Kontakt nicht vorhanden";
        case mcp::Failure::NoAck: return "Keine Bestaetigung";
        case mcp::Failure::Disconnected: return "Verbindung verloren";
        case mcp::Failure::Deadline: return "Zeitueberschreitung";
        default: return "Unbekannter Fehler";
    }
}
const char* failTag(mcp::Failure f) {
    switch (f) {
        case mcp::Failure::Connect: return "connect";
        case mcp::Failure::Pair: return "pair";
        case mcp::Failure::Discover: return "discover";
        case mcp::Failure::Protocol: return "protocol";
        case mcp::Failure::Timeout: return "timeout";
        case mcp::Failure::NoChannel: return "nochannel";
        case mcp::Failure::NoContact: return "nocontact";
        case mcp::Failure::NoAck: return "noack";
        case mcp::Failure::Disconnected: return "lost";
        case mcp::Failure::Deadline: return "deadline";
        default: return "?";
    }
}

int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
bool parseContact(const char* hex, uint8_t* out6) {
    for (int i = 0; i < 12; i++) {
        int h = hexVal(hex[i]);
        if (h < 0) return false;   // also stops at the terminator
    }
    for (int i = 0; i < 6; i++) out6[i] = hexVal(hex[2 * i]) << 4 | hexVal(hex[2 * i + 1]);
    return true;
}
bool validAddr(const char* a) {
    if (strlen(a) != 17) return false;
    for (int i = 0; i < 17; i++) {
        if (i % 3 == 2) { if (a[i] != ':') return false; }
        else if (hexVal(a[i]) < 0) return false;
    }
    return true;
}

int32_t secOfDay(uint32_t epoch) {
    if (epoch < 1600000000u) return -1;
    time_t t = (time_t)epoch;
    struct tm tmv;
    if (!localtime_r(&t, &tmv)) return -1;
    return tmv.tm_hour * 3600 + tmv.tm_min * 60 + tmv.tm_sec;
}

void loadConfig() {
    uint32_t g = config::generation();
    if (g == cfgGen) return;
    config::get(cfg);
    cfgGen = g;
    mcp::Outbox::Cfg oc;
    oc.minSev = cfg.meshMinSev;
    oc.gapS = cfg.meshGapS;
    oc.clear = cfg.meshClear;
    outbox.configure(oc);
    strlcpy(st.node, cfg.meshAddr, sizeof st.node);
}

// ------------------------------------------------------ NimBLE callbacks ----

class ClientCb : public NimBLEClientCallbacks {
    void onConnect(NimBLEClient*) override {}
    void onConnectFail(NimBLEClient*, int) override { sigLinkLost = true; }
    void onDisconnect(NimBLEClient*, int) override { sigLinkLost = true; }
    void onPassKeyEntry(NimBLEConnInfo& info) override {
        sigPasskeyAsked = true;
        NimBLEDevice::injectPassKey(info, sigPin);
    }
    void onConfirmPasskey(NimBLEConnInfo& info, uint32_t) override { NimBLEDevice::injectConfirmPasskey(info, false); }
    void onAuthenticationComplete(NimBLEConnInfo& info) override {
        if (info.isEncrypted()) sigAuthDone = true;
    }
};
ClientCb clientCb;

void onNotify(NimBLERemoteCharacteristic*, uint8_t* data, size_t len, bool) {
    if (!rxQ || len == 0 || len > mcp::MAX_FRAME) return;
    Frm f;
    f.len = (uint8_t)len;
    memcpy(f.d, data, len);
    xQueueSend(rxQ, &f, 0);   // full: frame is dropped, the session times out
}

// ------------------------------------------------------------- session ----

bool otaAbort() { return ota::active() || app::standby(); }

// Runs one session against the node. Returns the failure (None = success).
mcp::Failure runSession(const mcp::SessionCfg& scfg, const NimBLEAddress& addr, char* nodeName, size_t nodeCap) {
    sigAuthDone = sigLinkLost = sigPasskeyAsked = false;
    sigPin = cfg.meshPin;
    xQueueReset(rxQ);
    chRx = chTx = nullptr;

    mcp::Session s;
    s.start(scfg, millis());
    uint8_t fr[mcp::MAX_FRAME];
    size_t len;
    mcp::Session::State prev = s.state();
    bool secureStarted = false;

    while (!s.finished()) {
        app::beat(TaskId::Mesh);
        if (otaAbort()) { s.onLinkLost(); break; }
        prev = s.state();
        mcp::Session::Act a = s.poll(millis(), fr, len);
        switch (a) {
            case mcp::Session::Act::Connect:
                s.onConnected(client->connect(addr, true, false, true));
                break;
            case mcp::Session::Act::Secure: {
                secureStarted = true;
                NimBLEConnInfo ci = client->getConnInfo();
                if (ci.isEncrypted() && ci.isAuthenticated()) sigAuthDone = true;
                else if (!client->secureConnection(true)) {
                    ci = client->getConnInfo();
                    if (ci.isEncrypted()) sigAuthDone = true;
                    else s.onSecured(false);
                }
                break;
            }
            case mcp::Session::Act::Discover: {
                NimBLERemoteService* svc = client->getService(SVC_UUID);
                if (svc) { chRx = svc->getCharacteristic(RX_UUID); chTx = svc->getCharacteristic(TX_UUID); }
                bool ok = chRx && chTx && chTx->canNotify() && chRx->canWrite();
                if (ok) ok = chTx->subscribe(true, onNotify, true);
                s.onDiscovered(ok);
                break;
            }
            case mcp::Session::Act::Write:
                // ATT header is 3 bytes; the session only knows frames, so check here
                if (client->getMTU() < len + 3 || !chRx || !chRx->writeValue(fr, len, true)) s.onLinkLost();
                break;
            case mcp::Session::Act::None: break;
        }
        // state transitions driven by callbacks
        if (secureStarted && sigAuthDone) { sigAuthDone = false; secureStarted = false; s.onSecured(true); }
        if (sigLinkLost) { sigLinkLost = false; s.onLinkLost(); }
        Frm f;
        while (xQueueReceive(rxQ, &f, 0) == pdTRUE) {
            mcp::Parsed p;
            if (mcp::decode(f.d, f.len, p) && p.kind == mcp::Kind::SelfInfo && nodeName && p.nodeName[0])
                strlcpy(nodeName, p.nodeName, nodeCap);
            s.onFrame(f.d, f.len, millis());
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    mcp::Failure fail = s.failure();
    // Anything that goes wrong while the pairing is running is a pairing problem.
    if (fail != mcp::Failure::None && prev == mcp::Session::State::WaitSecure && sigPasskeyAsked)
        fail = mcp::Failure::Pair;
    else if (fail == mcp::Failure::Disconnected && prev == mcp::Session::State::WaitSecure)
        fail = mcp::Failure::Pair;

    if (client->isConnected()) {
        client->disconnect();
        for (int i = 0; i < 100 && client->isConnected(); i++) vTaskDelay(pdMS_TO_TICKS(20));
    }
    chRx = chTx = nullptr;
    xQueueReset(rxQ);
    return fail;
}

// Bluetooth runs only during a session or scan: idle it would hold about 20 KB of
// heap that the web server needs.
bool bleStart() {
    if (!NimBLEDevice::init("OFS-Sensor")) { NimBLEDevice::deinit(true); return false; }
    NimBLEDevice::setSecurityAuth(true, true, true);          // bonding, MITM, secure connections
    NimBLEDevice::setSecurityIOCap(BLE_HS_IO_KEYBOARD_ONLY);  // we type the PIN of the node
    NimBLEDevice::setMTU(185);
    return true;
}
void bleStop() {
    chRx = chTx = nullptr;
    client = nullptr;   // deleted by deinit
    if (!NimBLEDevice::deinit(true)) LOGE("mesh", "Bluetooth laesst sich nicht beenden");
}

bool ensureClient() {
    if (client) return true;
    client = NimBLEDevice::createClient();
    if (!client) return false;
    NimBLEClient::Config c = client->getConfig();
    c.connectFailRetries = 0;
    c.deleteOnDisconnect = 0;
    c.deleteOnConnectFail = 0;
    client->setConfig(c);
    client->setClientCallbacks(&clientCb, false);
    client->setConnectTimeout(8000);
    return true;
}

struct LockGuard {
    bool held = false, ble = false;
    ~LockGuard() { if (ble) bleStop(); if (held) app::heavyUnlock(); }
};

struct Outcome { bool ok; bool retryable; };

Outcome deliver(const mcp::Job& job) {
    if (!validAddr(cfg.meshAddr)) { setError("Node nicht gefunden"); return {false, false}; }

    // ---- text
    uint32_t e0 = app::epoch0();
    mcp::TextCtx ctx;
    ctx.name = cfg.devName;
    char text[mcp::MAX_MSG + 1];
    size_t tl;
    if (job.kind == mcp::Job::Kind::Test) {
        ctx.secOfDay = e0 ? secOfDay(e0 + app::upS()) : -1;
        tl = mcp::buildTestText(text, sizeof text, ctx);
    } else {
        // the event time stays correct however long the message waited
        ctx.secOfDay = e0 ? secOfDay(e0 + job.t.event.startUp) : -1;
        tl = mcp::buildAlarmText(text, sizeof text, job.t, ctx);
    }
    if (tl == 0) return {false, false};

    mcp::SessionCfg sc;
    sc.target = cfg.meshTarget == (uint8_t)MeshTarget::Contact ? mcp::Target::Contact : mcp::Target::Channel;
    sc.channel = cfg.meshChannel;
    if (sc.target == mcp::Target::Contact && !parseContact(cfg.meshContact, sc.pub)) {
        setError("Kontakt nicht vorhanden");
        return {false, false};
    }
    strlcpy(sc.text, text, sizeof sc.text);
    sc.epoch = e0 ? e0 + app::upS() : 0;

    // ---- exclusive use of the heap-hungry radio phase
    st.state = MeshState::Connecting;
    publish();
    LockGuard lock;
    uint32_t t0 = millis();
    while (!(lock.held = app::heavyLock(1000))) {
        app::beat(TaskId::Mesh);
        if (millis() - t0 > LOCK_WAIT_MS || otaAbort()) { setError("System ausgelastet"); return {false, true}; }
    }
    if (ESP.getFreeHeap() < MIN_FREE_HEAP || ESP.getMaxAllocHeap() < MIN_BLOCK) {
        setError("Zu wenig Speicher");
        return {false, true};
    }
    if (!(lock.ble = bleStart())) { setError("Bluetooth-Start fehlgeschlagen"); return {false, true}; }
    if (!ensureClient()) { setError("Zu wenig Speicher"); return {false, true}; }

    NimBLEAddress addr(std::string(cfg.meshAddr), cfg.meshAddrType ? 1 : 0);
    st.state = MeshState::Sending;
    publish();

    char nodeName[33] = "";
    mcp::Failure f = runSession(sc, addr, nodeName, sizeof nodeName);
    if (f == mcp::Failure::Pair) {
        // The PIN of the node may have changed: drop our bond once and pair again.
        bool bonded = NimBLEDevice::isBonded(addr);
        NimBLEDevice::deleteBond(addr);
        if (bonded && !otaAbort()) {
            LOGI("mesh", "Kopplung fehlgeschlagen, Bond geloescht, neuer Versuch");
            f = runSession(sc, addr, nodeName, sizeof nodeName);
        }
    }
    if (nodeName[0]) strlcpy(st.node, nodeName, sizeof st.node);

    if (f == mcp::Failure::None) {
        st.lastError[0] = 0;
        return {true, true};
    }
    setError(failText(f));
    bool retry = f != mcp::Failure::NoChannel && f != mcp::Failure::NoContact;
    if (failLog.allow()) {
        LOGW("mesh", "Zustellung fehlgeschlagen: %s (%s)%s", failTag(f), failText(f), failLog.suppressed ? " [weitere unterdrueckt]" : "");
        failLog.suppressed = 0;
    }
    return {false, retry};
}

// ---------------------------------------------------------------- scan ----

void doScan() {
    scanN = 0;
    portENTER_CRITICAL(&scanMux); scanSt = ScanState::Running; portEXIT_CRITICAL(&scanMux);
    LockGuard lock;
    uint32_t t0 = millis();
    while (!(lock.held = app::heavyLock(1000))) {
        app::beat(TaskId::Mesh);
        if (millis() - t0 > LOCK_WAIT_MS) break;
    }
    Node tmp[SCAN_MAX];
    size_t n = 0;
    if (!lock.held || ESP.getFreeHeap() < MIN_FREE_HEAP || ESP.getMaxAllocHeap() < MIN_BLOCK)
        LOGW("mesh", "Scan nicht moeglich, Heap frei %u", (unsigned)ESP.getFreeHeap());
    else if (!(lock.ble = bleStart())) LOGE("mesh", "BLE-Start fehlgeschlagen");
    else {
        NimBLEScan* sc = NimBLEDevice::getScan();
        sc->setActiveScan(true);
        sc->setInterval(100);
        sc->setWindow(40);   // 40 % duty, leaves air time for WiFi beacons
        sc->setMaxResults(20);
        sc->setDuplicateFilter(1);
        sc->clearResults();
        if (sc->start(SCAN_MS, false, true)) {
            while (sc->isScanning()) { app::beat(TaskId::Mesh); vTaskDelay(pdMS_TO_TICKS(100)); }
        }
        NimBLEScanResults r = sc->getResults();
        NimBLEUUID svc(SVC_UUID);
        for (int i = 0; i < r.getCount(); i++) {
            const NimBLEAdvertisedDevice* d = r.getDevice(i);
            if (!d || !d->isAdvertisingService(svc)) continue;
            // keep the strongest SCAN_MAX
            Node nd;
            memset(&nd, 0, sizeof nd);
            strlcpy(nd.name, d->getName().c_str(), sizeof nd.name);
            strlcpy(nd.addr, d->getAddress().toString().c_str(), sizeof nd.addr);
            nd.addrType = d->getAddressType();
            nd.rssi = d->getRSSI();
            if (n < SCAN_MAX) tmp[n++] = nd;
            else {
                size_t w = 0;
                for (size_t k = 1; k < n; k++) if (tmp[k].rssi < tmp[w].rssi) w = k;
                if (nd.rssi > tmp[w].rssi) tmp[w] = nd;
            }
        }
        sc->clearResults();   // release the advertised-device objects
        std::sort(tmp, tmp + n, [](const Node& a, const Node& b) { return a.rssi > b.rssi; });
    }
    portENTER_CRITICAL(&scanMux);
    memcpy(scanRes, tmp, n * sizeof(Node));
    scanN = n;
    scanSt = ScanState::Done;
    portEXIT_CRITICAL(&scanMux);
    LOGI("mesh", "Scan beendet: %u Node(s)", (unsigned)n);
}

// ---------------------------------------------------------------- task ----

void handle(const Msg& m, uint32_t now) {
    switch (m.type) {
        case MsgType::Alarm: outbox.onTransition(m.t, now); break;
        case MsgType::Test: outbox.queueTest(now); break;
        case MsgType::Scan: scanRequested = true; break;
    }
}

void task(void*) {
    app::beat(TaskId::Mesh);
    uint32_t lastPub = 0;
    for (;;) {
        app::beat(TaskId::Mesh);
        loadConfig();

        if (!cfg.meshOn) {
            Msg m;
            while (xQueueReceive(cmdQ, &m, 0) == pdTRUE) {}
            outbox.reset();
            if (st.state != MeshState::Off) { st.state = MeshState::Off; publish(); }
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        if (!bleReady) {
            // Switched on at runtime but the Bluetooth memory was given back at boot.
            if (st.state != MeshState::Error) {
                setError("Neustart erforderlich");
                st.state = MeshState::Error;
                publish();
                LOGI("mesh", "MeshCore aktiviert, Neustart noetig");
            }
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        uint32_t now = app::upS();
        // wait for work: either a message or the next due time
        uint32_t w = outbox.waitS(now);
        uint32_t waitMs = w == 0xFFFFFFFFu ? 1000 : std::min<uint32_t>(w * 1000u, 1000u);
        Msg m;
        if (waitMs > 0 && xQueueReceive(cmdQ, &m, pdMS_TO_TICKS(waitMs)) == pdTRUE) {
            do { handle(m, app::upS()); } while (xQueueReceive(cmdQ, &m, 0) == pdTRUE);
        }
        now = app::upS();

        if (otaAbort()) {   // BLE would only take bandwidth and heap from the update
            vTaskDelay(pdMS_TO_TICKS(250));   // must block: a due job would otherwise spin and starve idle
            continue;
        }

        if (scanRequested) {
            scanRequested = false;
            doScan();
            continue;
        }

        mcp::Job job;
        if (outbox.next(now, job)) {
            Outcome o = deliver(job);
            now = app::upS();
            mcp::Outbox::Result r = outbox.complete(o.ok, o.retryable, now);
            if (r == mcp::Outbox::Result::Sent) {
                st.sent++;
                st.lastOkUp = now ? now : 1;
                st.state = MeshState::Idle;
                LOGI("mesh", "Meldung zugestellt (%s)", job.kind == mcp::Job::Kind::Test ? "Test" : "Alarm");
            } else {
                st.failed++;
                st.state = MeshState::Error;
                if (r == mcp::Outbox::Result::GaveUp) LOGW("mesh", "Meldung verworfen (%s)", st.lastError);
            }
            publish();
            lastPub = now;
        } else if (st.state != MeshState::Idle && st.state != MeshState::Error) {
            st.state = MeshState::Idle;
            publish();
        } else if (now != lastPub) {
            lastPub = now;
            if (st.queued != outbox.queued()) publish();
        }
        vTaskDelay(pdMS_TO_TICKS(10));   // every pass yields at least once
        // an idle state with nothing left to retry is not an error any more
        if (st.state == MeshState::Error && outbox.queued() == 0 && !outbox.inFlight() && now - lastPub > 60) {
            st.state = MeshState::Idle;
            publish();
        }
    }
}

}  // namespace

// ----------------------------------------------------------------- API ----

void begin() {
    config::get(cfg);
    cfgGen = config::generation();
    loadConfig();
    st = MeshStatus();
    strlcpy(st.node, cfg.meshAddr, sizeof st.node);

    cmdQ = xQueueCreate(8, sizeof(Msg));
    if (!cfg.meshOn) {
        // Give the Bluetooth memory (about 60 KB with the controller's data/bss) back
        // to the heap. btInUse() is hard wired to true on ESP32, so initArduino()
        // never does this. Needs a reboot to get Bluetooth back.
        esp_err_t e = esp_bt_mem_release(ESP_BT_MODE_BTDM);
        bleReleased = e == ESP_OK;
        LOGI("mesh", "MeshCore aus, Bluetooth-Speicher %s", bleReleased ? "freigegeben" : "nicht freigegeben");
        st.state = MeshState::Off;
        publish();
    } else {
        rxQ = xQueueCreate(6, sizeof(Frm));
        if (!rxQ || !cmdQ) { LOGE("mesh", "Keine Queue"); setError("Zu wenig Speicher"); st.state = MeshState::Error; publish(); return; }
        esp_bt_mem_release(ESP_BT_MODE_CLASSIC_BT);
        bleReady = true;
        st.state = MeshState::Idle;
        LOGI("mesh", "MeshCore bereit, Heap frei %u", (unsigned)ESP.getFreeHeap());
        publish();
    }
    TaskHandle_t h = nullptr;
    if (cmdQ && (rxQ || !cfg.meshOn) &&
        xTaskCreatePinnedToCore(task, "mesh", cfg.meshOn ? STACK : STACK_OFF, nullptr, board::PRIO_MESH, &h, 0) == pdPASS) {
        app::registerTask(TaskId::Mesh, h);
        taskOk = true;
    } else {
        LOGE("mesh", "Task nicht gestartet");
        taskOk = false;
        setError("Task nicht gestartet");
        st.state = cfg.meshOn ? MeshState::Error : MeshState::Off;
        publish();
    }
}

void alarm(const ofs::AlarmTransition& t) {
    if (!taskOk || !cfg.meshOn || !bleReady) return;   // cfg read racy but only a bool
    Msg m;
    m.type = MsgType::Alarm;
    m.t = t;
    if (xQueueSend(cmdQ, &m, 0) != pdTRUE) {
        Msg old;   // queue full: drop the oldest, the newest state matters most
        xQueueReceive(cmdQ, &old, 0);
        xQueueSend(cmdQ, &m, 0);
    }
}

bool sendTest() {
    if (!taskOk || !bleReady || app::mesh.get().state == MeshState::Off) return false;
    Msg m;
    m.type = MsgType::Test;
    return xQueueSend(cmdQ, &m, 0) == pdTRUE;
}

bool startScan() {
    if (!taskOk || !bleReady || app::mesh.get().state == MeshState::Off) return false;
    if (scanSt == ScanState::Running) return true;
    Msg m;
    m.type = MsgType::Scan;
    portENTER_CRITICAL(&scanMux); scanSt = ScanState::Running; portEXIT_CRITICAL(&scanMux);
    if (xQueueSend(cmdQ, &m, 0) != pdTRUE) {
        portENTER_CRITICAL(&scanMux); scanSt = ScanState::Idle; portEXIT_CRITICAL(&scanMux);
        return false;
    }
    return true;
}

ScanState scanState() { return scanSt; }

size_t scanResults(Node* out, size_t max) {
    portENTER_CRITICAL(&scanMux);
    size_t n = std::min(scanN, max);
    if (scanSt == ScanState::Done && out) memcpy(out, scanRes, n * sizeof(Node));
    else n = 0;
    portEXIT_CRITICAL(&scanMux);
    return n;
}

}  // namespace mesh_link
