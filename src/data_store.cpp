#include <esp_heap_caps.h>
#include "data_store.h"
#include "app_state.h"
#include <math.h>
#include <freertos/semphr.h>
#include "history.h"

namespace store {

static history::Tiers tiers;
static history::EventLog log_;
static history::LiveRing ring;
static SemaphoreHandle_t mtx = nullptr;
static volatile uint32_t droppedPushes = 0;

// Critical sections only copy a few hundred bytes to a few KB. A mutex (with
// priority inheritance) instead of a spinlock keeps the other core's
// interrupts and the Wi-Fi task unaffected.
struct Lock {
    bool ok;
    explicit Lock(uint32_t ms) { ok = mtx && xSemaphoreTake(mtx, pdMS_TO_TICKS(ms)) == pdTRUE; }
    ~Lock() { if (ok) xSemaphoreGive(mtx); }
};

bool begin(bool small) {
    if (!mtx) mtx = xSemaphoreCreateMutex();
    if (!mtx) return false;
    // The longest tier goes to spare instruction RAM, which nothing else can use.
    return tiers.begin([](size_t n) { return heap_caps_malloc(n, MALLOC_CAP_32BIT | MALLOC_CAP_EXEC); }, small ? 900 : 0);
}

static uint64_t lastPushMs = 0;   // time of the newest live sample

void push(const ofs::Estimate& est, uint64_t upMs) {
    bool valid = est.valid() && isfinite(est.fDisplay) && est.fDisplay > 20.0f && est.fDisplay < 80.0f;
    int16_t units = valid ? history::toUnits(est.fDisplay) : 0;
    int32_t mHz10 = valid ? (int32_t)lroundf((est.fDisplay - 50.0f) * 10000.0f) : INT32_MIN;
    Lock l(20);
    if (!l.ok) { droppedPushes++; return; }
    tiers.push(upMs, valid, units, valid ? est.rocof : 0.0f);
    ring.push(mHz10);
    lastPushMs = upMs;
}

size_t live(uint32_t sinceSeq, LiveSample* out, size_t max, uint32_t& lastSeq, uint64_t* lastMs) {
    Lock l(100);
    if (lastMs) *lastMs = lastPushMs;
    if (!l.ok) { lastSeq = sinceSeq; return 0; }
    history::LiveSample tmp[40];
    size_t n = 0;
    while (n < max) {
        size_t want = max - n < 40 ? max - n : 40;
        size_t got = ring.read(sinceSeq, tmp, want, lastSeq);
        for (size_t i = 0; i < got; i++) out[n + i] = LiveSample{tmp[i].seq, tmp[i].mHz10};
        n += got;
        if (got < want) break;
        sinceSeq = tmp[got - 1].seq;
    }
    return n;
}

bool range(uint32_t seconds, float& lo, float& hi) {
    // The finest tier that covers the whole time.
    int tier = 0;
    while (tier < TIERS - 1 && (uint32_t)history::SPECS[tier].stepS * tiers.capacity(tier) < seconds) tier++;
    uint32_t now = app::upS();
    int16_t mn, mx;
    Lock l(100);
    if (!l.ok || !tiers.range(tier, now > seconds ? now - seconds : 0, mn, mx)) return false;
    lo = 50.0f + mn * history::UNIT_HZ;
    hi = 50.0f + mx * history::UNIT_HZ;
    return true;
}

TierInfo tierInfo(int tier) {
    TierInfo r{0, 0, 0, 0, 0};
    if (tier < 0 || tier >= TIERS) return r;
    Lock l(100);
    if (!l.ok) return r;
    history::TierInfo i = tiers.info(tier);
    r.stepS = i.stepS; r.recSize = i.recSize; r.capacity = i.capacity; r.count = i.count; r.oldestUp = i.oldestUp;
    return r;
}

size_t readTier(int tier, uint32_t fromUp, uint8_t* out, size_t maxBytes, uint32_t& firstUp) {
    firstUp = 0;
    if (tier < 0 || tier >= TIERS) return 0;
    size_t maxRecs = maxBytes / history::SPECS[tier].recSize;
    Lock l(100);
    if (!l.ok) return 0;
    return tiers.read(tier, fromUp, out, maxRecs, firstUp);
}

void apply(const ofs::AlarmTransition& t) {
    Lock l(500);  // alarms must not be lost; readers only hold the lock briefly
    if (l.ok) log_.apply(t);
}

size_t events(uint32_t beforeId, ofs::AlarmEvent* out, size_t max) {
    Lock l(100);
    return l.ok ? log_.events(beforeId, out, max) : 0;
}

size_t eventCount() {
    Lock l(100);
    return l.ok ? log_.count() : 0;
}

bool latestUnacked(ofs::AlarmEvent& out) {
    Lock l(100);
    return l.ok && log_.latestUnacked(out);
}

void setRate(uint32_t hz) {
    Lock l(100);
    if (l.ok) tiers.setRate(hz);
}

size_t ackEnded(uint32_t afterS) {
    Lock l(50);
    return l.ok ? log_.ackEnded(app::upS(), afterS) : 0;
}

void ack(uint32_t id) {
    Lock l(500);
    if (l.ok) log_.ack(id);
}

uint32_t eventGeneration() {
    Lock l(100);
    return l.ok ? log_.generation() : 0;
}

}  // namespace store
