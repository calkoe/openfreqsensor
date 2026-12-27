// MeshCore link: BLE central that connects to a nearby MeshCore companion node
// only when a message has to be sent, then disconnects. With mesh.query it stays
// connected and answers requests such as "get frequency" as well.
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
#include "data_store.h"
#include "mesh_session.h"
#include "ota.h"
#include "outbox.h"
#include "push_link.h"
#include "settings.h"
#include "syslog.h"

// One connection and no mesh advertising filter: the defaults cost several KB more.
// Linked with --wrap=esp_bt_controller_init.
extern "C" esp_err_t __real_esp_bt_controller_init(esp_bt_controller_config_t* c);
extern "C" esp_err_t __wrap_esp_bt_controller_init(esp_bt_controller_config_t* c) {
    c->ble_max_conn = 1;
    c->normal_adv_size = 20;
    c->mesh_adv_size = 0;
    c->scan_duplicate_mode = 0;
    return __real_esp_bt_controller_init(c);
}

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

config::Ref cfg;                  // mesh task only
volatile bool g_meshOn = false;   // for the other tasks
uint32_t cfgGen = 0xFFFFFFFF;
notify::Outbox outbox;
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
        case mcp::Failure::Connect: return "Node not found";
        case mcp::Failure::Pair: return "Wrong PIN";
        case mcp::Failure::Discover: return "MeshCore service missing";
        case mcp::Failure::Protocol: return "Protocol error";
        case mcp::Failure::Timeout: return "No answer from the node";
        case mcp::Failure::NoChannel: return "Channel not found";
        case mcp::Failure::NoContact: return "Contact not found";
        case mcp::Failure::NoAck: return "Not confirmed";
        case mcp::Failure::Disconnected: return "Connection lost";
        case mcp::Failure::Deadline: return "Timeout";
        default: return "Unknown error";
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
    if (!settings::isPubKey(hex)) return false;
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

bool hasNode() { return validAddr(cfg->meshAddr) || cfg->meshNode[0]; }

// What a name turned out to be. Kept until the settings change or it stops working, so
// that an alarm does not have to wait for a search.
struct Known {
    bool node = false, contact = false;
    NimBLEAddress addr;
    uint8_t pub[mcp::PUBKEY_PREFIX];
} known;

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
    cfg = config::current();
    g_meshOn = cfg->meshOn;
    cfgGen = g;
    notify::Outbox::Cfg oc;
    oc.minSev = cfg->meshMinSev;
    oc.gapS = cfg->meshGapS;
    oc.clear = cfg->meshClear;
    outbox.configure(oc);
    known.node = known.contact = false;
    constexpr const char* NO_NODE = "No node configured";
    if (cfg->meshOn && !hasNode()) setError(NO_NODE);
    else if (!strcmp(st.lastError, NO_NODE)) st.lastError[0] = 0;
    strlcpy(st.node, cfg->meshNode[0] ? cfg->meshNode : cfg->meshAddr, sizeof st.node);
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

// Contact searched by name, set before the connection is made. A node sends its whole
// list (hundreds of entries) faster than the task empties the queue, so everything else
// is dropped on arrival.
char wantContact[33] = "";

void onNotify(NimBLERemoteCharacteristic*, uint8_t* data, size_t len, bool) {
    if (!rxQ || len == 0 || len > mcp::MAX_FRAME) return;
    if (data[0] == mcp::RESP_CONTACT) {
        mcp::Parsed p;
        if (!mcp::decode(data, len, p) || !mcp::nameMatch(p.nodeName, wantContact)) return;
    }
    Frm f;
    f.len = (uint8_t)len;
    memcpy(f.d, data, len);
    xQueueSend(rxQ, &f, 0);   // full: frame is dropped, the session times out
}

// ------------------------------------------------------------- session ----

bool otaAbort() { return ota::active() || app::standby(); }

// Connects the session with the Bluetooth stack.
struct Driver {
    mcp::Session s;
    mcp::Session::State prev = mcp::Session::State::Idle;
    bool secureStarted = false;

