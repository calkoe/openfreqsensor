#include "push_link.h"
#include <Arduino.h>
#include <atomic>
#include <memory>
#include <new>
#include <string.h>
#include <time.h>
#include "app_state.h"
#include "board.h"
#include "config_store.h"
#include "data_store.h"
#include "meshcore_proto.h"
#include "ota.h"
#include "outbox.h"
#include "pushover.h"
#include "syslog.h"
#include "tls_client.h"

extern const uint8_t ofsCaBundle[] asm("_binary_data_x509_crt_bundle_bin_start");

namespace push_link {
namespace {

constexpr int N = Settings::PUSH_ACCOUNTS;
constexpr uint32_t STACK = 9216;                    // certificate check, as for MQTT over TLS
constexpr uint32_t RESERVE = 20 * 1024;             // for WiFi, web server and MQTT meanwhile
constexpr uint32_t HEAP_NEEDED = STACK + TlsClient::HEAP_NEEDED - TlsClient::SHORT_SAVES + pushover::MAX_REQUEST + RESERVE;
constexpr uint32_t WAIT_MS = 90000;                 // for the memory; after that it counts as a failed attempt
constexpr uint32_t STUCK_MS = 300000;

QueueHandle_t queue = nullptr;
std::atomic<bool> anyOn{false};
// Kinds of test messages
enum : uint32_t { SIM_PLAIN = 1, SIM_ALERT = 2, SIM_L1 = 4, SIM_L2 = 8, SIM_ROCOF = 16, SIM_SIGNAL = 32, SIM_UPDATE = 64, SIM_CLEAR = 128, SIM_LAST = SIM_CLEAR };
constexpr const char* SIM_NAMES[] = {"test", "alert", "l1", "l2", "rocof", "signal", "update", "clear"};
std::atomic<uint32_t> testRequests{0};              // 8 bits (kinds) per account
std::atomic<uint32_t> wantedSince{0};               // stamp(), 0 = no

// millis() without the 0. Never in the future: the age of a fresh stamp must not underflow.
uint32_t stamp() { const uint32_t m = millis(); return m ? m : UINT32_MAX; }

// ---- main loop only
config::Ref cfg;
uint32_t cfgGen = 0;
notify::Outbox box[N];
PushStatus st;
bool lockHeld = false;
uint32_t workerStart = 0;
uint8_t tests[N] = {0};                             // kinds not yet sent

// ---- handed over to the worker task and back with `running`
struct Item {
    bool used = false;
    notify::Job job;
    uint8_t tests = 0;
    bool ok = false, retryable = true;
    bool over = false;                              // update not sent, the alarm has ended
    char error[48] = "";
} items[N];
config::Ref jobCfg;
std::atomic<bool> running{false};

int32_t secOfDay(uint32_t epoch) {
    time_t t = (time_t)epoch;
    struct tm v;
    return localtime_r(&t, &v) ? v.tm_hour * 3600 + v.tm_min * 60 + v.tm_sec : -1;
}

// ---- worker: may block ---------------------------------------------------------------
void tlsError(int e, char* out, size_t cap) {
    switch (e) {
        case TlsClient::NoMemory: strlcpy(out, "Not enough memory", cap); break;
        case TlsClient::Tcp: strlcpy(out, "Pushover not reachable", cap); break;
        case TlsClient::Timeout: case TlsClient::Closed: strlcpy(out, "Connection to Pushover lost", cap); break;
        default: snprintf(out, cap, "Secure connection failed (%d)", e);
    }
}

pushover::Stats stats() {
    pushover::Stats s;
    const MeasureStatus m = app::measure.get();
    s.valid = m.running && m.est.valid() && app::upMs() - m.estUpMs < 3000;
    s.hz = m.est.fDisplay;
    s.rocof = m.est.rocof;
    s.m15.ok = store::range(15 * 60, s.m15.lo, s.m15.hi);
    s.h1.ok = store::range(3600, s.h1.lo, s.h1.hi);
    s.h24.ok = store::range(86400, s.h24.lo, s.h24.hi);
    s.upS = app::upS();
    ofs::AlarmEvent e[4];
    uint32_t before = 0;
    while (const size_t n = store::events(before, e, 4)) {
        for (size_t i = 0; i < n; i++) if (s.upS - e[i].startUp < 86400) s.alarms++;
        before = e[n - 1].id;
        if (before <= 1) break;
    }
    return s;
}

// A made-up alarm that fits the configured limits.
notify::Job simulate(uint32_t kind) {
    notify::Job j;
    ofs::AlarmEvent& e = j.t.event;
    const Settings& c = *jobCfg;
    const uint32_t now = app::upS();
    e.type = ofs::AlarmType::Deviation; e.sev = ofs::Severity::Level1; e.active = true;
    e.startUp = now; e.peakHz = ofs::NOMINAL_HZ - c.limL1 - 0.013f; e.peakRocof = -0.4f * c.limRocof;
    switch (kind) {
        case SIM_ALERT: e.sev = ofs::Severity::Alert; e.peakHz = ofs::NOMINAL_HZ - c.limAlert - 0.013f; break;
        case SIM_L2: j.t.kind = ofs::Transition::Escalated; e.sev = ofs::Severity::Level2; e.peakHz = ofs::NOMINAL_HZ - c.limL2 - 0.013f; break;
        case SIM_ROCOF: e.type = ofs::AlarmType::Rocof; e.peakHz = ofs::NOMINAL_HZ - 0.12f; e.peakRocof = -1.3f * c.limRocof; break;
        case SIM_SIGNAL: e.type = ofs::AlarmType::Signal; e.peakHz = e.peakRocof = 0; break;
        case SIM_UPDATE: j.kind = notify::Job::Kind::Update; e.startUp = now > 125 ? now - 125 : 0; break;
        case SIM_CLEAR: j.t.kind = ofs::Transition::Cleared; e.active = false; e.startUp = now > 192 ? now - 192 : 0; e.endUp = now; break;
        default: break;
    }
    return j;
}

bool transfer(Item& it, const pushover::Message& m, char* buf);

bool sendOne(Item& it, const PushAccount& a, const notify::Job& job, bool simulated, char* buf) {
    const uint32_t e0 = app::epoch0();
    char text[pushover::MAX_TEXT], sender[mcp::SENDER_LEN], title[mcp::SENDER_LEN + 6];
    pushover::Message m;
    mcp::TextCtx ctx;   // same texts as MeshCore, the name is the title
    const ofs::AlarmEvent& e = job.t.event;
    if (job.kind == notify::Job::Kind::Test) {
        ctx.secOfDay = secOfDay(e0 + app::upS());
        mcp::buildTestText(text, sizeof text, ctx);
        m.priority = a.prio;   // to hear what an alarm sounds like
    } else if (job.kind == notify::Job::Kind::Update) {
        pushover::buildUpdate(text, sizeof text, e, app::upS());
    } else {
        ctx.secOfDay = secOfDay(e0 + e.startUp);
        mcp::buildAlarmText(text, sizeof text, job.t, ctx);
        m.epoch = e0 + (job.t.kind == ofs::Transition::Cleared ? e.endUp : e.startUp);
        m.priority = pushover::priorityFor((pushover::Loud)a.prio, job.t);
    }
    if (simulated) strlcat(text, "\nSimulation, not a real alarm.", sizeof text);
    pushover::addStats(text, sizeof text, stats());
    mcp::senderName(sender, sizeof sender, jobCfg->devName);
    snprintf(title, sizeof title, "%s%s", simulated ? "TEST " : "", sender);
    m.token = jobCfg->pushToken; m.user = a.user; m.device = a.device; m.title = title; m.text = text;
    return transfer(it, m, buf);
}

void send(Item& it, const PushAccount& a, char* buf) {
    if (it.job.kind == notify::Job::Kind::Test) {
        for (uint32_t k = 1; k <= SIM_LAST; k <<= 1) {
            if (!(it.tests & k)) continue;
            if (!sendOne(it, a, k == SIM_PLAIN ? it.job : simulate(k), k != SIM_PLAIN, buf)) return;
        }
        return;
    }
    if (it.job.kind == notify::Job::Kind::Update) {   // with the newest peak values
        ofs::AlarmEvent e;
        const uint32_t id = it.job.t.event.id;
        if (!store::events(id + 1, &e, 1) || e.id != id || !e.active) { it.over = it.ok = true; return; }
        it.job.t.event = e;
    }
    sendOne(it, a, it.job, false, buf);
}

bool transfer(Item& it, const pushover::Message& m, char* buf) {
    it.ok = false;
    const size_t len = pushover::buildRequest(buf, pushover::MAX_REQUEST, m);
    if (!len) { it.retryable = false; strlcpy(it.error, "Message too long", sizeof it.error); return false; }

    static bool longRecords = false;   // Pushover sends 4.2 KB at most (its certificates), in case that changes
    TlsClient c;
    c.shortRecords(!longRecords);
    c.verifyWith(ofsCaBundle, app::epoch0() + app::upS());
    if (!c.connect(pushover::HOST, 443)) {
        if (c.lastError() == TlsClient::TooLarge) longRecords = true;
        tlsError(c.lastError(), it.error, sizeof it.error);
        return false;
    }
    if (c.write((const uint8_t*)buf, len) != len) { tlsError(TlsClient::Closed, it.error, sizeof it.error); return false; }
    size_t n = 0;
    buf[0] = 0;
    for (const uint32_t t0 = millis(); millis() - t0 < 10000 && n + 1 < pushover::MAX_REQUEST;) {
        const int r = c.available() > 0 ? c.read((uint8_t*)buf + n, pushover::MAX_REQUEST - 1 - n) : 0;
        if (r > 0) {
            n += r;
            buf[n] = 0;
            const char* body = strstr(buf, "\r\n\r\n");
            if (body && strchr(body, '}')) break;
        } else if (!c.connected()) break;
        else vTaskDelay(pdMS_TO_TICKS(20));
    }
    const pushover::Verdict v = pushover::judge(buf, it.error, sizeof it.error);
    it.ok = v == pushover::Verdict::Sent;
    // Pushover answers with a receipt only if it treats the message as an emergency.
    if (it.ok) LOGI("push", "Accepted, priority %d%s", m.priority, m.priority < 2 ? "" : strstr(buf, "\"receipt\"") ? ", emergency confirmed" : ", NO emergency receipt");
    it.retryable = v == pushover::Verdict::Retry;
    return it.ok;
}

void worker(void*) {
    {   // everything must be released before the task deletes itself
        std::unique_ptr<char[]> buf(new (std::nothrow) char[pushover::MAX_REQUEST]);
        for (int i = 0; i < N; i++) {
            if (!items[i].used) continue;
            if (buf) send(items[i], jobCfg->push[i], buf.get());
            else strlcpy(items[i].error, "Not enough memory", sizeof items[i].error);
        }
        static bool logged = false;
        if (!logged) { logged = true; LOGI("push", "Free stack %u, free heap %u", (unsigned)uxTaskGetStackHighWaterMark(nullptr), (unsigned)ESP.getFreeHeap()); }
    }
    running = false;
    vTaskDelete(nullptr);
}

// ---- main loop -----------------------------------------------------------------------
void loadConfig() {
    const uint32_t g = config::generation();
    if (g == cfgGen) return;
    config::Ref fresh = config::current();
    bool any = false;
    for (int i = 0; i < N; i++) {
        const PushAccount& a = fresh->push[i];
        const bool other = cfg && (strcmp(a.user, cfg->push[i].user) || strcmp(fresh->pushToken, cfg->pushToken));
        // Not while a message is on its way: its result still has to be booked.
        if (!a.on || other) { if (!box[i].inFlight()) { box[i].reset(); tests[i] = 0; } }
        if (other) st.acc[i] = PushStatus::Account();
        box[i].configure({a.minSev, a.gapS, a.clear, a.updates});
        st.acc[i].on = a.on;
        any |= a.on;
    }
    anyOn = any;
    cfg = fresh;
    cfgGen = g;
}

void publish() {
    for (int i = 0; i < N; i++) st.acc[i].queued = box[i].queued();
    app::push.set(st);
}

const char* label(int i) {
    static char b[40];
    if (cfg->push[i].name[0]) snprintf(b, sizeof b, "account %d (%s)", i + 1, cfg->push[i].name);
    else snprintf(b, sizeof b, "account %d", i + 1);
    return b;
}

void book(int i) {
    Item& it = items[i];
    PushStatus::Account& a = st.acc[i];
    const uint32_t now = app::upS();
    const auto r = box[i].complete(it.ok, it.retryable, now);
    if (it.over) box[i].ended(it.job.t.event.id);
    else if (it.ok) {
        a.sent++;
        a.lastOkUp = now ? now : 1;
        a.lastError[0] = 0;
        LOGI("push", "%s sent, %s", it.job.kind == notify::Job::Kind::Test ? "Test" : it.job.kind == notify::Job::Kind::Update ? "Update" : "Alarm", label(i));
    } else {
        a.failed++;
        strlcpy(a.lastError, it.error, sizeof a.lastError);
        LOGW("push", "%s: %s%s", label(i), it.error, r == notify::Outbox::Result::Retry ? "" : ", message dropped");
    }
    it = Item();
}

bool take(uint32_t now) {
    bool any = false;
    for (int i = 0; i < N; i++) {
        any |= items[i].used = box[i].next(now, items[i].job);
        if (items[i].used && items[i].job.kind == notify::Job::Kind::Test) { items[i].tests = tests[i]; tests[i] = 0; }
    }
    return any;
}

void finish() {
    for (int i = 0; i < N; i++) if (items[i].used) book(i);
    jobCfg = config::Ref();
    if (lockHeld) { app::heavyUnlock(); lockHeld = false; }
    wantedSince = 0;
    workerStart = 0;
    st.sending = false;
    publish();
}

void giveUp(const char* why) {
    if (take(app::upS()))
        for (Item& it : items) strlcpy(it.error, why, sizeof it.error);
    finish();
}

}  // namespace

void begin() {
    queue = xQueueCreate(8, sizeof(ofs::AlarmTransition));
    if (!queue) LOGE("push", "No queue");
    loadConfig();
    publish();
}

void service() {
    if (!queue) return;
    if (workerStart && !running) finish();
    if (!workerStart) loadConfig();
    const uint32_t now = app::upS();
    bool news = false;
    ofs::AlarmTransition t;
    while (xQueueReceive(queue, &t, 0) == pdTRUE) {
        news = true;
        for (int i = 0; i < N; i++) if (cfg->push[i].on) box[i].onTransition(t, now);
    }
    if (const uint32_t bits = testRequests.exchange(0)) {
        news = true;
        for (int i = 0; i < N; i++) if (const uint8_t kinds = bits >> (8 * i)) { tests[i] |= kinds; box[i].queueTest(now); }
    }
    static uint32_t published = 0;
    if (news || published != cfgGen) { published = cfgGen; publish(); }
    if (workerStart) {
        if (millis() - workerStart > STUCK_MS) app::requestReboot("Task stuck");
        return;
    }

    bool due = false;
    for (const auto& b : box) due |= b.waitS(now) == 0;
    // Without WiFi or time the messages simply wait: no attempt, no failure.
    if (!due || !app::net.get().staUp || !app::epoch0() || ota::active() || app::standby()) {
        if (lockHeld) { app::heavyUnlock(); lockHeld = false; }
        wantedSince = 0;
        return;
    }
    if (!wantedSince) wantedSince = stamp();
    if (!lockHeld) lockHeld = app::heavyLock(0);
    if (!lockHeld || ESP.getFreeHeap() < HEAP_NEEDED || ESP.getMaxAllocHeap() < TlsClient::BLOCK_NEEDED) {
        if (millis() - wantedSince > WAIT_MS) giveUp(lockHeld ? "Not enough memory" : "System busy");
        return;
    }
    if (!take(now)) { finish(); return; }
    jobCfg = cfg;
    st.sending = true;
    publish();
    running = true;
    workerStart = stamp();
    if (xTaskCreatePinnedToCore(worker, "push", STACK, nullptr, board::PRIO_MQTT, nullptr, 0) != pdPASS) {
        running = false;
        for (Item& it : items) strlcpy(it.error, "Not enough memory", sizeof it.error);
        finish();
    }
}

void alarm(const ofs::AlarmTransition& t) {
    if (!queue || !anyOn) return;
    if (xQueueSend(queue, &t, 0) != pdTRUE) {   // full: the newest state matters most
        ofs::AlarmTransition old;
        xQueueReceive(queue, &old, 0);
        xQueueSend(queue, &t, 0);
    }
}

uint32_t testKind(const char* name) {
    if (!strcmp(name, "all")) return 0xFF & ~SIM_PLAIN;
    for (int i = 0; i < 8; i++) if (!strcmp(name, SIM_NAMES[i])) return 1u << i;
    return 0;
}

bool sendTest(int i, uint32_t kinds) {
    if (!queue || !(kinds & 0xFF) || i < 0 || i >= N) return false;
    const config::Ref c = config::current();
    if (!c->pushToken[0] || !c->push[i].user[0]) return false;
    testRequests |= (kinds & 0xFF) << (8 * i);
    return true;
}

uint32_t radioWantedMs() {
    const uint32_t s = wantedSince;
    return s ? (millis() - s) | 1 : 0;
}

}  // namespace push_link
