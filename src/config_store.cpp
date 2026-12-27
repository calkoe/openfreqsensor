#include "config_store.h"
#include <Preferences.h>
#include <atomic>
#include <esp_random.h>
#include <nvs_flash.h>
#include <memory>
#include <rom/crc.h>
#include "syslog.h"

bool importLegacyConfig(Settings& s);  // legacy_config.cpp

namespace config {

struct Header {
    uint32_t magic, seq, size, crc;
};
constexpr uint32_t MAGIC = 0x4F464331;  // "OFC1"
static const char* const KEYS[2] = {"cfgA", "cfgB"};

static Ref shared;
static uint32_t seq;
static int slot = 1;  // slot that holds `cur`; the other one is written next
static std::atomic<uint32_t> gen{1};
static SemaphoreHandle_t mtx;
struct Lock {
    Lock() { xSemaphoreTakeRecursive(mtx, portMAX_DELAY); }
    ~Lock() { xSemaphoreGiveRecursive(mtx); }
};

static uint32_t crcOf(const Header& h, const uint8_t* body) {
    uint32_t c = crc32_le(0, reinterpret_cast<const uint8_t*>(&h), offsetof(Header, crc));
    return crc32_le(c, body, h.size);
}

static bool load(Preferences& p, const char* key, Settings& s, uint32_t& outSeq) {
    size_t len = p.getBytesLength(key);
    if (len < sizeof(Header) || len > 4096) return false;
    std::unique_ptr<uint8_t[]> buf(new uint8_t[len]);
    if (p.getBytes(key, buf.get(), len) != len) return false;
    Header h; memcpy(&h, buf.get(), sizeof h);
    if (h.magic != MAGIC || h.size != len - sizeof h || h.crc != crcOf(h, buf.get() + sizeof h)) return false;
    // Older firmware: shorter blob, new fields keep their defaults.
    // Newer firmware (after a rollback): the unknown tail is ignored.
    s = Settings();
    memcpy(&s, buf.get() + sizeof h, min<size_t>(h.size, sizeof(Settings)));
    outSeq = h.seq;
    return !settings::validate(s);
}

static bool persist(const Settings& s) {
    const size_t len = sizeof(Header) + sizeof(Settings);
    std::unique_ptr<uint8_t[]> buf(new (std::nothrow) uint8_t[len]);
    if (!buf) return false;
    Header h{MAGIC, seq + 1, sizeof(Settings), 0};
    memcpy(buf.get() + sizeof h, &s, sizeof s);
    h.crc = crcOf(h, buf.get() + sizeof h);
    memcpy(buf.get(), &h, sizeof h);
    Preferences p;
    if (!p.begin("ofs", false)) return false;
    bool ok = p.putBytes(KEYS[1 - slot], buf.get(), len) == len;
    p.end();
    if (ok) { slot = 1 - slot; seq++; }
    return ok;
}

void begin(bool display) {
    mtx = xSemaphoreCreateRecursiveMutex();
    auto* node = new Ref::Node;
    shared = Ref(node);
    Settings& cur = node->s;   // no other task runs yet
    Preferences p;
    bool found = false, noImport = false;
    if (p.begin("ofs", false)) {  // read-write: creates the namespace on the first start
        noImport = p.getBool("noImport", false);
        std::unique_ptr<Settings> s(new Settings);
        for (int i = 0; i < 2; i++) {
            uint32_t q;
            if (load(p, KEYS[i], *s, q) && (!found || q > seq)) { cur = *s; seq = q; slot = i; found = true; }
        }
        p.end();
    }
    bool dirty = false;
    if (!found) {
        cur = Settings();
        uint8_t mac[6]; esp_efuse_mac_get_default(mac);
        snprintf(cur.devName, sizeof cur.devName, "FreqSensor-%02X%02X", mac[4], mac[5]);
        snprintf(cur.sensorId, sizeof cur.sensorId, "freqsensor/%02x%02x", mac[4], mac[5]);
        snprintf(cur.mqttTopic, sizeof cur.mqttTopic, "freqsensor/%02x%02x", mac[4], mac[5]);
        std::unique_ptr<Settings> legacy(new Settings(cur));
        if (!noImport && importLegacyConfig(*legacy)) {
            newApPassword(legacy->apPass, display);
            if (auto e = settings::validate(*legacy)) LOGW("cfg", "config.h rejected: %s", e.field.c_str());
            else { cur = *legacy; LOGI("cfg", "config.h imported"); }
        }
        LOGI("cfg", "New configuration created");
        dirty = true;
    }
    if (strlen(cur.apPass) < 8) { newApPassword(cur.apPass, display); dirty = true; }
    if (dirty && !persist(cur)) LOGE("cfg", "Saving failed");
}

Ref current() { Lock l; return shared; }

std::unique_ptr<Settings> edit() { return std::unique_ptr<Settings>(new (std::nothrow) Settings(*current())); }

bool save(const Settings& s) {
    Lock l;
    if (!memcmp(&s, &*shared, sizeof s)) return true;
    auto* node = new (std::nothrow) Ref::Node;
    if (node) memcpy(&node->s, &s, sizeof s);
    Ref next(node);
    if (!node || !persist(s)) { LOGE("cfg", "Saving failed"); return false; }
    shared = next;
    gen++;
    LOGI("cfg", "Configuration saved (#%u)", (unsigned)seq);
    return true;
}

bool factoryReset() {
    Lock l;
    LOGW("cfg", "Factory reset");
    // Everything: settings, WiFi driver data and Bluetooth bonds.
    nvs_flash_deinit();
    if (nvs_flash_erase() != ESP_OK || nvs_flash_init() != ESP_OK) { LOGE("cfg", "Factory reset failed"); return false; }
    // Do not import the compiled-in config.h again: a reset device must be clean.
    Preferences p;
    if (p.begin("ofs", false)) { p.putBool("noImport", true); p.end(); }
    return true;
}

uint32_t generation() { return gen; }

void newApPassword(char* out, bool display) {
    static_assert(RANDOM_PW_LEN == 8, "default password");
    if (!display) { memcpy(out, "12345678", RANDOM_PW_LEN + 1); return; }
    // Capitals and digits without look-alikes (0/O, 1/I): easy to read on the LCD.
    // 32 characters, so the mask causes no bias.
    static const char A[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    static_assert(sizeof A - 1 == 32, "alphabet");
    for (size_t i = 0; i < RANDOM_PW_LEN; i++) out[i] = A[esp_random() & 31];
    out[RANDOM_PW_LEN] = 0;
}

}  // namespace config
