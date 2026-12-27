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
std::atomic<uint32_t> testRequests{0};              // one bit per account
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

// ---- handed over to the worker task and back with `running`
struct Item {
    bool used = false;
    notify::Job job;
    bool ok = false, retryable = true;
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

void send(Item& it, const PushAccount& a, char* buf) {
    const uint32_t e0 = app::epoch0();
    char text[mcp::MAX_MSG + 1];
    pushover::Message m;
    mcp::TextCtx ctx;   // same texts as MeshCore, the device name is the title
    if (it.job.kind == notify::Job::Kind::Test) {
        ctx.secOfDay = secOfDay(e0 + app::upS());
        mcp::buildTestText(text, sizeof text, ctx);
    } else {
        const ofs::AlarmEvent& e = it.job.t.event;
        ctx.secOfDay = secOfDay(e0 + e.startUp);
        mcp::buildAlarmText(text, sizeof text, it.job.t, ctx);
        m.epoch = e0 + (it.job.t.kind == ofs::Transition::Cleared ? e.endUp : e.startUp);
        m.priority = pushover::priorityFor((pushover::Loud)a.prio, it.job.t);
    }
    m.token = jobCfg->pushToken; m.user = a.user; m.device = a.device; m.title = jobCfg->devName; m.text = text;
    const size_t len = pushover::buildRequest(buf, pushover::MAX_REQUEST, m);
    if (!len) { it.retryable = false; strlcpy(it.error, "Message too long", sizeof it.error); return; }

    static bool longRecords = false;   // Pushover sends 4.2 KB at most (its certificates), in case that changes
    TlsClient c;
    c.shortRecords(!longRecords);
    c.verifyWith(ofsCaBundle, e0 + app::upS());
    if (!c.connect(pushover::HOST, 443)) {
        if (c.lastError() == TlsClient::TooLarge) longRecords = true;
        tlsError(c.lastError(), it.error, sizeof it.error);
        return;
    }
    if (c.write((const uint8_t*)buf, len) != len) { tlsError(TlsClient::Closed, it.error, sizeof it.error); return; }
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
    it.retryable = v == pushover::Verdict::Retry;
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
        if (!a.on || other) { if (!box[i].inFlight()) box[i].reset(); }
        if (other) st.acc[i] = PushStatus::Account();
        box[i].configure({a.minSev, a.gapS, a.clear});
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
    if (it.ok) {
        a.sent++;
        a.lastOkUp = now ? now : 1;
        a.lastError[0] = 0;
        LOGI("push", "%s sent, %s", it.job.kind == notify::Job::Kind::Test ? "Test" : "Alarm", label(i));
    } else {
        a.failed++;
        strlcpy(a.lastError, it.error, sizeof a.lastError);
        LOGW("push", "%s: %s%s", label(i), it.error, r == notify::Outbox::Result::Retry ? "" : ", message dropped");
    }
    it = Item();
}

bool take(uint32_t now) {
    bool any = false;
    for (int i = 0; i < N; i++) any |= items[i].used = box[i].next(now, items[i].job);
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
        for (int i = 0; i < N; i++) if (bits >> i & 1) box[i].queueTest(now);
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

bool sendTest(int i) {
    if (!queue || i < 0 || i >= N) return false;
    const config::Ref c = config::current();
    if (!c->pushToken[0] || !c->push[i].user[0]) return false;
    testRequests |= 1u << i;
    return true;
}

uint32_t radioWantedMs() {
    const uint32_t s = wantedSince;
    return s ? (millis() - s) | 1 : 0;
}

}  // namespace push_link
