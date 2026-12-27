#include <unity.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include "pushover.h"
using namespace pushover;

void setUp() {}
void tearDown() {}

static Message msg() {
    Message m; m.token = "tok"; m.user = "usr"; m.title = "Keller & Büro"; m.text = "GRID ALARM: 49.187 Hz (-0.813)"; m.epoch = 1700000000;
    return m;
}
void request() {
    char b[MAX_REQUEST]; Message m = msg();
    size_t n = buildRequest(b, sizeof b, m);
    TEST_ASSERT_EQUAL(strlen(b), n);
    const char* body = strstr(b, "\r\n\r\n"); TEST_ASSERT_NOT_NULL(body); body += 4;
    TEST_ASSERT_EQUAL_STRING("token=tok&user=usr&title=Keller%20%26%20B%C3%BCro&message=GRID%20ALARM%3A%2049.187%20Hz%20%28-0.813%29&priority=0&timestamp=1700000000", body);
    TEST_ASSERT_EQUAL(strlen(body), atoi(strstr(b, "Content-Length: ") + 16));
    TEST_ASSERT_TRUE(strstr(b, "POST /1/messages.json HTTP/1.1\r\nHost: api.pushover.net\r\n") == b);
    m.device = "phone,tablet"; m.priority = 2; m.epoch = 0;
    buildRequest(b, sizeof b, m);
    TEST_ASSERT_NOT_NULL(strstr(b, "&device=phone%2Ctablet&")); TEST_ASSERT_NOT_NULL(strstr(b, "&priority=2&retry=60&expire=1800"));
    TEST_ASSERT_NULL(strstr(b, "timestamp"));
}
void request_bounds() {
    // longest possible values fit
    std::string d(64, ','), t(32, '%'), x(200, '&'), k(30, 'a');
    Message m; m.token = m.user = k.c_str(); m.device = d.c_str(); m.title = t.c_str(); m.text = x.c_str(); m.priority = 2; m.epoch = 0xFFFFFFFF;
    char b[MAX_REQUEST]; TEST_ASSERT_TRUE(buildRequest(b, sizeof b, m) > 0);
    for (size_t cap = 0; cap < 1400; cap++) {   // too small: 0, never a write behind the end
        std::string s(cap + 8, 'Z'); size_t n = buildRequest(&s[0], cap, m);
        TEST_ASSERT_TRUE(n < cap || n == 0);
        for (size_t i = cap; i < s.size(); i++) TEST_ASSERT_EQUAL('Z', s[i]);
    }
}
void answers() {
    char e[48];
    TEST_ASSERT_EQUAL(Verdict::Sent, judge("HTTP/1.1 200 OK\r\n\r\n{\"status\":1}", e, sizeof e)); TEST_ASSERT_EQUAL_STRING("", e);
    TEST_ASSERT_EQUAL(Verdict::Rejected, judge("HTTP/1.1 400 Bad Request\r\n\r\n{\"token\":\"invalid\",\"errors\":[\"application token is invalid\"],\"status\":0}", e, sizeof e));
    TEST_ASSERT_EQUAL_STRING("application token is invalid", e);
    TEST_ASSERT_EQUAL(Verdict::Rejected, judge("HTTP/1.1 429 Too Many\r\n", e, sizeof e));
    TEST_ASSERT_EQUAL(Verdict::Rejected, judge("HTTP/1.1 413 X\r\n", e, sizeof e)); TEST_ASSERT_TRUE(e[0]);
    for (const char* a : {"", "HTTP/1.", "HTTP/1.1", "HTTP/1.1 ", "HTTP/1.1 502 Bad\r\n", "HTTP/1.1 301 X", "rubbish"}) {
        TEST_ASSERT_EQUAL_MESSAGE(Verdict::Retry, judge(a, e, sizeof e), a); TEST_ASSERT_TRUE(e[0]);
    }
    std::string lng = "HTTP/1.1 400 X\r\n\r\n{\"errors\":[\"" + std::string(300, 'x');
    judge(lng.c_str(), e, sizeof e); TEST_ASSERT_EQUAL(sizeof e - 1, strlen(e));
}
void priorities() {
    ofs::AlarmTransition t; t.event.sev = ofs::Severity::Level2;
    TEST_ASSERT_EQUAL(2, priorityFor(Loud::Emergency, t)); TEST_ASSERT_EQUAL(1, priorityFor(Loud::High, t)); TEST_ASSERT_EQUAL(0, priorityFor(Loud::Normal, t));
    t.event.sev = ofs::Severity::Alert; TEST_ASSERT_EQUAL(0, priorityFor(Loud::Emergency, t));
    t.event.sev = ofs::Severity::Level2; t.kind = ofs::Transition::Cleared; TEST_ASSERT_EQUAL(0, priorityFor(Loud::Emergency, t));
}
void texts() {
    ofs::AlarmEvent e; e.sev = ofs::Severity::Level1; e.startUp = 100; e.peakHz = 49.187f; e.peakRocof = -0.61f;
    char t[MAX_TEXT]; buildUpdate(t, sizeof t, e, 225);
    TEST_ASSERT_EQUAL_STRING("STILL ACTIVE for 2 min 5 s: grid alarm level 1, peak 49.187 Hz (-0.813), RoCoF up to -0.61 Hz/s", t);
    Stats s; s.valid = true; s.hz = 49.2f; s.rocof = 0.02f; s.m15 = {true, 49.187f, 50.02f}; s.h24 = {true, 49.1f, 50.1f}; s.alarms = 3; s.upS = 90000;
    strcpy(t, "X"); addStats(t, sizeof t, s);
    TEST_ASSERT_EQUAL_STRING("X\n\nNow: 49.200 Hz (-0.800), RoCoF +0.020 Hz/s\n15 min: 49.187 to 50.020 Hz\n24 h: 49.100 to 50.100 Hz\nAlarms in 24 h: 3", t);
    s.valid = false; s.upS = 60; strcpy(t, "X"); addStats(t, sizeof t, s);
    TEST_ASSERT_NOT_NULL(strstr(t, "Now: no mains signal")); TEST_ASSERT_NOT_NULL(strstr(t, "Alarms in 24 h: 3 (running for 1 min 0 s)"));
    for (size_t cap = 1; cap < 200; cap++) { std::string b(cap + 4, 'Z'); buildUpdate(&b[0], cap, e, 225); addStats(&b[0], cap, s); TEST_ASSERT_TRUE(strlen(b.c_str()) < cap); TEST_ASSERT_EQUAL('Z', b[cap]); }
    // the longest text fits into a request
    std::string d(64, ','), k(30, 'a'), x(MAX_TEXT - 1, '\n'), n(47, '%');
    Message m; m.token = m.user = k.c_str(); m.device = d.c_str(); m.title = n.c_str(); m.text = x.c_str(); m.priority = 2; m.epoch = 0xFFFFFFFF;
    char b[MAX_REQUEST]; TEST_ASSERT_TRUE(buildRequest(b, sizeof b, m) > 0);
}
int main() {
    UNITY_BEGIN();
    RUN_TEST(request); RUN_TEST(request_bounds); RUN_TEST(answers); RUN_TEST(priorities); RUN_TEST(texts);
    return UNITY_END();
}
