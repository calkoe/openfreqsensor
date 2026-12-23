// Pure helpers for the web server (no Arduino, host-testable).
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace webutil {

// ---- JSON
// Escapes `in` (NUL-terminated, arbitrary bytes) for use inside a JSON string.
// Invalid UTF-8 becomes U+FFFD, control characters \u00XX, and '"', '\\', DEL,
// U+2028/2029 are escaped. Output is NUL-terminated. Returns the length written
// or SIZE_MAX if `cap` is too small (the output is then truncated at a character
// boundary and still terminated). Worst case is 6 * strlen(in) + 1.
size_t jsonEscape(const char* in, char* out, size_t cap);
constexpr size_t jsonEscapedMax(size_t n) { return 6 * n + 1; }

// Bounded JSON writer for streaming chunks. Never writes beyond its buffer;
// `overflow()` is set instead.
class JsonBuf {
public:
    JsonBuf(char* buf, size_t cap) : b_(buf), cap_(cap) { if (cap_) b_[0] = 0; }
    void clear() { len_ = 0; over_ = false; if (cap_) b_[0] = 0; }
    JsonBuf& raw(const char* s);
    JsonBuf& ch(char c);
    JsonBuf& str(const char* s);           // "escaped" (nullptr -> null)
    JsonBuf& key(const char* k);           // "k":
    JsonBuf& i(int64_t v);
    JsonBuf& u(uint64_t v);
    JsonBuf& f(float v, int decimals);     // NaN/Inf -> null
    JsonBuf& b(bool v);
    JsonBuf& null();
    const char* data() const { return b_; }
    size_t size() const { return len_; }
    bool overflow() const { return over_; }
    size_t room() const { return cap_ - len_ - 1; }
private:
    char* b_; size_t cap_; size_t len_ = 0; bool over_ = false;
};

// ---- HTTP text parsing
// Value of cookie `name` from a Cookie header. False if absent or too long.
bool cookieGet(const char* header, const char* name, char* out, size_t cap);
// Value of `key` from a query string (without '?'), percent-decoded.
bool queryGet(const char* query, const char* key, char* out, size_t cap);
// Strict unsigned decimal (digits only, no overflow). Missing key: false.
bool queryU32(const char* query, const char* key, uint32_t& out);
bool parseU32(const char* s, uint32_t& out);
// Origin ("http://host[:port]") against Host header ("host[:port]"), case-insensitive.
bool originMatchesHost(const char* origin, const char* host);

// ---- hex and comparison
void hexEncode(const uint8_t* in, size_t n, char* out);  // out: 2n+1 bytes
bool hexDecode(const char* hex, uint8_t* out, size_t n);  // exactly 2n digits
// Constant time, independent of the content. Different lengths are unequal.
bool ctEqual(const void* a, const void* b, size_t n);

// ---- Login lockout
// After `threshold` consecutive failures, the next login is refused for 30 s;
// every further failure doubles that, up to 15 min. Success resets.
class Lockout {
public:
    static constexpr uint32_t THRESHOLD = 5, BASE_S = 30, MAX_S = 900;
    // True if locked; `retryS` = seconds left (rounded up).
    bool locked(uint64_t nowMs, uint32_t& retryS) const;
    void fail(uint64_t nowMs);
    void success() { fails_ = 0; until_ = 0; }
    uint32_t failures() const { return fails_; }
private:
    uint32_t fails_ = 0;
    uint64_t until_ = 0;
};

// Per client address (8 entries, least recently used is evicted). `key` is a
// 32-bit fold of the peer address.
class IpLockouts {
public:
    static constexpr int N = 8;
    bool locked(uint32_t key, uint64_t nowMs, uint32_t& retryS) const;
    void fail(uint32_t key, uint64_t nowMs);
    void success(uint32_t key);
private:
    struct E { bool used = false; uint32_t key = 0; uint64_t last = 0; Lockout lo; };
    E e_[N];
    E* find(uint32_t key);
    const E* find(uint32_t key) const;
};

// Mild limit over all clients: WINDOW_MS with LIMIT failures locks for LOCK_MS
// only, so the owner is never shut out for long.
class GlobalLimit {
public:
    static constexpr uint32_t LIMIT = 12, WINDOW_MS = 10000, LOCK_MS = 3000;
    bool locked(uint64_t nowMs, uint32_t& retryS) const;
    void fail(uint64_t nowMs);
private:
    uint32_t n_ = 0; uint64_t start_ = 0, until_ = 0;
};

// ---- Host names
// Device host name from the device name (same rules as the network module).
void sanitizeHost(const char* in, char* out, size_t cap);
// DNS rebinding protection: accepts an IP literal, `host`, `host.local` and
// `host.<anything>` (router domains), with optional port.
bool hostAllowed(const char* hostHeader, const char* host);

}  // namespace webutil