    void start(const mcp::SessionCfg& scfg) {
        sigAuthDone = sigLinkLost = sigPasskeyAsked = false;
        sigPin = cfg->meshPin;
        xQueueReset(rxQ);
        chRx = chTx = nullptr;
        strlcpy(wantContact, scfg.contactName, sizeof wantContact);
        s.start(scfg, millis());
    }

    // One pass: next action, callbacks, received frames.
    template <typename OnMsg>
    void step(const NimBLEAddress& addr, OnMsg onMsg) {
        uint8_t fr[mcp::MAX_FRAME];
        size_t len;
        prev = s.state();
        switch (s.poll(millis(), fr, len)) {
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
            if (mcp::decode(f.d, f.len, p) && p.kind == mcp::Kind::SelfInfo && p.nodeName[0])
                strlcpy(st.node, p.nodeName, sizeof st.node);
            s.onFrame(f.d, f.len, millis());
            if (s.takeMessage(p)) onMsg(p);
        }
    }

    // Ends the connection and returns the failure (None = success).
    mcp::Failure finish() {
        mcp::Failure fail = s.failure();
        // Anything that goes wrong while the pairing is running is a pairing problem.
        if (prev == mcp::Session::State::WaitSecure &&
            (fail == mcp::Failure::Disconnected || (fail != mcp::Failure::None && sigPasskeyAsked)))
            fail = mcp::Failure::Pair;
        if (client->isConnected()) {
            // isConnected() is false as soon as the request is out. Only the callback says that
            // the link is gone; before that the client could not be deleted and would block
            // every later session. Longer than the supervision timeout, so it always comes.
            sigLinkLost = false;
            client->disconnect();
            for (int i = 0; i < 300 && !sigLinkLost; i++) { app::beat(TaskId::Mesh); vTaskDelay(pdMS_TO_TICKS(20)); }
            vTaskDelay(pdMS_TO_TICKS(20));   // the library finishes its own callback
        }
        chRx = chTx = nullptr;
        xQueueReset(rxQ);
        return fail;
    }
};

// Remembers the contact that a session found by its name.
void learn(const mcp::Session& s) {
    if (!s.resolved() || cfg->meshTarget != (uint8_t)MeshTarget::Contact) return;
    memcpy(known.pub, s.pub(), sizeof known.pub);
    known.contact = true;
}
// Forgets what did not work, the next attempt searches again.
void forget(mcp::Failure f) {
    if (f == mcp::Failure::Connect) known.node = false;
    if (f == mcp::Failure::NoContact) known.contact = false;
}

// Best of the last minute: single readings are often 50 dB too low (radio shared with WiFi).
int8_t readRssi(bool first) {
    static int8_t last[4];
    static uint8_t pos = 0;
    const int r = client->getRssi();
    if (first) memset(last, -127, sizeof last);
    last[pos++ % 4] = r < 0 && r > -127 ? r : -127;
    const int8_t best = *std::max_element(last, last + 4);
    return best == -127 ? 0 : best;
}

