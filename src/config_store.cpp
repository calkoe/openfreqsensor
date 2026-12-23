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

static Settings cur;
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
    std::unique_ptr<uint8_t[]> buf(new uint8_t[len]);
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

void begin() {
    mtx = xSemaphoreCreateRecursiveMutex();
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
            randomPassword(legacy->apPass, 12);
            if (auto e = settings::validate(*legacy)) LOGW("cfg", "config.h verworfen: %s", e.field.c_str());
            else { cur = *legacy; LOGI("cfg", "config.h uebernommen"); }
        }
        LOGI("cfg", "Neue Konfiguration angelegt");
        dirty = true;
    }
    if (strlen(cur.apPass) < 10) { randomPassword(cur.apPass, 12); dirty = true; }
    if (dirty && !persist(cur)) LOGE("cfg", "Speichern fehlgeschlagen");
}

void get(Settings& out) { Lock l; out = cur; }

bool save(const Settings& s) {
    Lock l;
    if (!memcmp(&s, &cur, sizeof s)) return true;
    if (!persist(s)) { LOGE("cfg", "Speichern fehlgeschlagen"); return false; }
    cur = s;
    gen++;
    LOGI("cfg", "Konfiguration gespeichert (#%u)", (unsigned)seq);
    return true;
}

bool factoryReset() {
    Lock l;
    LOGW("cfg", "Werksreset");
    // Everything: settings, WiFi driver data and Bluetooth bonds.
    nvs_flash_deinit();
    if (nvs_flash_erase() != ESP_OK || nvs_flash_init() != ESP_OK) { LOGE("cfg", "Werksreset fehlgeschlagen"); return false; }
    // Do not import the compiled-in config.h again: a reset device must be clean.
    Preferences p;
    if (p.begin("ofs", false)) { p.putBool("noImport", true); p.end(); }
    return true;
}

uint32_t generation() { return gen; }

void randomPassword(char* out, size_t len) {
    static const char A[] = "abcdefghjkmnpqrstuvwxyzABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    constexpr uint32_t N = sizeof A - 1, LIMIT = 256 - 256 % N;
    for (size_t i = 0; i < len;) {
        uint32_t r = esp_random() & 0xff;  // rejection sampling: no modulo bias
        if (r < LIMIT) out[i++] = A[r % N];
    }
    out[len] = 0;
}

}  // namespace config
