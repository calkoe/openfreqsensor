#include "settings.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

ofs::Limits Settings::limits() const {
    ofs::Limits l;
    l.std = limStd; l.alert = limAlert; l.level1 = limL1; l.level2 = limL2;
    l.rocof = limRocof; l.hyst = limHyst; l.holdMs = limHoldMs; l.minAmp = minAmp;
    return l;
}

namespace settings {

#undef F  // Arduino: F("flash string")
#define F(key, type, member, lo, hi, opt, apply, secret) \
    {key, Type::type, (uint16_t)offsetof(Settings, member), (uint16_t)sizeof(Settings::member), lo, hi, opt, apply, secret}

static const char* const SEV = "none|alert|l1|l2";

#define PUSH(i, key, type, member, lo, hi, opt, secret) \
    {"push" #i "." key, Type::type, (uint16_t)offsetof(Settings, push[i - 1].member), (uint16_t)sizeof(PushAccount::member), lo, hi, opt, APPLY_LIVE, secret}
#define PUSH_ACCOUNT(i)                                          \
    PUSH(i, "on", Bool, on, 0, 1, nullptr, false),               \
    PUSH(i, "name", Str, name, 0, 24, nullptr, false),           \
    PUSH(i, "user", Str, user, 0, 30, nullptr, true),            \
    PUSH(i, "device", Str, device, 0, 64, nullptr, false),       \
    PUSH(i, "minSev", Enum, minSev, 1, 3, SEV, false),           \
    PUSH(i, "prio", Enum, prio, 0, 2, "normal|high|emergency", false), \
    PUSH(i, "clear", Bool, clear, 0, 1, nullptr, false),         \
    PUSH(i, "gapS", U16, gapS, 5, 43200, nullptr, false),         \
    PUSH(i, "updates", Bool, updates, 0, 1, nullptr, false)

static const Field FIELDS[] = {
    F("dev.name", Str, devName, 1, 32, nullptr, APPLY_WIFI | APPLY_AP, false),
    F("dev.tz", Str, tz, 1, 48, nullptr, APPLY_TIME, false),
    F("dev.ntp", Str, ntp, 1, 64, nullptr, APPLY_TIME, false),
    F("web.publicLive", Bool, publicLive, 0, 1, nullptr, APPLY_LIVE, false),
    F("wifi.ssid", Str, wifiSsid, 0, 32, nullptr, APPLY_WIFI, false),
    F("wifi.pass", Str, wifiPass, 0, 63, nullptr, APPLY_WIFI, true),
    F("ap.mode", Enum, apMode, 0, 1, "auto|manual", APPLY_LIVE, false),
    F("ap.delayS", U16, apDelayS, 30, 900, nullptr, APPLY_LIVE, false),
    F("ap.pass", Str, apPass, 8, 63, nullptr, APPLY_AP, true),
    F("mqtt.on", Bool, mqttOn, 0, 1, nullptr, APPLY_MQTT, false),
    F("mqtt.tls", Enum, mqttTls, 0, 2, "off|verify|insecure", APPLY_MQTT, false),
    F("mqtt.host", Str, mqttHost, 0, 64, nullptr, APPLY_MQTT, false),
    F("mqtt.port", U16, mqttPort, 1, 65535, nullptr, APPLY_MQTT, false),
    F("mqtt.user", Str, mqttUser, 0, 64, nullptr, APPLY_MQTT, false),
    F("mqtt.pass", Str, mqttPass, 0, 64, nullptr, APPLY_MQTT, true),
    F("mqtt.topic", Str, mqttTopic, 0, 96, nullptr, APPLY_MQTT, false),
    F("mqtt.sensorId", Str, sensorId, 0, 64, nullptr, APPLY_LIVE, false),
    F("mqtt.intervalMs", U32, mqttIntervalMs, 100, 60000, nullptr, APPLY_LIVE, false),
    F("lim.std", Float, limStd, 0.01f, 1, nullptr, APPLY_LIVE, false),
    F("lim.alert", Float, limAlert, 0.02f, 2, nullptr, APPLY_LIVE, false),
    F("lim.l1", Float, limL1, 0.05f, 3, nullptr, APPLY_LIVE, false),
    F("lim.l2", Float, limL2, 0.1f, 4.5f, nullptr, APPLY_LIVE, false),
    F("lim.rocof", Float, limRocof, 0.05f, 5, nullptr, APPLY_LIVE, false),
    F("lim.hyst", Float, limHyst, 0, 0.1f, nullptr, APPLY_LIVE, false),
    F("lim.holdMs", U16, limHoldMs, 0, 10000, nullptr, APPLY_LIVE, false),
    F("sig.minAmp", Float, minAmp, 5, 2000, nullptr, APPLY_LIVE, false),
    F("sig.adcPpm", Float, adcPpm, -500, 500, nullptr, APPLY_LIVE, false),
    F("meas.rateHz", Enum, measRate, 0, 4, "1|2|4|5|10", APPLY_LIVE, false),
    F("ack.afterMin", U16, ackAfterMin, 0, 1440, nullptr, APPLY_LIVE, false),
    F("buz.on", Bool, buzOn, 0, 1, nullptr, APPLY_LIVE, false),
    F("buz.maxS", U16, buzMaxS, 5, 600, nullptr, APPLY_LIVE, false),
    F("buz.minSev", Enum, buzMinSev, 1, 3, SEV, APPLY_LIVE, false),
    F("lcd.ascii", Bool, lcdAscii, 0, 1, nullptr, APPLY_LIVE, false),
    F("mesh.on", Bool, meshOn, 0, 1, nullptr, APPLY_RESTART, false),
    F("mesh.addr", Str, meshAddr, 0, 17, nullptr, APPLY_MESH, false),
    F("mesh.addrType", Enum, meshAddrType, 0, 1, "public|random", APPLY_MESH, false),
    F("mesh.pin", U32, meshPin, 0, 999999, nullptr, APPLY_MESH, true),
    F("mesh.target", Enum, meshTarget, 0, 1, "channel|contact", APPLY_LIVE, false),
    F("mesh.channel", U8, meshChannel, 0, 39, nullptr, APPLY_LIVE, false),
    F("mesh.contact", Str, meshContact, 0, 64, nullptr, APPLY_LIVE, false),
    F("mesh.minSev", Enum, meshMinSev, 1, 3, SEV, APPLY_LIVE, false),
    F("mesh.gapS", U16, meshGapS, 5, 3600, nullptr, APPLY_LIVE, false),
    F("mesh.clear", Bool, meshClear, 0, 1, nullptr, APPLY_LIVE, false),
    F("mesh.node", Str, meshNode, 0, 32, nullptr, APPLY_MESH, false),
    F("mesh.chName", Str, meshChName, 0, 31, nullptr, APPLY_LIVE, false),
    F("mesh.query", Bool, meshQuery, 0, 1, nullptr, APPLY_MESH, false),
    F("push.token", Str, pushToken, 0, 30, nullptr, APPLY_LIVE, true),
    PUSH_ACCOUNT(1), PUSH_ACCOUNT(2), PUSH_ACCOUNT(3),
};
#undef PUSH_ACCOUNT
#undef PUSH
#undef F

const Field* fields(size_t& count) {
    count = sizeof(FIELDS) / sizeof(FIELDS[0]);
    return FIELDS;
}

template <typename T> static T load(const Settings& s, const Field& f) {
    T v; memcpy(&v, reinterpret_cast<const char*>(&s) + f.offset, sizeof(T)); return v;
}
template <typename T> static bool store(Settings& s, const Field& f, T v) {
    char* p = reinterpret_cast<char*>(&s) + f.offset;
    if (!memcmp(p, &v, sizeof(T))) return false;
    memcpy(p, &v, sizeof(T));
    return true;
}
static const char* str(const Settings& s, const Field& f) {
    return reinterpret_cast<const char*>(&s) + f.offset;
}

static double number(const Settings& s, const Field& f) {
    switch (f.type) {
        case Type::Bool: return load<bool>(s, f);
        case Type::U8: case Type::Enum: return load<uint8_t>(s, f);
        case Type::U16: return load<uint16_t>(s, f);
        case Type::U32: return load<uint32_t>(s, f);
        case Type::Float: return load<float>(s, f);
        default: return 0;
    }
}

static std::string option(const char* opts, unsigned idx) {
    const char* p = opts;
    while (idx-- && p) { p = strchr(p, '|'); if (p) p++; }
    if (!p) return "";
    const char* e = strchr(p, '|');
    return e ? std::string(p, e - p) : std::string(p);
}
static int optionIndex(const char* opts, const char* v) {
    for (unsigned i = 0;; i++) {
        std::string o = option(opts, i);
        if (o.empty()) return -1;
        if (o == v) return (int)i;
    }
}

void toJson(const Settings& s, JsonObject out) {
    for (const Field& f : FIELDS) {
        if (f.secret) {
            bool set = f.type == Type::Str ? str(s, f)[0] != 0 : true;
            out[std::string(f.key) + "Set"] = set;
            continue;
        }
        switch (f.type) {
            case Type::Str: out[f.key] = std::string(str(s, f)); break;
            case Type::Bool: out[f.key] = load<bool>(s, f); break;
            case Type::Enum: out[f.key] = option(f.options, load<uint8_t>(s, f)); break;
            // Shortest decimal that still identifies the float (0.05, not 0.0500000007)
            case Type::Float: { char b[24]; snprintf(b, sizeof b, "%.6g", (double)load<float>(s, f)); out[f.key] = serialized(std::string(b)); break; }
            default: out[f.key] = (uint32_t)number(s, f);
        }
    }
}

static std::string num(float v) { char b[24]; snprintf(b, sizeof b, "%g", (double)v); return b; }

static Error checkField(const Settings& s, const Field& f) {
    if (f.type == Type::Str) {
        const char* p = str(s, f);
        size_t n = strnlen(p, f.size);
        if (n >= f.size || n < f.min || n > f.max)
            return {f.key, "Must be " + num(f.min) + " to " + num(f.max) + " characters long"};
        for (size_t i = 0; i < n; i++)
            if ((uint8_t)p[i] < 0x20 || p[i] == 0x7f) return {f.key, "Contains invalid control characters"};
        return {};
    }
    double v = number(s, f);
    if (!isfinite(v) || v < f.min || v > f.max) {
        if (f.type == Type::Enum) return {f.key, "Invalid choice"};
        return {f.key, "Must be between " + num(f.min) + " and " + num(f.max) + ""};
    }
    return {};
}

Error patch(Settings& s, JsonObjectConst in, uint8_t& applyMask, int& changed) {
    applyMask = 0; changed = 0;
    for (JsonPairConst kv : in) {
        const Field* f = nullptr;
        for (const Field& c : FIELDS) if (kv.key() == c.key) { f = &c; break; }
        if (!f) return {kv.key().c_str(), "Unknown setting"};
        JsonVariantConst v = kv.value();
        const Error wrong{f->key, "Wrong data type"};
        bool diff = false;
        if (f->type == Type::Str) {
            const char* p;
            if (v.isNull() && f->secret) p = "";
            else if (v.is<const char*>()) p = v.as<const char*>();
            else return wrong;
            size_t n = strlen(p);
            if (n >= f->size) return {f->key, "At most " + num(f->max) + " characters"};
            char* dst = reinterpret_cast<char*>(&s) + f->offset;
            diff = strcmp(dst, p) != 0;
            if (diff) { memset(dst, 0, f->size); memcpy(dst, p, n); }
        } else if (f->type == Type::Bool) {
            if (!v.is<bool>()) return wrong;
            diff = store<bool>(s, *f, v.as<bool>());
        } else if (f->type == Type::Enum) {
            if (!v.is<const char*>()) return wrong;
            int i = optionIndex(f->options, v.as<const char*>());
            if (i < 0) return {f->key, "Invalid choice"};
            diff = store<uint8_t>(s, *f, (uint8_t)i);
        } else if (f->type == Type::Float) {
            if (!v.is<float>()) return wrong;
            // Compare at the precision used in toJson(): a value that merely went
            // through JSON must not count as a change (and wear the flash).
            char a[24], b[24];
            snprintf(a, sizeof a, "%.6g", (double)load<float>(s, *f));
            snprintf(b, sizeof b, "%.6g", (double)v.as<float>());
            if (strcmp(a, b)) diff = store<float>(s, *f, v.as<float>());
        } else {
            // Check the range before narrowing, otherwise 65537 would become 1.
            if (!v.is<int64_t>()) return wrong;
            int64_t n = v.as<int64_t>();
            if (n < (int64_t)f->min || n > (int64_t)f->max)
                return {f->key, "Must be between " + num(f->min) + " and " + num(f->max) + ""};
            if (f->type == Type::U8) diff = store<uint8_t>(s, *f, (uint8_t)n);
            else if (f->type == Type::U16) diff = store<uint16_t>(s, *f, (uint16_t)n);
            else diff = store<uint32_t>(s, *f, (uint32_t)n);
        }
        if (Error e = checkField(s, *f)) return e;
        if (diff) { applyMask |= f->apply; changed++; }
    }
    return {};
}

static bool isHex(const char* p, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (!strchr("0123456789abcdefABCDEF", p[i]) || !p[i]) return false;
    return true;
}

bool isPubKey(const char* s) {
    size_t n = strlen(s);
    return n >= 12 && n % 2 == 0 && isHex(s, n);
}

// Token, user and group keys of Pushover.
static bool isPushKey(const char* s) {
    return strlen(s) == 30 && strspn(s, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ") == 30;
}

Error validate(const Settings& s) {
    for (const Field& f : FIELDS) if (Error e = checkField(s, f)) return e;

    if (!(s.limStd < s.limAlert)) return {"lim.alert", "Must be greater than the normal range"};
    if (!(s.limAlert < s.limL1)) return {"lim.l1", "Must be greater than the alert limit"};
    if (!(s.limL1 < s.limL2)) return {"lim.l2", "Must be greater than level 1"};
    float gap = fminf(s.limAlert - s.limStd, fminf(s.limL1 - s.limAlert, s.limL2 - s.limL1));
    if (s.limHyst >= gap || s.limHyst >= s.limAlert)
        return {"lim.hyst", "Must be smaller than the distance between the limits"};

    size_t wp = strlen(s.wifiPass);
    if (wp && wp < 8) return {"wifi.pass", "WiFi password needs at least 8 characters"};

    if (s.mqttOn) {
        if (!s.mqttHost[0]) return {"mqtt.host", "Server missing"};
        if (!s.mqttTopic[0]) return {"mqtt.topic", "Topic missing"};
    }
    // Both need the RAM that the other one leaves free.
    if (s.mqttOn && s.mqttTls != (uint8_t)TlsMode::Off && s.meshOn)
        return {"mqtt.tls", "TLS and MeshCore cannot be used together (memory)"};
    if (strpbrk(s.mqttTopic, "+#") || s.mqttTopic[0] == '$')
        return {"mqtt.topic", "Must not contain +, # or a leading $"};
    if (s.mqttPass[0] && !s.mqttUser[0]) return {"mqtt.user", "User name for the password missing"};

    if (s.meshAddr[0]) {
        bool ok = strlen(s.meshAddr) == 17;
        for (int i = 0; ok && i < 6; i++)
            ok = isHex(s.meshAddr + i * 3, 2) && (i == 5 || s.meshAddr[i * 3 + 2] == ':');
        if (!ok) return {"mesh.addr", "Format: aa:bb:cc:dd:ee:ff"};
    }
    if (strlen(s.meshContact) > 31 && !isPubKey(s.meshContact))
        return {"mesh.contact", "Name (at most 31 characters) or public key as hex"};
    // A missing node is no error: searching for one needs MeshCore to be on.
    if (s.meshOn && s.meshTarget == (uint8_t)MeshTarget::Contact && !s.meshContact[0])
        return {"mesh.contact", "Contact missing"};

    constexpr const char* KEY_FORMAT = "Must have 30 letters and digits";
    if (s.pushToken[0] && !isPushKey(s.pushToken)) return {"push.token", KEY_FORMAT};
    for (int i = 0; i < Settings::PUSH_ACCOUNTS; i++) {
        const PushAccount& a = s.push[i];
        const std::string key = "push" + std::to_string(i + 1);
        if (a.user[0] && !isPushKey(a.user)) return {key + ".user", KEY_FORMAT};
        if (a.device[strspn(a.device, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_-,")])
            return {key + ".device", "Device names separated by commas, without blanks"};
        if (a.on && !a.user[0]) return {key + ".user", "User key missing"};
        if (a.on && !s.pushToken[0]) return {"push.token", "Application token missing"};
    }
    return {};
}

}  // namespace settings
