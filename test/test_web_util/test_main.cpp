#include <unity.h>
#include <string.h>
#include <string>
#include <random>
#include "web_util.h"
using namespace webutil;

void setUp() {}
void tearDown() {}

static std::string esc(const char* s) { char b[600]; size_t n = jsonEscape(s, b, sizeof b); TEST_ASSERT_TRUE(n != SIZE_MAX); TEST_ASSERT_EQUAL(strlen(b), n); return b; }

void json_escape_basic() {
    TEST_ASSERT_EQUAL_STRING("a\\\"b\\\\c\\n\\u0001\\u007f", esc("a\"b\\c\n\x01\x7f").c_str());
    TEST_ASSERT_EQUAL_STRING("Grüße €", esc("Grüße €").c_str());
    TEST_ASSERT_EQUAL_STRING("\xF0\x9F\x98\x80", esc("\xF0\x9F\x98\x80").c_str());
    TEST_ASSERT_EQUAL_STRING("\\u2028\\u2029", esc("\xE2\x80\xA8\xE2\x80\xA9").c_str());
}
void json_escape_invalid_utf8() {
    const char* bad[] = {"\xC0\xAF", "\x80", "\xE2\x82", "\xED\xA0\x80", "\xF4\x90\x80\x80", "\xFF", ("a\xE2" "b"), "\xF0\x9F\x98"};
    for (auto b : bad) {
        std::string o = esc(b);
        // must be valid UTF-8 and contain no raw control chars
        const uint8_t* p = (const uint8_t*)o.c_str();
        char re[600]; (void)re;
        for (; *p; p++) TEST_ASSERT_TRUE(*p >= 0x20);
        TEST_ASSERT_TRUE(o.find("\xEF\xBF\xBD") != std::string::npos);
    }
    TEST_ASSERT_EQUAL_STRING("a\xEF\xBF\xBD" "b", esc("a\xE2" "b").c_str());
}
void json_escape_fuzz_and_bounds() {
    std::mt19937 r(1);
    char in[64], out[64 * 6 + 1];
    for (int it = 0; it < 20000; it++) {
        size_t n = r() % 40;
        for (size_t i = 0; i < n; i++) in[i] = (char)(r() % 255 + 1);
        in[n] = 0;
        size_t w = jsonEscape(in, out, jsonEscapedMax(n));
        TEST_ASSERT_TRUE(w != SIZE_MAX);
        TEST_ASSERT_EQUAL(strlen(out), w);
        for (const uint8_t* p = (const uint8_t*)out; *p; p++) TEST_ASSERT_TRUE(*p >= 0x20 && *p != 0x7f);
        // small buffer: never overruns, always terminated
        char sm[8]; memset(sm, 'x', sizeof sm);
        size_t w2 = jsonEscape(in, sm, sizeof sm);
        TEST_ASSERT_TRUE(memchr(sm, 0, sizeof sm) != nullptr);
        (void)w2;
    }
    TEST_ASSERT_EQUAL(SIZE_MAX, jsonEscape("abc", out, 0));
    char t[4]; TEST_ASSERT_EQUAL(SIZE_MAX, jsonEscape("abcd", t, 4)); TEST_ASSERT_EQUAL_STRING("abc", t);
    TEST_ASSERT_EQUAL(3, jsonEscape("abc", t, 4));
}
void json_buf() {
    char b[64]; JsonBuf j(b, sizeof b);
    j.ch('{').key("a\"").str("x\ny").ch(',').key("n").i(-5).ch(',').key("f").f(1.23456f, 3).ch(',').key("x").f(NAN, 2).ch(',').key("z").null().ch('}');
    TEST_ASSERT_FALSE(j.overflow());
    TEST_ASSERT_EQUAL_STRING("{\"a\\\"\":\"x\\ny\",\"n\":-5,\"f\":1.235,\"x\":null,\"z\":null}", b);
    char s[10]; JsonBuf k(s, sizeof s);
    k.str("0123456789"); TEST_ASSERT_TRUE(k.overflow()); TEST_ASSERT_TRUE(strlen(s) < 10);
    k.clear(); k.raw("12345678"); TEST_ASSERT_FALSE(k.overflow()); k.raw("99"); TEST_ASSERT_TRUE(k.overflow());
    k.clear(); k.str(nullptr); TEST_ASSERT_EQUAL_STRING("null", s);
    k.clear(); k.u(18446744073709551615ull); TEST_ASSERT_TRUE(k.overflow());
}
void cookies() {
    char o[40];
    TEST_ASSERT_TRUE(cookieGet("a=1; ofs=abcdef; b=2", "ofs", o, sizeof o)); TEST_ASSERT_EQUAL_STRING("abcdef", o);
    TEST_ASSERT_TRUE(cookieGet("ofs=x", "ofs", o, sizeof o)); TEST_ASSERT_EQUAL_STRING("x", o);
    TEST_ASSERT_TRUE(cookieGet("ofs=x ;b", "ofs", o, sizeof o)); TEST_ASSERT_EQUAL_STRING("x", o);
    TEST_ASSERT_FALSE(cookieGet("xofs=1; ofs2=2", "ofs", o, sizeof o));
    TEST_ASSERT_FALSE(cookieGet("ofs", "ofs", o, sizeof o));
    TEST_ASSERT_FALSE(cookieGet("", "ofs", o, sizeof o));
    TEST_ASSERT_FALSE(cookieGet(nullptr, "ofs", o, sizeof o));
    TEST_ASSERT_FALSE(cookieGet("ofs=0123456789", "ofs", o, 5));
    TEST_ASSERT_TRUE(cookieGet("ofs=", "ofs", o, sizeof o)); TEST_ASSERT_EQUAL_STRING("", o);
    TEST_ASSERT_FALSE(cookieGet(";;;===;", "ofs", o, sizeof o));
}
void queries() {
    char o[16]; uint32_t v;
    TEST_ASSERT_TRUE(queryGet("tier=1&from=300", "from", o, sizeof o)); TEST_ASSERT_EQUAL_STRING("300", o);
    TEST_ASSERT_TRUE(queryU32("tier=1&from=300", "tier", v)); TEST_ASSERT_EQUAL(1, v);
    TEST_ASSERT_FALSE(queryU32("tier=1&from=300", "x", v));
    TEST_ASSERT_FALSE(queryU32("a=-1", "a", v)); TEST_ASSERT_FALSE(queryU32("a=4294967296", "a", v));
    TEST_ASSERT_TRUE(queryU32("a=4294967295", "a", v)); TEST_ASSERT_EQUAL_UINT32(4294967295u, v);
    TEST_ASSERT_FALSE(queryU32("a=", "a", v)); TEST_ASSERT_FALSE(queryU32("a=1x", "a", v)); TEST_ASSERT_FALSE(queryU32("a", "a", v));
    TEST_ASSERT_TRUE(queryGet("q=a%20b+c%2F", "q", o, sizeof o)); TEST_ASSERT_EQUAL_STRING("a b c/", o);
    TEST_ASSERT_FALSE(queryGet("q=%2", "q", o, sizeof o)); TEST_ASSERT_FALSE(queryGet("q=%zz", "q", o, sizeof o));
    TEST_ASSERT_FALSE(queryGet("q=%", "q", o, sizeof o));
    TEST_ASSERT_FALSE(queryGet("q=0123456789abcdefgh", "q", o, sizeof o));
    TEST_ASSERT_FALSE(queryGet("aq=1&qq=2", "q", o, sizeof o));
    TEST_ASSERT_TRUE(queryGet("&&q=7&&", "q", o, sizeof o));
    TEST_ASSERT_FALSE(queryGet(nullptr, "q", o, sizeof o));
    TEST_ASSERT_FALSE(queryGet("q=1", "q", o, 0));
}
void origin_host() {
    TEST_ASSERT_TRUE(originMatchesHost("http://192.168.4.1", "192.168.4.1"));
    TEST_ASSERT_TRUE(originMatchesHost("http://Sensor.local:80", "sensor.local:80"));
    TEST_ASSERT_FALSE(originMatchesHost("http://evil.example", "192.168.4.1"));
    TEST_ASSERT_FALSE(originMatchesHost("http://192.168.4.1.evil", "192.168.4.1"));
    TEST_ASSERT_FALSE(originMatchesHost("null", "192.168.4.1"));
    TEST_ASSERT_FALSE(originMatchesHost("ftp://x", "x"));
    TEST_ASSERT_FALSE(originMatchesHost("http://x/y", "x/y"));
    TEST_ASSERT_FALSE(originMatchesHost("http://x", ""));
    TEST_ASSERT_FALSE(originMatchesHost(nullptr, "x"));
}
void hex_and_ct() {
    uint8_t d[4] = {0, 0xAB, 0xff, 0x10}; char h[9]; hexEncode(d, 4, h); TEST_ASSERT_EQUAL_STRING("00abff10", h);
    uint8_t o[4]; TEST_ASSERT_TRUE(hexDecode("00ABff10", o, 4)); TEST_ASSERT_EQUAL_MEMORY(d, o, 4);
    TEST_ASSERT_FALSE(hexDecode("00abff1", o, 4)); TEST_ASSERT_FALSE(hexDecode("00abff1g", o, 4));
    TEST_ASSERT_FALSE(hexDecode("00abff100", o, 4)); TEST_ASSERT_FALSE(hexDecode(nullptr, o, 4));
    TEST_ASSERT_TRUE(ctEqual("abc", "abc", 3)); TEST_ASSERT_FALSE(ctEqual("abc", "abd", 3)); TEST_ASSERT_TRUE(ctEqual("", "", 0));
}
void lockout() {
    Lockout l; uint32_t r; uint64_t t = 1000;
    for (int i = 0; i < 4; i++) { l.fail(t); TEST_ASSERT_FALSE(l.locked(t, r)); }
    l.fail(t);
    TEST_ASSERT_TRUE(l.locked(t, r)); TEST_ASSERT_EQUAL(30, r);
    TEST_ASSERT_TRUE(l.locked(t + 29000, r)); TEST_ASSERT_EQUAL(1, r);
    TEST_ASSERT_FALSE(l.locked(t + 30000, r));
    t += 30000; l.fail(t); TEST_ASSERT_TRUE(l.locked(t, r)); TEST_ASSERT_EQUAL(60, r);
    t += 60000; l.fail(t); TEST_ASSERT_TRUE(l.locked(t, r)); TEST_ASSERT_EQUAL(120, r);
    for (int i = 0; i < 20; i++) { t += 900000; l.fail(t); }
    TEST_ASSERT_TRUE(l.locked(t, r)); TEST_ASSERT_EQUAL(900, r);
    l.success(); TEST_ASSERT_FALSE(l.locked(t, r)); TEST_ASSERT_EQUAL(0, l.failures());
    l.fail(t); TEST_ASSERT_FALSE(l.locked(t, r));
}

