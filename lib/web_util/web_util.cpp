#include "web_util.h"
#include <stdio.h>
#include <string.h>
#include <math.h>

namespace webutil {

static const char HEXD[] = "0123456789abcdef";

size_t jsonEscape(const char* in, char* out, size_t cap) {
    if (!cap) return SIZE_MAX;
    size_t o = 0;
    bool over = false;
    auto put = [&](const char* s, size_t n) {
        if (over) return;
        if (o + n + 1 > cap) { over = true; return; }
        memcpy(out + o, s, n); o += n;
    };
    const uint8_t* p = (const uint8_t*)(in ? in : "");
    while (*p) {
        uint8_t c = *p;
        if (c < 0x80) {
            p++;
            if (c == '"') put("\\\"", 2);
            else if (c == '\\') put("\\\\", 2);
            else if (c == '\n') put("\\n", 2);
            else if (c == '\r') put("\\r", 2);
            else if (c == '\t') put("\\t", 2);
            else if (c < 0x20 || c == 0x7f) {
                char b[6] = {'\\', 'u', '0', '0', HEXD[c >> 4], HEXD[c & 15]};
                put(b, 6);
            } else { char ch = (char)c; put(&ch, 1); }
            continue;
        }
        // multi-byte: validate strictly (no overlongs, surrogates, > U+10FFFF)
        int len = 0; uint32_t cp = 0;
        if (c >= 0xC2 && c <= 0xDF) { len = 2; cp = c & 0x1F; }
        else if (c >= 0xE0 && c <= 0xEF) { len = 3; cp = c & 0x0F; }
        else if (c >= 0xF0 && c <= 0xF4) { len = 4; cp = c & 0x07; }
        bool ok = len > 0;
        for (int k = 1; ok && k < len; k++) {
            if ((p[k] & 0xC0) != 0x80) ok = false;   // also catches the terminating NUL
            else cp = (cp << 6) | (p[k] & 0x3F);
        }
        if (ok) {
            if ((len == 3 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))) ||
                (len == 4 && (cp < 0x10000 || cp > 0x10FFFF))) ok = false;
        }
        if (!ok) { put("\xEF\xBF\xBD", 3); p++; continue; }
        if (cp == 0x2028) put("\\u2028", 6);
        else if (cp == 0x2029) put("\\u2029", 6);
        else put((const char*)p, len);
        p += len;
    }
    out[o] = 0;
    return over ? SIZE_MAX : o;
}

JsonBuf& JsonBuf::raw(const char* s) {
    size_t n = strlen(s);
    if (over_ || len_ + n + 1 > cap_) { over_ = true; return *this; }
    memcpy(b_ + len_, s, n); len_ += n; b_[len_] = 0;
    return *this;
}
JsonBuf& JsonBuf::ch(char c) { char s[2] = {c, 0}; return raw(s); }
JsonBuf& JsonBuf::str(const char* s) {
    if (!s) return null();
    if (over_ || len_ + 3 > cap_) { over_ = true; return *this; }
    b_[len_++] = '"';
    size_t n = jsonEscape(s, b_ + len_, cap_ - len_ - 1);  // keep room for closing quote
    if (n == SIZE_MAX) {  // truncated output is valid but cut: report overflow
        over_ = true; len_ += strlen(b_ + len_); b_[len_] = 0; return *this;
    }
    len_ += n; b_[len_++] = '"'; b_[len_] = 0;
    return *this;
}
JsonBuf& JsonBuf::key(const char* k) { str(k); return ch(':'); }
JsonBuf& JsonBuf::i(int64_t v) { char t[24]; snprintf(t, sizeof t, "%lld", (long long)v); return raw(t); }
JsonBuf& JsonBuf::u(uint64_t v) { char t[24]; snprintf(t, sizeof t, "%llu", (unsigned long long)v); return raw(t); }
JsonBuf& JsonBuf::f(float v, int d) {
    if (!isfinite(v)) return null();
    char t[40]; snprintf(t, sizeof t, "%.*f", d < 0 ? 0 : d > 9 ? 9 : d, (double)v); return raw(t);
}
JsonBuf& JsonBuf::b(bool v) { return raw(v ? "true" : "false"); }
JsonBuf& JsonBuf::null() { return raw("null"); }

// ------------------------------------------------------------- parsing

