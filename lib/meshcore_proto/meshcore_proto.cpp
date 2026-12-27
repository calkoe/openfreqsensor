#include "meshcore_proto.h"
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

namespace mcp {

static void put32(uint8_t* p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static uint32_t get32(const uint8_t* p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

static bool textOk(const char* t, size_t len) {
    if (!t || len == 0 || len > MAX_CHANNEL_TEXT) return false;
    for (size_t i = 0; i < len; i++) if (t[i] == 0) return false;
    return true;
}

size_t encDeviceQuery(uint8_t* out, size_t cap) {
    if (!out || cap < 2) return 0;
    out[0] = CMD_DEVICE_QUERY; out[1] = APP_PROTO_VER;
    return 2;
}
size_t encAppStart(uint8_t* out, size_t cap, const char* appName) {
    if (!out || !appName) return 0;
    size_t n = strnlen(appName, 40);
    if (cap < 8 + n) return 0;
    out[0] = CMD_APP_START;
    memset(out + 1, 0, 7);
    memcpy(out + 8, appName, n);
    return 8 + n;
}
size_t encGetTime(uint8_t* out, size_t cap) {
    if (!out || cap < 1) return 0;
    out[0] = CMD_GET_DEVICE_TIME;
    return 1;
}
size_t encGetContacts(uint8_t* out, size_t cap) {
    if (!out || cap < 1) return 0;
    out[0] = CMD_GET_CONTACTS;
    return 1;
}
size_t encSyncNext(uint8_t* out, size_t cap) {
    if (!out || cap < 1) return 0;
    out[0] = CMD_SYNC_NEXT_MESSAGE;
    return 1;
}
size_t encGetChannel(uint8_t* out, size_t cap, uint8_t idx) {
    if (!out || cap < 2) return 0;
    out[0] = CMD_GET_CHANNEL; out[1] = idx;
    return 2;
}
size_t encChannelText(uint8_t* out, size_t cap, uint8_t idx, uint32_t time, const char* text, size_t len) {
    if (!out || !textOk(text, len) || cap < 7 + len || 7 + len > MAX_FRAME) return 0;
    out[0] = CMD_SEND_CHANNEL_TXT_MSG; out[1] = 0; out[2] = idx;
    put32(out + 3, time);
    memcpy(out + 7, text, len);
    return 7 + len;
}
size_t encDirectText(uint8_t* out, size_t cap, uint8_t attempt, uint32_t time,
                     const uint8_t* pub6, const char* text, size_t len) {
    if (!out || !pub6 || !textOk(text, len) || cap < 13 + len || 13 + len > MAX_FRAME) return 0;
    out[0] = CMD_SEND_TXT_MSG; out[1] = 0; out[2] = attempt;
    put32(out + 3, time);
    memcpy(out + 7, pub6, PUBKEY_PREFIX);
    memcpy(out + 13, text, len);
    return 13 + len;
}

static void copyName(char* dst, size_t dstCap, const uint8_t* src, size_t maxLen) {
    size_t n = 0;
    while (n < maxLen && n + 1 < dstCap && src[n]) n++;
    memcpy(dst, src, n);
    dst[n] = 0;
}

// Rest of a received message, d points to the text type.
static void copyMsg(Parsed& o, const uint8_t* d, size_t len) {
    o.txtType = d[0];
    o.time = get32(d + 1);
    copyName(o.text, sizeof o.text, d + 5, len - 5);
}

static bool decodeImpl(const uint8_t* d, size_t len, Parsed& o) {
    if (!d || len == 0 || len > MAX_FRAME) return false;
    o.code = d[0];
    if (d[0] >= 0x80) { o.kind = Kind::Push; }
    switch (d[0]) {
        case RESP_OK: o.kind = Kind::Ok; return true;
        case RESP_ERR: o.kind = Kind::Err; o.err = len >= 2 ? d[1] : 0; return true;
        case RESP_DEVICE_INFO:
            if (len < 2) return false;
            o.kind = Kind::DeviceInfo; o.fwVer = d[1];   // the BLE PIN in bytes 4..7 is ignored on purpose
            return true;
        case RESP_SELF_INFO:
            // code, type, tx, maxtx, pubkey[32], lat, lon, 4 flags, freq, bw, sf, cr, name...
            if (len < 58) return false;
            o.kind = Kind::SelfInfo;
            copyName(o.nodeName, sizeof o.nodeName, d + 58, len - 58);
            return true;
        case RESP_CURR_TIME:
            if (len < 5) return false;
            o.kind = Kind::Time; o.time = get32(d + 1);
            return true;
        case RESP_CHANNEL_INFO:
            if (len < 50) return false;
            o.kind = Kind::ChannelInfo; o.chIdx = d[1];
            copyName(o.chName, sizeof o.chName, d + 2, 32);
            return true;
        case RESP_SENT:
            if (len < 10) return false;
            o.kind = Kind::Sent; o.flood = d[1]; o.ack = get32(d + 2); o.timeoutMs = get32(d + 6);
            return true;
        case RESP_CONTACTS_START: o.kind = Kind::ContactsStart; return true;
        case RESP_END_OF_CONTACTS: o.kind = Kind::ContactsEnd; return true;
        case RESP_CONTACT:
            // code, pubkey[32], type, flags, path length, path[64], name[32], ...
            if (len < 132) return false;
            o.kind = Kind::Contact;
            memcpy(o.from, d + 1, PUBKEY_PREFIX);
            o.advType = d[33];
            copyName(o.nodeName, sizeof o.nodeName, d + 100, 32);
            return true;
        case RESP_NO_MORE_MESSAGES: o.kind = Kind::NoMoreMessages; return true;
        case RESP_CONTACT_MSG: case RESP_CONTACT_MSG_V3: {
            // code, [snr, 2 reserved,] sender[6], path, type, time, text
            const size_t h = d[0] == RESP_CONTACT_MSG_V3 ? 4 : 1;
            if (len < h + 12) return false;
            o.kind = Kind::ContactMsg;
            memcpy(o.from, d + h, PUBKEY_PREFIX);
            copyMsg(o, d + h + 7, len - h - 7);
            return true;
        }
        case RESP_CHANNEL_MSG: case RESP_CHANNEL_MSG_V3: {
            // code, [snr, 2 reserved,] channel, path, type, time, text
            const size_t h = d[0] == RESP_CHANNEL_MSG_V3 ? 4 : 1;
            if (len < h + 7) return false;
            o.kind = Kind::ChannelMsg;
            o.chIdx = d[h];
            copyMsg(o, d + h + 2, len - h - 2);
            return true;
        }
        case PUSH_SEND_CONFIRMED:
            if (len < 9) return false;
            o.kind = Kind::SendConfirmed; o.ack = get32(d + 1); o.rttMs = get32(d + 5);
            return true;
        default: break;
    }
    if (o.kind != Kind::Push) o.kind = Kind::Other;
    return true;
}

bool decode(const uint8_t* d, size_t len, Parsed& o) {
    o = Parsed();
    if (decodeImpl(d, len, o)) return true;
    o = Parsed();
    return false;
}

// ---------------------------------------------------------------- text ----

size_t utf8Fit(const char* s, size_t len, size_t max) {
    if (len <= max) {
        // a complete string may still end in a truncated sequence
        size_t i = len;
        size_t back = 0;
        while (i > 0 && back < 3 && ((uint8_t)s[i - 1] & 0xC0) == 0x80) { i--; back++; }
        if (i > 0 && (uint8_t)s[i - 1] >= 0xC0) {
            uint8_t lead = (uint8_t)s[i - 1];
            size_t need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : 2;
            if (len - (i - 1) < need) return i - 1;
        }
        return len;
    }
    size_t n = max;
    // drop continuation bytes, then the lead byte they belong to
    while (n > 0 && ((uint8_t)s[n] & 0xC0) == 0x80) n--;
    return n;
}

size_t toAscii(char* out, size_t cap, const char* src) {
    if (!out || cap == 0) return 0;
    size_t o = 0;
    auto put = [&](const char* t) { while (*t && o + 1 < cap) out[o++] = *t++; };
    const uint8_t* p = (const uint8_t*)(src ? src : "");
    while (*p && o + 1 < cap) {
        uint8_t c = *p;
        if (c == 0xC3 && p[1]) {
            switch (p[1]) {
                case 0xA4: put("ae"); break; case 0xB6: put("oe"); break; case 0xBC: put("ue"); break;
                case 0x84: put("Ae"); break; case 0x96: put("Oe"); break; case 0x9C: put("Ue"); break;
                case 0x9F: put("ss"); break;
                default: put("?"); break;
            }
            p += 2;
        } else if (c >= 0x80) {
            put("?");
            p++;
            while ((*p & 0xC0) == 0x80) p++;
        } else {
            out[o++] = c < 0x20 || c == 0x7F ? ' ' : (char)c;
            p++;
        }
    }
    out[o] = 0;
    return o;
}

namespace {

struct Buf {
    char* p; size_t cap; size_t n = 0;
    Buf(char* b, size_t c) : p(b), cap(c) { if (cap) p[0] = 0; }
    void add(const char* fmt, ...) __attribute__((format(printf, 2, 3)));
};
void Buf::add(const char* fmt, ...) {
    if (n + 1 >= cap) return;
    va_list ap; va_start(ap, fmt);
    int r = vsnprintf(p + n, cap - n, fmt, ap);
    va_end(ap);
    if (r < 0) { p[n] = 0; return; }
    n = (size_t)r >= cap - n ? cap - 1 : n + (size_t)r;
}

void fmtDuration(char* out, size_t cap, uint32_t s) {
    if (s < 60) snprintf(out, cap, "%lu s", (unsigned long)s);
    else if (s < 3600) snprintf(out, cap, "%lu min %lu s", (unsigned long)(s / 60), (unsigned long)(s % 60));
    else snprintf(out, cap, "%lu h %lu min", (unsigned long)(s / 3600), (unsigned long)((s % 3600) / 60));
}

void fmtClock(char* out, size_t cap, int32_t sec) {
    sec = ((sec % 86400) + 86400) % 86400;
    snprintf(out, cap, "%02d:%02d:%02d", (int)(sec / 3600), (int)((sec / 60) % 60), (int)(sec % 60));
}

// Frequency "49.187 Hz (-0.813)"; garbage values become "? Hz".
void fmtFreq(Buf& b, float hz) {
    if (!isfinite(hz) || hz < 1.0f || hz > 150.0f) { b.add("? Hz"); return; }
    b.add("%.3f Hz (%+.3f)", (double)hz, (double)(hz - ofs::NOMINAL_HZ));
}

size_t finish(char* out, size_t cap, const char* core, const TextCtx& ctx) {
    if (!out || cap == 0) return 0;
    char name[SENDER_LEN] = "", full[SENDER_LEN];
    if (ctx.name[0]) { senderName(full, sizeof full, ctx.name); toAscii(name, sizeof name, full); }
    char core2[MAX_MSG + 1];
    toAscii(core2, sizeof core2, core);   // sanitise, also limits the length
    size_t coreLen = strlen(core2);
    if (coreLen > MAX_MSG) coreLen = MAX_MSG;
    size_t limit = cap - 1 < MAX_MSG ? cap - 1 : MAX_MSG;
    size_t nameLen = strlen(name);
    // " [name]" needs 3 + name bytes; shorten the name before the message
    size_t room = limit > coreLen + 3 ? limit - coreLen - 3 : 0;
    if (nameLen > room) nameLen = room;
    size_t o = 0;
    if (coreLen > limit) coreLen = limit;
    memcpy(out, core2, coreLen); o = coreLen;
    if (nameLen > 0) {
        out[o++] = ' '; out[o++] = '[';
        memcpy(out + o, name, nameLen); o += nameLen;
        out[o++] = ']';
    }
    o = utf8Fit(out, o, limit);
    out[o] = 0;
    return o;
}

}  // namespace

void senderName(char* out, size_t cap, const char* n) {
    if (!strncmp(n, "OpenFreqSensor", 14)) snprintf(out, cap, "%s", n);
    else if (!strncmp(n, "FreqSensor", 10)) snprintf(out, cap, "Open%s", n);
    else snprintf(out, cap, n[0] ? "OpenFreqSensor %s" : "OpenFreqSensor", n);
}

size_t buildAlarmText(char* out, size_t cap, const ofs::AlarmTransition& t, const TextCtx& ctx) {
    const ofs::AlarmEvent& e = t.event;
    char core[200];
    Buf b(core, sizeof core);
    char tmp[24];
    if (t.kind == ofs::Transition::Cleared) {
        uint32_t dur = e.endUp >= e.startUp ? e.endUp - e.startUp : 0;
        fmtDuration(tmp, sizeof tmp, dur);
        if (e.type == ofs::AlarmType::Signal) b.add("ALL CLEAR: mains signal back after %s", tmp);
        else {
            b.add("ALL CLEAR: grid back to normal after %s", tmp);
            if (e.peakHz > 0) { b.add(", peak "); fmtFreq(b, e.peakHz); }
        }
    } else if (e.type == ofs::AlarmType::Signal || e.peakHz <= 0) {
        b.add("MAINS FAILURE: no mains signal");
        if (t.kind == ofs::Transition::Escalated) b.add(" (escalated)");
        if (ctx.secOfDay >= 0) { fmtClock(tmp, sizeof tmp, ctx.secOfDay); b.add(", %s", tmp); }
    } else {
        if (e.sev == ofs::Severity::Alert) b.add("GRID WARNING");
        else b.add("GRID ALARM level %d", e.sev == ofs::Severity::Level2 ? 2 : 1);
        if (t.kind == ofs::Transition::Escalated) b.add(" (escalated)");
        b.add(": ");
        fmtFreq(b, e.peakHz);
        if (isfinite(e.peakRocof) && fabsf(e.peakRocof) >= 0.005f) b.add(", RoCoF %+.2f Hz/s", (double)e.peakRocof);
        if (ctx.secOfDay >= 0) { fmtClock(tmp, sizeof tmp, ctx.secOfDay); b.add(", %s", tmp); }
    }
    return finish(out, cap, core, ctx);
}

size_t buildTestText(char* out, size_t cap, const TextCtx& ctx) {
    char core[64];
    Buf b(core, sizeof core);
    b.add("TEST: test message from the grid frequency sensor");
    if (ctx.secOfDay >= 0) { char tmp[24]; fmtClock(tmp, sizeof tmp, ctx.secOfDay); b.add(", %s", tmp); }
    return finish(out, cap, core, ctx);
}

size_t buildFreqText(char* out, size_t cap, const FreqReport& r, const TextCtx& ctx) {
    char core[160];
    Buf b(core, sizeof core);
    if (r.valid) b.add("%.3f Hz", (double)r.hz); else b.add("No mains signal");
    b.add(". Min/Max");
    auto range = [&](const char* name, const FreqReport::Range& x) {
        if (x.ok) b.add(" %s %.3f/%.3f", name, (double)x.lo, (double)x.hi); else b.add(" %s -", name);
    };
    range("15min", r.m15); b.add(","); range("1h", r.h1); b.add(","); range("24h", r.h24);
    if (r.dataS < 86400) {
        if (r.dataS < 3600) b.add(" (since %lu min)", (unsigned long)(r.dataS / 60));
        else b.add(" (since %lu h)", (unsigned long)(r.dataS / 3600));
    }
    return finish(out, cap, core, ctx);
}

int nameMatch(const char* a, const char* b) {
    if (!strcmp(a, b)) return 2;
    while (*a == ' ') a++;
    while (*b == ' ') b++;
    size_t n = strlen(a), m = strlen(b);
    while (n && a[n - 1] == ' ') n--;
    while (m && b[m - 1] == ' ') m--;
    if (n != m) return 0;
    auto low = [](char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; };
    for (size_t i = 0; i < n; i++) if (low(a[i]) != low(b[i])) return 0;
    return 1;
}

namespace {
// Compares a command without case and with any number of blanks.
bool isCommand(const char* t, const char* want) {
    while (*t == ' ') t++;
    for (; *want; want++) {
        char c = *t >= 'A' && *t <= 'Z' ? (char)(*t + 32) : *t;
        if (c != *want) return false;
        t++;
        if (*want == ' ') while (*t == ' ') t++;
    }
    while (*t == ' ' || *t == '?' || *t == '!' || *t == '.' || *t == '\n' || *t == '\r') t++;
    return *t == 0;
}
}  // namespace

Query parseQuery(const char* t, bool channel) {
    if (!t) return Query::None;
    if (channel) {
        const char* p = strstr(t, ": ");
        if (!p) return Query::None;
        // the sender name may contain ": " itself
        for (const char* q; (q = strstr(p + 2, ": ")); ) p = q;
        t = p + 2;
    }
    static const struct { const char* text; Query q; } CMDS[] = {
        {"get frequency", Query::Frequency}, {"get rocof", Query::Rocof},
        {"get alarm", Query::Alarm}, {"get alarms", Query::Alarm},
        {"get limits", Query::Limits}, {"get limit", Query::Limits},
        {"get status", Query::Status}, {"get help", Query::Help},
    };
    for (const auto& c : CMDS) if (isCommand(t, c.text)) return c.q;
    return Query::None;
}

size_t buildRocofText(char* out, size_t cap, const RocofReport& r, const TextCtx& ctx) {
    char core[120];
    Buf b(core, sizeof core);
    if (r.valid) b.add("RoCoF %+.3f Hz/s at %.3f Hz", (double)r.rocof, (double)r.hz);
    else b.add("No mains signal");
    b.add(". Alarm from %.2f Hz/s", (double)r.limit);
    return finish(out, cap, core, ctx);
}

size_t buildAlarmReport(char* out, size_t cap, const AlarmReport& r, const TextCtx& ctx) {
    char core[160], tmp[24];
    Buf b(core, sizeof core);
    const ofs::AlarmEvent& e = r.event;
    if (!r.any) {
        fmtDuration(tmp, sizeof tmp, r.nowUp);
        b.add("No alarm since the start %s ago", tmp);
        return finish(out, cap, core, ctx);
    }
    b.add(e.active ? "Alarm active: " : "No active alarm. Last: ");
    if (e.type == ofs::AlarmType::Signal) b.add("mains failure");
    else {
        b.add(e.type == ofs::AlarmType::Rocof ? "RoCoF" : "deviation");
        if (e.sev == ofs::Severity::Alert) b.add(", warning");
        else b.add(", level %d", e.sev == ofs::Severity::Level2 ? 2 : 1);
        if (e.type == ofs::AlarmType::Rocof) b.add(", peak %+.2f Hz/s", (double)e.peakRocof);
        else { b.add(", peak "); fmtFreq(b, e.peakHz); }
    }
    const uint32_t end = e.active ? r.nowUp : e.endUp;
    fmtDuration(tmp, sizeof tmp, end >= e.startUp ? end - e.startUp : 0);
    if (e.active) b.add(", for %s", tmp);
    else {
        b.add(", lasted %s", tmp);
        fmtDuration(tmp, sizeof tmp, r.nowUp >= e.startUp ? r.nowUp - e.startUp : 0);
        b.add(", %s ago", tmp);
    }
    return finish(out, cap, core, ctx);
}

size_t buildLimitsText(char* out, size_t cap, const ofs::Limits& l, const TextCtx& ctx) {
    char core[120];
    Buf b(core, sizeof core);
    b.add("Limits: warning %.3f, level 1 %.3f, level 2 %.3f Hz, RoCoF %.2f Hz/s",
          (double)l.alert, (double)l.level1, (double)l.level2, (double)l.rocof);
    return finish(out, cap, core, ctx);
}

size_t buildStatusText(char* out, size_t cap, const StatusReport& r, const TextCtx& ctx) {
    char core[160], tmp[24];
    Buf b(core, sizeof core);
    fmtDuration(tmp, sizeof tmp, r.upS);
    b.add("%s, uptime %s, WiFi ", r.signal ? "Measurement OK" : "No mains signal", tmp);
    if (r.wifi) b.add("%d dBm", r.wifiRssi); else b.add("offline");
    b.add(", MQTT %s, %lu KB free, v%s", !r.mqttOn ? "off" : r.mqttUp ? "OK" : "offline",
          (unsigned long)(r.heapFree / 1024), r.version);
    return finish(out, cap, core, ctx);
}

size_t buildHelpText(char* out, size_t cap, const TextCtx& ctx) {
    return finish(out, cap, "Commands: get + frequency, rocof, alarm, limits, status, help", ctx);
}

}  // namespace mcp
