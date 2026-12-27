#include "pushover.h"
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace pushover {

int priorityFor(Loud l, const ofs::AlarmTransition& t) {
    if (t.kind == ofs::Transition::Cleared || t.event.sev < ofs::Severity::Level1) return 0;
    return (int)l;
}

namespace {
void add(char* text, size_t cap, const char* fmt, ...) __attribute__((format(printf, 3, 4)));
void add(char* text, size_t cap, const char* fmt, ...) {
    const size_t n = strlen(text);
    if (n + 1 >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text + n, cap - n, fmt, ap);
    va_end(ap);
}
void duration(char* t, size_t cap, uint32_t s) {
    if (s < 60) add(t, cap, "%u s", (unsigned)s);
    else if (s < 3600) add(t, cap, "%u min %u s", (unsigned)(s / 60), (unsigned)(s % 60));
    else add(t, cap, "%u h %u min", (unsigned)(s / 3600), (unsigned)(s % 3600 / 60));
}
}  // namespace

void buildUpdate(char* out, size_t cap, const ofs::AlarmEvent& e, uint32_t nowUp) {
    if (!cap) return;
    out[0] = 0;
    add(out, cap, "STILL ACTIVE for ");
    duration(out, cap, nowUp > e.startUp ? nowUp - e.startUp : 0);
    if (e.sev == ofs::Severity::Alert) add(out, cap, ": grid warning");
    else add(out, cap, ": grid alarm level %d", e.sev == ofs::Severity::Level2 ? 2 : 1);
    if (e.peakHz > 0) add(out, cap, ", peak %.3f Hz (%+.3f)", (double)e.peakHz, (double)(e.peakHz - ofs::NOMINAL_HZ));
    if (fabsf(e.peakRocof) >= 0.005f) add(out, cap, ", RoCoF up to %+.2f Hz/s", (double)e.peakRocof);
}

void addStats(char* t, size_t cap, const Stats& s) {
    if (s.valid) add(t, cap, "\n\nNow: %.3f Hz (%+.3f), RoCoF %+.3f Hz/s", (double)s.hz, (double)(s.hz - ofs::NOMINAL_HZ), (double)s.rocof);
    else add(t, cap, "\n\nNow: no mains signal");
    auto range = [&](const char* name, const Stats::Range& r) {
        if (r.ok) add(t, cap, "\n%s: %.3f to %.3f Hz", name, (double)r.lo, (double)r.hi);
    };
    range("15 min", s.m15); range("1 h", s.h1); range("24 h", s.h24);
    add(t, cap, "\nAlarms in 24 h: %u", s.alarms);
    if (s.upS < 86400) { add(t, cap, " (running for "); duration(t, cap, s.upS); add(t, cap, ")"); }
}

namespace {
struct Out {
    char* p; size_t cap; size_t n = 0; bool full = false;
    void ch(char c) { if (n + 1 < cap) p[n++] = c; else full = true; }
    void raw(const char* s) { for (; *s; s++) ch(*s); }
    void field(const char* key, const char* v) {   // form encoding
        static const char HEX_DIGITS[] = "0123456789ABCDEF";
        if (n) ch('&');
        raw(key); ch('=');
        for (; *v; v++) {
            const uint8_t c = (uint8_t)*v;
            if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-' || c == '_' || c == '.') ch((char)c);
            else { ch('%'); ch(HEX_DIGITS[c >> 4]); ch(HEX_DIGITS[c & 15]); }
        }
    }
};
}  // namespace

size_t buildRequest(char* out, size_t cap, const Message& m) {
    // The header needs the length of the body: leave room for it, then close the gap.
    constexpr size_t HEAD = 192;
    if (cap <= HEAD) return 0;
    char num[12];
    Out b{out + HEAD, cap - HEAD};
    b.field("token", m.token);
    b.field("user", m.user);
    if (m.device[0]) b.field("device", m.device);
    if (m.title[0]) b.field("title", m.title);
    b.field("message", m.text);
    snprintf(num, sizeof num, "%d", m.priority);
    b.field("priority", num);
    if (m.priority == 2) { b.field("retry", "60"); b.field("expire", "1800"); }   // required for emergencies
    if (m.epoch) { snprintf(num, sizeof num, "%lu", (unsigned long)m.epoch); b.field("timestamp", num); }
    if (b.full) return 0;
    char head[HEAD];
    const int h = snprintf(head, sizeof head,
        "POST /1/messages.json HTTP/1.1\r\nHost: %s\r\nUser-Agent: OpenFreqSensor\r\nConnection: close\r\n"
        "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: %u\r\n\r\n", HOST, (unsigned)b.n);
    if (h <= 0 || h >= (int)sizeof head) return 0;
    memcpy(out, head, h);
    memmove(out + h, out + HEAD, b.n);
    out[h + b.n] = 0;
    return h + b.n;
}

Verdict judge(const char* a, char* err, size_t cap) {
    if (cap) err[0] = 0;
    int code = 0;
    if (!strncmp(a, "HTTP/1.", 7) && a[7] && a[8] == ' ') code = atoi(a + 9);
    if (code == 200) return Verdict::Sent;
    if (code == 0) { snprintf(err, cap, "No answer from Pushover"); return Verdict::Retry; }
    if (code == 429) { snprintf(err, cap, "Monthly message limit reached"); return Verdict::Rejected; }
    if (code < 400 || code >= 500 || code == 408) { snprintf(err, cap, "Pushover answers with HTTP %d", code); return Verdict::Retry; }
    // {"user":"invalid","errors":["user identifier is invalid, ..."],"status":0}
    if (const char* e = strstr(a, "\"errors\":[\"")) {
        e += 11;
        size_t n = 0;
        for (; e[n] && e[n] != '"' && n + 1 < cap; n++) err[n] = (uint8_t)e[n] < 0x20 || (uint8_t)e[n] > 0x7e || e[n] == '\\' ? ' ' : e[n];
        if (cap) err[n] = 0;
        if (n) return Verdict::Rejected;
    }
    snprintf(err, cap, "Pushover rejects the message (HTTP %d)", code);
    return Verdict::Rejected;
}

}  // namespace pushover