static int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool cookieGet(const char* h, const char* name, char* out, size_t cap) {
    if (!h || !name || !cap) return false;
    size_t nl = strlen(name);
    if (!nl) return false;
    const char* p = h;
    while (*p) {
        while (*p == ' ' || *p == ';' || *p == '\t') p++;
        const char* e = p;
        while (*e && *e != ';') e++;
        const char* eq = (const char*)memchr(p, '=', e - p);
        if (eq && (size_t)(eq - p) == nl && !memcmp(p, name, nl)) {
            size_t vl = e - eq - 1;
            while (vl && (eq[vl] == ' ' || eq[vl] == '\t')) vl--;  // eq[vl] is the last char (index vl)
            if (vl + 1 > cap) { return false; }
            memcpy(out, eq + 1, vl); out[vl] = 0;
            return true;
        }
        p = e;
    }
    return false;
}

bool queryGet(const char* q, const char* key, char* out, size_t cap) {
    if (!q || !key || !cap) return false;
    size_t kl = strlen(key);
    const char* p = q;
    while (*p) {
        const char* e = p;
        while (*e && *e != '&') e++;
        const char* eq = (const char*)memchr(p, '=', e - p);
        const char* ke = eq ? eq : e;
        if ((size_t)(ke - p) == kl && !memcmp(p, key, kl)) {
            size_t o = 0;
            const char* v = eq ? eq + 1 : e;
            while (v < e) {
                char c = *v;
                if (c == '%') {
                    if (v + 2 >= e) return false;
                    int a = hexVal(v[1]), b = hexVal(v[2]);
                    if (a < 0 || b < 0) return false;
                    c = (char)(a * 16 + b); v += 3;
                } else { if (c == '+') c = ' '; v++; }
                if (o + 1 >= cap) return false;
                out[o++] = c;
            }
            out[o] = 0;
            return true;
        }
        p = *e ? e + 1 : e;
    }
    return false;
}

bool parseU32(const char* s, uint32_t& out) {
    if (!s || !*s) return false;
    uint64_t v = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return false;
        v = v * 10 + (*s - '0');
        if (v > 0xFFFFFFFFull) return false;
    }
    out = (uint32_t)v;
    return true;
}

bool queryU32(const char* q, const char* key, uint32_t& out) {
    char t[16];
    return queryGet(q, key, t, sizeof t) && parseU32(t, out);
}

bool originMatchesHost(const char* origin, const char* host) {
    if (!origin || !host || !*host) return false;
    const char* o = origin;
    if (!strncmp(o, "http://", 7)) o += 7;
    else if (!strncmp(o, "https://", 8)) o += 8;
    else return false;
    size_t n = strlen(o);
    if (n != strlen(host)) return false;
    for (size_t i = 0; i < n; i++) {
        char a = o[i], b = host[i];
        if (a >= 'A' && a <= 'Z') a += 32;
        if (b >= 'A' && b <= 'Z') b += 32;
        if (a != b || a == '/' ) return false;
    }
    return true;
}

void hexEncode(const uint8_t* in, size_t n, char* out) {
    for (size_t i = 0; i < n; i++) { out[2 * i] = HEXD[in[i] >> 4]; out[2 * i + 1] = HEXD[in[i] & 15]; }
    out[2 * n] = 0;
}

bool hexDecode(const char* hex, uint8_t* out, size_t n) {
    if (!hex || strlen(hex) != 2 * n) return false;
    for (size_t i = 0; i < n; i++) {
        int a = hexVal(hex[2 * i]), b = hexVal(hex[2 * i + 1]);
        if (a < 0 || b < 0) return false;
        out[i] = (uint8_t)(a * 16 + b);
    }
    return true;
}

bool ctEqual(const void* a, const void* b, size_t n) {
    const volatile uint8_t* x = (const volatile uint8_t*)a;
    const volatile uint8_t* y = (const volatile uint8_t*)b;
    uint8_t d = 0;
    for (size_t i = 0; i < n; i++) d |= x[i] ^ y[i];
    return d == 0;
}

bool Lockout::locked(uint64_t nowMs, uint32_t& retryS) const {
    if (nowMs < until_) { retryS = (uint32_t)((until_ - nowMs + 999) / 1000); return true; }
    retryS = 0;
    return false;
}

void Lockout::fail(uint64_t nowMs) {
    if (fails_ < 1000) fails_++;
    if (fails_ >= THRESHOLD) {
        uint32_t shift = fails_ - THRESHOLD;
        uint32_t s = shift >= 5 ? MAX_S : BASE_S << shift;
        if (s > MAX_S) s = MAX_S;
        until_ = nowMs + (uint64_t)s * 1000;
    }
}


