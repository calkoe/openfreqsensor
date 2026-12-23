#include "syslog.h"
#include <esp_random.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/semphr.h>
#include <stdarg.h>

namespace syslog {

// Entries are stored back to back: header, tag, message (no terminators).
struct __attribute__((packed)) Head {
    uint32_t n;
    uint32_t up;
    uint16_t boot;
    uint8_t level;
    uint8_t tagLen;
    uint8_t msgLen;
};

constexpr uint32_t MAGIC = 0x4F465332;  // "OFS2"
constexpr size_t CAP = 6144;

struct Store {
    uint32_t magic;
    uint32_t head;    // offset of the oldest entry
    uint32_t used;
    uint32_t nextN;
    uint32_t boot;
    uint32_t check;   // guards the fields above
    uint8_t data[CAP];
};
static RTC_NOINIT_ATTR Store st;
static SemaphoreHandle_t mtx;
static esp_reset_reason_t reason;

static uint32_t checksum() { return ~(st.magic ^ (st.head * 31) ^ (st.used * 131) ^ (st.nextN * 1031) ^ (st.boot * 8209)); }

static void put(size_t off, const void* src, size_t n) {
    auto p = static_cast<const uint8_t*>(src);
    for (size_t i = 0; i < n; i++) st.data[(off + i) % CAP] = p[i];
}
static void get(size_t off, void* dst, size_t n) {
    auto p = static_cast<uint8_t*>(dst);
    for (size_t i = 0; i < n; i++) p[i] = st.data[(off + i) % CAP];
}
static size_t sizeOf(const Head& h) { return sizeof(Head) + h.tagLen + h.msgLen; }

// Walks all entries; a crash in the middle of a write must not poison the log.
static bool consistent() {
    if (st.magic != MAGIC || st.check != checksum() || st.head >= CAP || st.used > CAP) return false;
    size_t pos = 0; uint32_t prev = 0;
    while (pos < st.used) {
        Head h;
        if (st.used - pos < sizeof h) return false;
        get(st.head + pos, &h, sizeof h);
        if (h.tagLen >= sizeof(Line::tag) || h.msgLen >= sizeof(Line::msg) || h.level > 3) return false;
        if ((pos && h.n != prev + 1) || h.n >= st.nextN) return false;
        prev = h.n;
        pos += sizeOf(h);
    }
    return pos == st.used;
}

static uint16_t id = 1;

void begin() {
    do { id = (uint16_t)(esp_random() & 0xFFFF); } while (!id);
    mtx = xSemaphoreCreateMutex();
    reason = esp_reset_reason();
    if (reason == ESP_RST_POWERON || !consistent()) {
        st.magic = MAGIC; st.head = 0; st.used = 0; st.nextN = 1; st.boot = 0;
    }
    st.boot++;
    st.check = checksum();
    // After a very short power cut the ROM may fail to read the flash and starts again with
    // its own watchdog. The log memory is new then, so it was a power-on, not a crash.
    if (reason == ESP_RST_WDT && st.boot == 1) reason = ESP_RST_POWERON;
    write(lastResetWasCrash() ? Level::Error : Level::Info, "sys", "Start #%u, Grund: %s", (unsigned)st.boot, resetReason());
}

void write(Level level, const char* tag, const char* fmt, ...) {
    char msg[sizeof(Line::msg)];
    va_list ap; va_start(ap, fmt);
    int len = vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    if (len < 0) return;
    Head h;
    h.msgLen = min<size_t>(len, sizeof msg - 1);
    h.tagLen = min<size_t>(strlen(tag), sizeof(Line::tag) - 1);
    h.level = (uint8_t)level;
    h.up = esp_timer_get_time() / 1000000;
    if (!mtx) return;
    xSemaphoreTake(mtx, portMAX_DELAY);
    h.boot = st.boot;
    h.n = st.nextN;
    while (CAP - st.used < sizeOf(h)) {
        Head old; get(st.head, &old, sizeof old);
        size_t s = sizeOf(old);
        st.head = (st.head + s) % CAP;
        st.used -= s;
    }
    size_t at = st.head + st.used;
    put(at, &h, sizeof h);
    put(at + sizeof h, tag, h.tagLen);
    put(at + sizeof h + h.tagLen, msg, h.msgLen);
    st.used += sizeOf(h);
    st.nextN++;
    st.check = checksum();
    xSemaphoreGive(mtx);
    // Serial is only a convenience: skip instead of waiting for a full FIFO.
    if (Serial.availableForWrite() > (int)h.msgLen + 24)
        Serial.printf("[%6u] %c %.7s: %s\n", (unsigned)h.up, "EWID"[h.level], tag, msg);
}

bool next(uint32_t n, Line& line) {
    bool found = false;
    xSemaphoreTake(mtx, portMAX_DELAY);
    for (size_t pos = 0; pos < st.used;) {
        Head h; get(st.head + pos, &h, sizeof h);
        if (h.n >= n) {
            line.n = h.n; line.up = h.up; line.boot = h.boot; line.level = (Level)h.level;
            get(st.head + pos + sizeof h, line.tag, h.tagLen); line.tag[h.tagLen] = 0;
            get(st.head + pos + sizeof h + h.tagLen, line.msg, h.msgLen); line.msg[h.msgLen] = 0;
            found = true;
            break;
        }
        pos += sizeOf(h);
    }
    xSemaphoreGive(mtx);
    return found;
}

uint16_t bootCount() { return st.boot; }
uint16_t bootId() { return id; }
uint32_t nextN() { return st.nextN; }

const char* resetReason() {
    switch (reason) {
        case ESP_RST_POWERON: return "Einschalten";
        case ESP_RST_EXT: return "Reset-Taste";
        case ESP_RST_SW: return "Neustart";
        case ESP_RST_PANIC: return "Absturz";
        case ESP_RST_INT_WDT: return "Interrupt-Watchdog";
        case ESP_RST_TASK_WDT: return "Task-Watchdog";
        case ESP_RST_WDT: return "Watchdog";
        case ESP_RST_BROWNOUT: return "Unterspannung";
        case ESP_RST_DEEPSLEEP: return "Deep Sleep";
        default: return "unbekannt";
    }
}
bool lastResetWasCrash() {
    return reason == ESP_RST_PANIC || reason == ESP_RST_INT_WDT || reason == ESP_RST_TASK_WDT ||
           reason == ESP_RST_WDT || reason == ESP_RST_BROWNOUT;
}
const char* levelName(Level l) {
    static const char* const N[] = {"error", "warn", "info", "debug"};
    return N[(uint8_t)l & 3];
}

}  // namespace syslog
