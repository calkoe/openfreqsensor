// Device settings: plain struct, field table, JSON mapping and validation.
// No Arduino dependency (host-testable). Persistence lives in src/config_store.
#pragma once
#include <ArduinoJson.h>
#include <stddef.h>
#include <stdint.h>
#include <string>
#include "ofs_types.h"

enum class ApMode : uint8_t { Auto = 0, Manual = 1 };
enum class TlsMode : uint8_t { Off = 0, Verify = 1, Insecure = 2 };
enum class MeshTarget : uint8_t { Channel = 0, Contact = 1 };

// One Pushover recipient.
struct PushAccount {
    bool on = false;
    char name[25] = "";          // only shown in the web interface and the log
    char user[31] = "";          // user or group key
    char device[65] = "";        // comma separated, empty: all devices
    uint8_t minSev = 2;          // ofs::Severity
    uint8_t prio = 1;            // Pushover priority: 0 normal, 1 high, 2 emergency
    bool clear = true;           // also report "all clear"
    bool updates = true;         // messages while an alarm lasts
    uint16_t gapS = 300;
};

// What has to be re-initialised after a field changed (bit mask).
enum : uint8_t {
    APPLY_LIVE = 0,
    APPLY_WIFI = 1 << 0,
    APPLY_AP   = 1 << 1,
    APPLY_MQTT = 1 << 2,
    APPLY_MESH = 1 << 3,
    APPLY_TIME = 1 << 4,
    APPLY_RESTART = 1 << 7,
};

// PERSISTED AS A BINARY BLOB: only ever append fields at the end and give them
// a default. Never reorder, resize or remove. Older blobs are shorter; the
// missing tail keeps its defaults.
struct Settings {
    char devName[33] = "FreqSensor";
    char tz[49] = "CET-1CEST,M3.5.0,M10.5.0/3";
    char ntp[65] = "pool.ntp.org";
    bool publicLive = true;

    char wifiSsid[33] = "";
    char wifiPass[65] = "";
    uint8_t apMode = 0;          // ApMode
    uint16_t apDelayS = 120;
    char apPass[65] = "";        // generated on first boot

    bool mqttOn = false;
    uint8_t mqttTls = 1;         // TlsMode
    char mqttHost[65] = "";
    uint16_t mqttPort = 8883;
    char mqttUser[65] = "";
    char mqttPass[65] = "";
    char mqttTopic[97] = "";
    char sensorId[65] = "";
    uint32_t mqttIntervalMs = 250;

    float limStd = 0.050f;
    float limAlert = 0.200f;
    float limL1 = 0.800f;
    float limL2 = 2.500f;
    float limRocof = 0.500f;
    float limHyst = 0.020f;
    uint16_t limHoldMs = 1000;
    float minAmp = 70.0f;        // ADC counts (old FFT unit / 138)
    float adcPpm = 0.0f;         // sample clock calibration

    bool buzOn = true;
    uint16_t buzMaxS = 60;
    uint8_t buzMinSev = 1;       // ofs::Severity
    bool lcdAscii = false;

    bool meshOn = false;
    char meshAddr[18] = "";      // aa:bb:cc:dd:ee:ff, empty: search for meshNode
    uint8_t meshAddrType = 0;    // 0 public, 1 random
    uint32_t meshPin = 123456;
    uint8_t meshTarget = 0;      // MeshTarget
    uint8_t meshChannel = 0;
    char meshContact[65] = "";   // name or public key (hex, at least 12 digits)
    uint8_t meshMinSev = 2;      // ofs::Severity
    uint16_t meshGapS = 300;
    bool meshClear = true;       // also report "all clear"

    // Not exposed through the settings JSON
    uint8_t webSalt[16] = {0};
    uint8_t webHash[32] = {0};
    bool webPwSet = false;       // false: AP password is the web password
    uint8_t tokenHash[32] = {0};
    bool tokenSet = false;

    ofs::Limits limits() const;

    // New fields only at the end: older stored blobs are shorter and keep the default.
    uint16_t ackAfterMin = 0;    // acknowledge ended alarms after this time, 0 = never
    uint8_t measRate = 2;        // index, see measRateHz()
    bool meshQuery = false;      // stay connected and answer requests ("get frequency", ...)
    char meshNode[33] = "";      // Bluetooth name of the node, used without meshAddr
    char meshChName[33] = "";    // channel name, empty: meshChannel
    // Aligned like the struct: older blobs end with padding, which must not land in a new field.
    static constexpr int PUSH_ACCOUNTS = 3;
    alignas(4) char pushToken[31] = "";   // application token, for all accounts
    PushAccount push[PUSH_ACCOUNTS];

    int measRateHz() const { static const uint8_t hz[] = {1, 2, 4, 5, 10}; return hz[measRate < 5 ? measRate : 2]; }
};

namespace settings {

enum class Type : uint8_t { Bool, U8, U16, U32, Float, Str, Enum };

struct Field {
    const char* key;
    Type type;
    uint16_t offset;
    uint16_t size;          // Str: buffer size including terminator
    float min, max;         // numbers: range, Str: length range
    const char* options;    // Enum: "auto|manual", stored as uint8 index
    uint8_t apply;
    bool secret;
};

const Field* fields(size_t& count);

// Hex with at least 12 digits. Anything else in mesh.contact is a name.
bool isPubKey(const char* s);

struct Error {
    std::string field;      // empty: no error
    std::string msg;        // shown to the user
    explicit operator bool() const { return !field.empty(); }
};

// Secrets are never written; instead "<key>Set": bool.
void toJson(const Settings& s, JsonObject out);

// Applies a partial update to `s` (which should be a copy). Unknown keys and
// wrong types are errors. For secrets: missing = unchanged, null = delete.
// `applyMask` receives the APPLY_* bits, `changed` the number of real changes.
Error patch(Settings& s, JsonObjectConst in, uint8_t& applyMask, int& changed);

// Range and cross-field rules on the complete settings.
Error validate(const Settings& s);

}  // namespace settings