// ------------------------------------------------------- per-IP lockout

IpLockouts::E* IpLockouts::find(uint32_t key) {
    for (auto& x : e_) if (x.used && x.key == key) return &x;
    return nullptr;
}
const IpLockouts::E* IpLockouts::find(uint32_t key) const {
    for (auto& x : e_) if (x.used && x.key == key) return &x;
    return nullptr;
}

bool IpLockouts::locked(uint32_t key, uint64_t nowMs, uint32_t& retryS) const {
    const E* x = find(key);
    if (!x) { retryS = 0; return false; }
    return x->lo.locked(nowMs, retryS);
}

void IpLockouts::fail(uint32_t key, uint64_t nowMs) {
    E* x = find(key);
    if (!x) {
        // free slot, else an entry without failures, else the least recently used
        E* v = nullptr;
        for (auto& c : e_) if (!c.used) { v = &c; break; }
        if (!v) for (auto& c : e_) if (c.lo.failures() == 0) { v = &c; break; }
        if (!v) { v = &e_[0]; for (auto& c : e_) if (c.last < v->last) v = &c; }
        *v = E();
        v->used = true; v->key = key;
        x = v;
    }
    x->last = nowMs;
    x->lo.fail(nowMs);
}

void IpLockouts::success(uint32_t key) {
    E* x = find(key);
    if (x) *x = E();
}

bool GlobalLimit::locked(uint64_t nowMs, uint32_t& retryS) const {
    if (nowMs < until_) { retryS = (uint32_t)((until_ - nowMs + 999) / 1000); return true; }
    retryS = 0;
    return false;
}

void GlobalLimit::fail(uint64_t nowMs) {
    if (n_ == 0 || nowMs - start_ > WINDOW_MS) { n_ = 0; start_ = nowMs; }
    if (++n_ >= LIMIT) { until_ = nowMs + LOCK_MS; n_ = 0; }
}

// ------------------------------------------------------------ host names

void sanitizeHost(const char* in, char* out, size_t cap) {
    size_t o = 0;
    bool lastDash = true;
    for (const char* p = in; *p && o + 1 < cap && o < 31; p++) {
        char c = *p;
        if (c >= 'A' && c <= 'Z') c += 32;
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) { out[o++] = c; lastDash = false; }
        else if (!lastDash) { out[o++] = '-'; lastDash = true; }
    }
    while (o && out[o - 1] == '-') o--;
    if (!o) { strcpy(out, "freqsensor"); return; }
    out[o] = 0;
}

static bool ipv4Literal(const char* s, size_t n) {
    int dots = 0, digits = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '.') { if (!digits) return false; dots++; digits = 0; }
        else if (s[i] >= '0' && s[i] <= '9') { if (++digits > 3) return false; }
        else return false;
    }
    return dots == 3 && digits > 0;
}

bool hostAllowed(const char* h, const char* host) {
    if (!h || !*h || !host || !*host) return false;
    size_t n = strlen(h);
    if (n > 253) return false;
    char b[256];
    size_t m = 0;
    if (h[0] == '[') {  // IPv6 literal [..]:port
        const char* e = strchr(h, ']');
        if (!e || e == h + 1) return false;
        for (const char* p = h + 1; p < e; p++)
            if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F') || *p == ':' || *p == '.')) return false;
        const char* r = e + 1;
        if (*r == ':') { if (!r[1]) return false; for (r++; *r; r++) if (*r < '0' || *r > '9') return false; }
        else if (*r) return false;
        return true;
    }
    const char* colon = strchr(h, ':');
    size_t hl = colon ? (size_t)(colon - h) : n;
    if (colon) {
        if (!colon[1] || strlen(colon + 1) > 5) return false;
        for (const char* p = colon + 1; *p; p++) if (*p < '0' || *p > '9') return false;
    }
    if (hl && h[hl - 1] == '.') hl--;  // absolute name
    if (!hl) return false;
    if (ipv4Literal(h, hl)) return true;
    for (size_t i = 0; i < hl; i++) {
        char c = h[i];
        if (c >= 'A' && c <= 'Z') c += 32;
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_')) return false;
        b[m++] = c;
    }
    b[m] = 0;
    size_t kl = strlen(host);
    if (m == kl) return !memcmp(b, host, kl);
    if (m > kl + 1 && !memcmp(b, host, kl) && b[kl] == '.') return b[kl + 1] != '.';  // host.local, host.fritz.box
    return false;
}

}  // namespace webutil