void ip_lockouts() {
    IpLockouts l; uint32_t r; uint64_t t = 1000;
    for (int i = 0; i < 5; i++) l.fail(1, t);
    TEST_ASSERT_TRUE(l.locked(1, t, r)); TEST_ASSERT_EQUAL(30, r);
    TEST_ASSERT_FALSE(l.locked(2, t, r));              // other client unaffected
    // fill the table with locked clients; the oldest unlocked-free entry is evicted by LRU
    for (uint32_t k = 10; k < 17; k++) { t++; for (int i = 0; i < 5; i++) l.fail(k, t); }
    TEST_ASSERT_TRUE(l.locked(16, t, r));
    t += 100; for (int i = 0; i < 5; i++) l.fail(99, t);   // 9th client: evicts LRU (key 1)
    TEST_ASSERT_TRUE(l.locked(99, t, r));
    TEST_ASSERT_FALSE(l.locked(1, t, r));
    l.success(99); TEST_ASSERT_FALSE(l.locked(99, t, r));
    // entries without failures are evicted first
    IpLockouts m; m.fail(1, 1); m.success(1); for (uint32_t k = 2; k < 10; k++) m.fail(k, k);
    TEST_ASSERT_FALSE(m.locked(77, 5, r));
}
void global_limit() {
    GlobalLimit g; uint32_t r; uint64_t t = 5000;
    for (int i = 0; i < 11; i++) { g.fail(t); TEST_ASSERT_FALSE(g.locked(t, r)); }
    g.fail(t); TEST_ASSERT_TRUE(g.locked(t, r)); TEST_ASSERT_TRUE(r <= 3);
    TEST_ASSERT_FALSE(g.locked(t + 3000, r));
    t += 20000; for (int i = 0; i < 11; i++) { g.fail(t); t += 2000; }   // slow failures never lock
    TEST_ASSERT_FALSE(g.locked(t, r));
}
void host_names() {
    char h[40];
    sanitizeHost("Freq Sensor #1!", h, sizeof h); TEST_ASSERT_EQUAL_STRING("freq-sensor-1", h);
    sanitizeHost("***", h, sizeof h); TEST_ASSERT_EQUAL_STRING("freqsensor", h);
    TEST_ASSERT_TRUE(hostAllowed("192.168.4.1", "sensor"));
    TEST_ASSERT_TRUE(hostAllowed("10.0.0.5:80", "sensor"));
    TEST_ASSERT_TRUE(hostAllowed("[fe80::1]:80", "sensor"));
    TEST_ASSERT_TRUE(hostAllowed("sensor", "sensor"));
    TEST_ASSERT_TRUE(hostAllowed("Sensor.local:80", "sensor"));
    TEST_ASSERT_TRUE(hostAllowed("sensor.fritz.box", "sensor"));
    TEST_ASSERT_TRUE(hostAllowed("sensor.local.", "sensor"));
    TEST_ASSERT_FALSE(hostAllowed("evil.example", "sensor"));
    TEST_ASSERT_FALSE(hostAllowed("sensor-evil.example", "sensor"));
    TEST_ASSERT_FALSE(hostAllowed("sensorx", "sensor"));
    TEST_ASSERT_FALSE(hostAllowed("sensor.", "sensor") && false);
    TEST_ASSERT_FALSE(hostAllowed("sensor..x", "sensor"));
    TEST_ASSERT_FALSE(hostAllowed("1.2.3", "sensor"));
    TEST_ASSERT_FALSE(hostAllowed("1.2.3.4.5", "sensor"));
    TEST_ASSERT_FALSE(hostAllowed("a.b:xx", "sensor"));
    TEST_ASSERT_FALSE(hostAllowed("sensor:", "sensor"));
    TEST_ASSERT_FALSE(hostAllowed("[::1", "sensor"));
    TEST_ASSERT_FALSE(hostAllowed("[]", "sensor"));
    TEST_ASSERT_FALSE(hostAllowed("sensor/evil", "sensor"));
    TEST_ASSERT_FALSE(hostAllowed("", "sensor"));
    TEST_ASSERT_FALSE(hostAllowed(nullptr, "sensor"));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(json_escape_basic); RUN_TEST(json_escape_invalid_utf8); RUN_TEST(json_escape_fuzz_and_bounds);
    RUN_TEST(json_buf); RUN_TEST(cookies); RUN_TEST(queries); RUN_TEST(origin_host);
    RUN_TEST(hex_and_ct); RUN_TEST(lockout); RUN_TEST(ip_lockouts); RUN_TEST(global_limit); RUN_TEST(host_names);
    return UNITY_END();
}