// Runs one delivery. Returns the failure (None = success).
mcp::Failure runSession(const mcp::SessionCfg& scfg, const NimBLEAddress& addr) {
    Driver d;
    d.start(scfg);
    while (!d.s.finished()) {
        app::beat(TaskId::Mesh);
        if (otaAbort()) { d.s.onLinkLost(); break; }
        d.step(addr, [](const mcp::Parsed&) {});
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    mcp::Failure f = d.finish();
    learn(d.s);
    forget(f);
    return f;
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
    if (NimBLEDevice::deinit(true)) return;
    LOGE("mesh", "Bluetooth cannot be stopped");
    if (app::upS() > 3600) app::requestReboot("Bluetooth blocked");   // at most once per hour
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

uint32_t epochNow() { uint32_t e0 = app::epoch0(); return e0 ? e0 + app::upS() : 0; }

size_t jobText(const notify::Job& job, char* text, size_t cap) {
    uint32_t e0 = app::epoch0();
    mcp::TextCtx ctx;
    ctx.name = cfg->devName;
    if (job.kind == notify::Job::Kind::Test) {
        ctx.secOfDay = e0 ? secOfDay(e0 + app::upS()) : -1;
        return mcp::buildTestText(text, cap, ctx);
    }
    // the event time stays correct however long the message waited
    ctx.secOfDay = e0 ? secOfDay(e0 + job.t.event.startUp) : -1;
    return mcp::buildAlarmText(text, cap, job.t, ctx);
}

size_t freqText(char* text, size_t cap) {
    mcp::FreqReport r;
    MeasureStatus m = app::measure.get();
    r.valid = m.running && m.est.valid() && app::upMs() - m.estUpMs < 3000;
    r.hz = m.est.fDisplay;
    r.m15.ok = store::range(15 * 60, r.m15.lo, r.m15.hi);
    r.h1.ok = store::range(3600, r.h1.lo, r.h1.hi);
    r.h24.ok = store::range(86400, r.h24.lo, r.h24.hi);
    r.dataS = app::upS();
    mcp::TextCtx ctx;
    ctx.name = cfg->devName;
    return mcp::buildFreqText(text, cap, r, ctx);
}

size_t alarmText(char* text, size_t cap, const mcp::TextCtx& ctx) {
    ofs::AlarmEvent ev[8];                 // newest first
    const size_t n = store::events(0, ev, 8);
    mcp::AlarmReport r;
    r.nowUp = app::upS();
    r.any = n > 0;
    if (n) r.event = ev[0];
    for (size_t i = 0; i < n; i++) if (ev[i].active) { r.event = ev[i]; break; }
    return mcp::buildAlarmReport(text, cap, r, ctx);
}

size_t answerText(mcp::Query q, char* text, size_t cap) {
    mcp::TextCtx ctx;
    ctx.name = cfg->devName;
    const MeasureStatus m = app::measure.get();
    const bool valid = m.running && m.est.valid() && app::upMs() - m.estUpMs < 3000;
    switch (q) {
        case mcp::Query::Frequency: return freqText(text, cap);
        case mcp::Query::Rocof: {
            mcp::RocofReport r;
            r.valid = valid; r.rocof = m.est.rocof; r.hz = m.est.fDisplay; r.limit = cfg->limRocof;
            return mcp::buildRocofText(text, cap, r, ctx);
        }
        case mcp::Query::Alarm: return alarmText(text, cap, ctx);
        case mcp::Query::Limits: return mcp::buildLimitsText(text, cap, cfg->limits(), ctx);
        case mcp::Query::Status: {
            const NetStatus n = app::net.get();
            const MqttStatus q2 = app::mqtt.get();
            mcp::StatusReport r;
            r.signal = valid; r.wifi = n.staUp; r.wifiRssi = n.rssi;
            r.mqttOn = q2.enabled; r.mqttUp = q2.connected;
            r.upS = app::upS(); r.heapFree = ESP.getFreeHeap(); r.version = OFS_VERSION;
            return mcp::buildStatusText(text, cap, r, ctx);
        }
        case mcp::Query::Help: return mcp::buildHelpText(text, cap, ctx);
        default: return 0;
    }
}

bool target(mcp::SessionCfg& sc) {
    if (!hasNode()) { setError("No node configured"); return false; }
    sc.target = cfg->meshTarget == (uint8_t)MeshTarget::Contact ? mcp::Target::Contact : mcp::Target::Channel;
    sc.channel = cfg->meshChannel;
    if (sc.target == mcp::Target::Channel) strlcpy(sc.channelName, cfg->meshChName, sizeof sc.channelName);
    else if (!parseContact(cfg->meshContact, sc.pub)) {
        if (!cfg->meshContact[0]) { setError("No contact configured"); return false; }
        if (known.contact) memcpy(sc.pub, known.pub, sizeof sc.pub);
        else strlcpy(sc.contactName, cfg->meshContact, sizeof sc.contactName);
    }
    sc.epoch = epochNow();
    return true;
}

// Keeps the nodes only: a list of all Bluetooth devices nearby would take several KB.
Node found[SCAN_MAX];
volatile size_t nFound = 0;

class ScanCb : public NimBLEScanCallbacks {
    void onResult(const NimBLEAdvertisedDevice* d) override {
        static const NimBLEUUID svc(SVC_UUID);
        if (!d->isAdvertisingService(svc)) return;
        Node nd;
        memset(&nd, 0, sizeof nd);
        strlcpy(nd.name, d->getName().c_str(), sizeof nd.name);
        strlcpy(nd.addr, d->getAddress().toString().c_str(), sizeof nd.addr);
        nd.addrType = d->getAddressType();
        nd.rssi = d->getRSSI();
        size_t n = nFound, w = 0;
        for (size_t k = 0; k < n; k++) {
            if (!strcmp(found[k].addr, nd.addr)) { if (!nd.name[0]) strlcpy(nd.name, found[k].name, sizeof nd.name); found[k] = nd; return; }
            if (found[k].rssi < found[w].rssi) w = k;
        }
        if (n < SCAN_MAX) { found[n] = nd; nFound = n + 1; }
        else if (nd.rssi > found[w].rssi) found[w] = nd;   // keep the strongest
    }
} scanCb;

// Fills found[]. Bluetooth must be on. Ends early once stop() is true.
template <typename Stop>
void scan(Stop stop) {
    NimBLEScan* sc = NimBLEDevice::getScan();
    sc->setScanCallbacks(&scanCb, false);
    sc->setActiveScan(true);
    sc->setInterval(100);
    sc->setWindow(40);   // 40 % duty, leaves air time for WiFi beacons
    sc->setMaxResults(0);   // callbacks only
    sc->setDuplicateFilter(1);
    nFound = 0;
    if (!sc->start(SCAN_MS, false, true)) return;
    while (sc->isScanning()) {
        app::beat(TaskId::Mesh);
        vTaskDelay(pdMS_TO_TICKS(100));
        if (stop()) sc->stop();
    }
    vTaskDelay(pdMS_TO_TICKS(50));   // a last callback may still run
}

// Nodes advertise "MeshCore-<name>", both forms are accepted.
bool isNode(const char* adv) {
    constexpr const char* PRE = "MeshCore-";
    return mcp::nameMatch(adv, cfg->meshNode) || (!strncmp(adv, PRE, strlen(PRE)) && mcp::nameMatch(adv + strlen(PRE), cfg->meshNode));
}

// Address of the node, searched by its name if no address is set.
bool nodeAddr(NimBLEAddress& addr) {
    if (validAddr(cfg->meshAddr)) { addr = NimBLEAddress(std::string(cfg->meshAddr), cfg->meshAddrType ? 1 : 0); return true; }
    if (known.node) { addr = known.addr; return true; }
    auto match = [] {
        int best = -1;
        for (size_t i = 0; i < nFound; i++)
            if (isNode(found[i].name) && (best < 0 || found[i].rssi > found[best].rssi)) best = (int)i;
        return best;
    };
    scan([&] { return otaAbort() || match() >= 0; });
    const int i = match();
    if (i < 0) return false;
    known.addr = NimBLEAddress(std::string(found[i].addr), found[i].addrType);
    known.node = true;
    addr = known.addr;
    return true;
}

// Exclusive use of the heap-hungry radio phase.
bool radioOn(LockGuard& lock) {
    uint32_t t0 = millis();
    while (!(lock.held = app::heavyLock(1000))) {
        app::beat(TaskId::Mesh);
        if (millis() - t0 > LOCK_WAIT_MS || otaAbort()) { setError("System busy"); return false; }
    }
    if (ESP.getFreeHeap() < MIN_FREE_HEAP || ESP.getMaxAllocHeap() < MIN_BLOCK) { setError("Not enough memory"); return false; }
    if (!(lock.ble = bleStart())) { setError("Bluetooth start failed"); return false; }
    if (!ensureClient()) { setError("Bluetooth blocked"); return false; }
    return true;
}

// The PIN of the node may have changed: drop our bond. True if there was one.
bool dropBond(const NimBLEAddress& addr) {
    bool bonded = NimBLEDevice::isBonded(addr);
    NimBLEDevice::deleteBond(addr);
    if (bonded) LOGI("mesh", "Pairing failed, bond deleted, trying again");
    return bonded;
}

bool retryable(mcp::Failure f) { return f != mcp::Failure::NoChannel && f != mcp::Failure::NoContact; }

void logFailure(mcp::Failure f) {
    setError(failText(f));
    if (!failLog.allow()) return;
    LOGW("mesh", "Delivery failed: %s (%s)%s", failTag(f), failText(f), failLog.suppressed ? " [more suppressed]" : "");
    failLog.suppressed = 0;
}

Outcome deliver(const notify::Job& job) {
    mcp::SessionCfg sc;
    if (!target(sc) || !jobText(job, sc.text, mcp::MAX_MSG + 1)) return {false, false};
    st.state = MeshState::Connecting;
    publish();
    LockGuard lock;
    if (!radioOn(lock)) return {false, true};
    st.state = MeshState::Sending;
    publish();

    NimBLEAddress addr;
    mcp::Failure f = nodeAddr(addr) ? runSession(sc, addr) : mcp::Failure::Connect;
    if (f == mcp::Failure::Pair && dropBond(addr) && !otaAbort()) f = runSession(sc, addr);
    if (f == mcp::Failure::None) { st.lastError[0] = 0; return {true, true}; }
    logFailure(f);
    return {false, retryable(f)};
}

// Books the outcome of a job from the outbox.
void finishJob(const notify::Job& job, Outcome o) {
    uint32_t now = app::upS();
    notify::Outbox::Result r = outbox.complete(o.ok, o.retryable, now);
    if (r == notify::Outbox::Result::Sent) {
        st.sent++;
        st.lastOkUp = now ? now : 1;
        st.state = MeshState::Idle;
        LOGI("mesh", "Message delivered (%s)", job.kind == notify::Job::Kind::Test ? "Test" : "Alarm");
    } else {
        st.failed++;
        st.state = MeshState::Error;
        if (r == notify::Outbox::Result::GaveUp) LOGW("mesh", "Message dropped (%s)", st.lastError);
    }
    publish();
}

void handle(const Msg& m, uint32_t now) {
    switch (m.type) {
        case MsgType::Alarm: outbox.onTransition(m.t, now); break;
        case MsgType::Test: outbox.queueTest(now); break;
        case MsgType::Scan: scanRequested = true; break;
    }
}

// ------------------------------------------------------------ listening ----

constexpr uint32_t ANSWER_GAP_S = 20;      // air time is scarce, the same request again is ignored
constexpr uint32_t ANSWER_PAUSE_S = 5;     // between two different answers
constexpr uint32_t STALE_S = 600;          // requests that waited in the node this long are not answered

bool sameNode(const Settings& a, const Settings& b) {
    return a.meshOn == b.meshOn && a.meshQuery == b.meshQuery && a.meshAddrType == b.meshAddrType && a.meshPin == b.meshPin &&
           a.meshTarget == b.meshTarget && a.meshChannel == b.meshChannel && !strcmp(a.meshAddr, b.meshAddr) &&
           !strcmp(a.meshContact, b.meshContact) && !strcmp(a.meshNode, b.meshNode) && !strcmp(a.meshChName, b.meshChName);
}

// Whether Bluetooth has to make room for Pushover now.
bool pushTurn(bool busy) {
    const uint32_t ms = push_link::radioWantedMs();
    return ms && (!busy || ms > 45000);
}

// Stays connected, answers requests and sends the alarms. Returns when the link is
// lost, the settings change or something else needs Bluetooth. True: it was up.
bool listen() {
    static uint32_t answered[(size_t)mcp::Query::COUNT];   // uptime per request
    static uint32_t lastAnswer = 0;
    uint32_t pending = 0;                  // one bit per request
    notify::Job job;
    mcp::SessionCfg sc;
    sc.listen = true;
    LockGuard lock;
    st.state = MeshState::Connecting;
    publish();
    mcp::Failure f = mcp::Failure::None;
    bool up = false, jobSent = false, answerSent = false;
    NimBLEAddress addr;
    const bool ready = target(sc) && radioOn(lock);
    if (ready && !nodeAddr(addr)) logFailure(f = mcp::Failure::Connect);
    else if (ready) {
        const config::Ref was = cfg;
        Driver d;
        d.start(sc);
        while (!d.s.finished()) {
            app::beat(TaskId::Mesh);
            if (otaAbort() || scanRequested) break;
            loadConfig();
            if (!sameNode(*was, *cfg)) break;
            Msg m;
            while (xQueueReceive(cmdQ, &m, 0) == pdTRUE) handle(m, app::upS());
            // Pushover needs the memory of Bluetooth. Own messages first, unless that takes too long.
            if (pushTurn(jobSent || answerSent || outbox.waitS(app::upS()) == 0)) break;

            d.step(addr, [&](const mcp::Parsed& p) {
                const bool chan = sc.target == mcp::Target::Channel;
                if (p.txtType != 0 || p.kind != (chan ? mcp::Kind::ChannelMsg : mcp::Kind::ContactMsg)) return;
                if (chan ? p.chIdx != d.s.channel() : memcmp(p.from, d.s.pub(), sizeof sc.pub) != 0) return;
                const size_t q = (size_t)mcp::parseQuery(p.text, chan);
                if (!q) return;
                uint32_t e = epochNow();
                if (!d.s.drained() && e && (e > p.time ? e - p.time : p.time - e) > STALE_S) return;
                if (answered[q] && app::upS() - answered[q] < ANSWER_GAP_S) return;
                pending |= 1u << q;
            });

            static uint32_t rssiAt = 0;
            if (up && app::upS() - rssiAt >= 15) { rssiAt = app::upS(); st.rssi = readRssi(false); publish(); }
            if (!up && d.s.listening()) {
                up = st.linked = true;
                st.rssi = readRssi(true);
                learn(d.s);
                st.lastError[0] = 0;
                st.state = MeshState::Idle;
                LOGI("mesh", "Connected, waiting for requests, free heap %u", (unsigned)ESP.getFreeHeap());
                publish();
            }
            mcp::Failure res;
            if (d.s.takeResult(res)) {
                if (res != mcp::Failure::None) logFailure(res);
                forget(res);
                if (jobSent) finishJob(job, {res == mcp::Failure::None, retryable(res)});
                else if (answerSent && res == mcp::Failure::None) LOGI("mesh", "Request answered");
                jobSent = answerSent = false;
                st.state = MeshState::Idle;
                publish();
            }
            if (d.s.ready()) {
                char text[mcp::MAX_MSG + 1];
                if (outbox.next(app::upS(), job)) {   // alarms first
                    jobSent = jobText(job, text, sizeof text) && d.s.sendText(text, epochNow(), millis());
                    if (!jobSent) finishJob(job, {false, false});
                } else if (pending && (!lastAnswer || app::upS() - lastAnswer >= ANSWER_PAUSE_S)) {
                    const size_t q = __builtin_ctz(pending);
                    pending &= ~(1u << q);
                    lastAnswer = answered[q] = app::upS();
                    answerSent = answerText((mcp::Query)q, text, sizeof text) && d.s.sendText(text, epochNow(), millis());
                }
                if (jobSent || answerSent) { st.state = MeshState::Sending; publish(); }
            }
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        f = d.finish();
        forget(f);
        if (f == mcp::Failure::Pair) dropBond(addr);
        if (f != mcp::Failure::None) logFailure(f);
    } else if (st.lastError[0] && failLog.allow()) LOGW("mesh", "No connection to the node: %s", st.lastError);
    st.linked = false;
    st.rssi = 0;
    // An alarm that was due keeps its own retry times.
    if (!jobSent && st.lastError[0] && outbox.next(app::upS(), job)) jobSent = true;
    if (jobSent) finishJob(job, {false, retryable(f)});
    st.state = st.lastError[0] ? MeshState::Error : MeshState::Idle;
    publish();
    return up;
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
    nFound = 0;
    if (!lock.held || ESP.getFreeHeap() < MIN_FREE_HEAP || ESP.getMaxAllocHeap() < MIN_BLOCK)
        LOGW("mesh", "Scan not possible, free heap %u", (unsigned)ESP.getFreeHeap());
    else if (!(lock.ble = bleStart())) LOGE("mesh", "BLE start failed");
    else {
        scan(otaAbort);
        std::sort(found, found + nFound, [](const Node& a, const Node& b) { return a.rssi > b.rssi; });
    }
    const size_t n = nFound;
    portENTER_CRITICAL(&scanMux);
    memcpy(scanRes, found, n * sizeof(Node));
    scanN = n;
    scanSt = ScanState::Done;
    portEXIT_CRITICAL(&scanMux);
    LOGI("mesh", "Scan finished: %u node(s)", (unsigned)n);
}

// ---------------------------------------------------------------- task ----

void task(void*) {
    app::beat(TaskId::Mesh);
    uint32_t lastPub = 0;
    for (;;) {
        app::beat(TaskId::Mesh);
        loadConfig();

        if (!cfg->meshOn) {
            Msg m;
            while (xQueueReceive(cmdQ, &m, 0) == pdTRUE) {}
            outbox.reset();
            scanRequested = false;
            if (scanSt == ScanState::Running) scanSt = ScanState::Idle;
            if (st.state != MeshState::Off) { st.state = MeshState::Off; publish(); }
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        if (!bleReady) {
            // Switched on at runtime but the Bluetooth memory was given back at boot.
            if (st.state != MeshState::Error) {
                setError("Restart required");
                st.state = MeshState::Error;
                publish();
                LOGI("mesh", "MeshCore enabled, restart required");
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

        if (pushTurn(outbox.waitS(now) == 0)) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        if (scanRequested) {
            scanRequested = false;
            doScan();
            continue;
        }

        if (cfg->meshQuery && hasNode()) {
            static uint32_t retryAt = 15, retryS = 10;   // first WiFi and the web server, both need heap to start
            if (outbox.waitS(now) == 0 || (int32_t)(now - retryAt) >= 0) {
                if (listen()) retryS = 10;
                const bool paused = push_link::radioWantedMs() != 0;   // no failure: go on as soon as the node is visible again
                retryAt = app::upS() + (paused ? 3 : retryS);
                if (!paused && retryS < 300) retryS *= 2;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        notify::Job job;
        if (outbox.next(now, job)) {
            finishJob(job, deliver(job));
            now = app::upS();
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
    st = MeshStatus();
    loadConfig();

    cmdQ = xQueueCreate(8, sizeof(Msg));
    if (!cfg->meshOn) {
        // Give the Bluetooth memory (about 60 KB with the controller's data/bss) back
        // to the heap. btInUse() is hard wired to true on ESP32, so initArduino()
        // never does this. Needs a reboot to get Bluetooth back.
        esp_err_t e = esp_bt_mem_release(ESP_BT_MODE_BTDM);
        bleReleased = e == ESP_OK;
        LOGI("mesh", "MeshCore off, Bluetooth memory %s", bleReleased ? "released" : "not released");
        st.state = MeshState::Off;
        publish();
    } else {
        rxQ = xQueueCreate(6, sizeof(Frm));
        if (!rxQ || !cmdQ) { LOGE("mesh", "No queue"); setError("Not enough memory"); st.state = MeshState::Error; publish(); return; }
        esp_bt_mem_release(ESP_BT_MODE_CLASSIC_BT);
        bleReady = true;
        st.state = MeshState::Idle;
        LOGI("mesh", "MeshCore ready, free heap %u", (unsigned)ESP.getFreeHeap());
        publish();
    }
    TaskHandle_t h = nullptr;
    if (cmdQ && (rxQ || !cfg->meshOn) &&
        xTaskCreatePinnedToCore(task, "mesh", cfg->meshOn ? STACK : STACK_OFF, nullptr, board::PRIO_MESH, &h, 0) == pdPASS) {
        app::registerTask(TaskId::Mesh, h);
        taskOk = true;
    } else {
        LOGE("mesh", "Task not started");
        taskOk = false;
        setError("Task not started");
        st.state = cfg->meshOn ? MeshState::Error : MeshState::Off;
        publish();
    }
}

void alarm(const ofs::AlarmTransition& t) {
    if (!taskOk || !g_meshOn || !bleReady) return;
    Msg m;
    m.type = MsgType::Alarm;
    m.t = t;
    if (xQueueSend(cmdQ, &m, 0) != pdTRUE) {
        Msg old;   // queue full: drop the oldest, the newest state matters most
        xQueueReceive(cmdQ, &old, 0);
        xQueueSend(cmdQ, &m, 0);
    }
}

bool active() { return bleReady; }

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
