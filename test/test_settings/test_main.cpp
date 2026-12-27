#include <unity.h>
#include <string.h>
#include "settings.h"
using namespace settings;

void setUp() {}
void tearDown() {}

static Settings base() { Settings s; strcpy(s.apPass, "abcdefghijkl"); return s; }
static Error apply(Settings& s, const char* json, uint8_t* mask = nullptr, int* n = nullptr) {
    JsonDocument d; TEST_ASSERT_FALSE(deserializeJson(d, json));
    uint8_t m; int c;
    Error e = patch(s, d.as<JsonObjectConst>(), m, c);
    if (mask) *mask = m;
    if (n) *n = c;
    return e;
}

void defaults_valid() { Settings s = base(); Error e = validate(s); TEST_ASSERT_FALSE_MESSAGE((bool)e, e.field.c_str()); }

void secrets_never_exposed() {
    Settings s = base(); strcpy(s.wifiPass, "geheim-wlan"); strcpy(s.mqttPass, "geheim-mqtt");
    JsonDocument d; toJson(s, d.to<JsonObject>());
    std::string out; serializeJson(d, out);
    TEST_ASSERT_TRUE(out.find("geheim") == std::string::npos);
    TEST_ASSERT_TRUE(out.find("abcdefghijkl") == std::string::npos);
    TEST_ASSERT_TRUE(out.find("123456") == std::string::npos);
    TEST_ASSERT_TRUE(d["wifi.passSet"]); TEST_ASSERT_FALSE(d["wifi.pass"].is<const char*>());
    TEST_ASSERT_TRUE(out.find("\"lim.std\":0.05,") != std::string::npos);
}
void roundtrip() {
    Settings s = base(); JsonDocument d; toJson(s, d.to<JsonObject>());
    size_t n; const Field* f = fields(n);
    for (size_t i = 0; i < n; i++) if (f[i].secret) d.remove(std::string(f[i].key) + "Set");
    std::string wire; serializeJson(d, wire); deserializeJson(d, wire);
    uint8_t m; int c; Error e = patch(s, d.as<JsonObjectConst>(), m, c);
    TEST_ASSERT_FALSE_MESSAGE((bool)e, e.field.c_str());
    TEST_ASSERT_EQUAL(0, c); TEST_ASSERT_EQUAL(0, m);
}
void patch_ok() {
    Settings s = base(); uint8_t m; int c;
    TEST_ASSERT_FALSE((bool)apply(s, R"({"mqtt.host":"b.example","mqtt.tls":"insecure","lim.alert":0.15})", &m, &c));
    TEST_ASSERT_EQUAL(3, c); TEST_ASSERT_EQUAL(APPLY_MQTT, m);
    TEST_ASSERT_EQUAL(2, s.mqttTls); TEST_ASSERT_EQUAL_FLOAT(0.15f, s.limAlert);
}
void tls_and_mesh_exclusive() {
    Settings s = base(); strcpy(s.mqttHost, "b"); strcpy(s.mqttTopic, "t"); strcpy(s.meshAddr, "aa:bb:cc:dd:ee:ff");
    s.mqttOn = s.meshOn = true; s.mqttTls = 2;
    TEST_ASSERT_EQUAL_STRING("mqtt.tls", validate(s).field.c_str());
    s.mqttTls = 0; TEST_ASSERT_FALSE((bool)validate(s));
    s.mqttTls = 1; s.mqttOn = false; TEST_ASSERT_FALSE((bool)validate(s));
}
void secret_null_deletes() {
    Settings s = base(); strcpy(s.mqttPass, "x");
    TEST_ASSERT_FALSE((bool)apply(s, R"({"mqtt.pass":null})")); TEST_ASSERT_EQUAL_STRING("", s.mqttPass);
    TEST_ASSERT_TRUE((bool)apply(s, R"({"mqtt.host":null})"));
    TEST_ASSERT_TRUE((bool)apply(s, R"({"ap.pass":null})"));
}
void patch_rejects() {
    const char* bad[] = {R"({"nope":1})", R"({"mqtt.port":65537})", R"({"mqtt.port":"1883"})", R"({"mqtt.port":-1})",
        R"({"mqtt.on":1})", R"({"mqtt.tls":"x"})", R"({"ap.pass":"kurz"})", R"({"buz.minSev":"none"})",
        R"({"dev.name":""})", R"({"dev.name":"a\nb"})", R"({"lim.alert":99})",
        R"({"wifi.ssid":"123456789012345678901234567890123"})"};
    for (auto b : bad) { Settings s = base(); TEST_ASSERT_TRUE_MESSAGE((bool)apply(s, b), b); }
}
static void bad(const char* json, const char* field) {
    Settings s = base(); Error p = apply(s, json); TEST_ASSERT_FALSE_MESSAGE((bool)p, json);
    TEST_ASSERT_EQUAL_STRING_MESSAGE(field, validate(s).field.c_str(), json);
}
void cross_rules() {
    bad(R"({"lim.alert":0.9})", "lim.l1");
    bad(R"({"lim.std":0.3})", "lim.alert");
    bad(R"({"lim.l1":2.6})", "lim.l2");
    bad(R"({"lim.std":0.15,"lim.hyst":0.06})", "lim.hyst");
    bad(R"({"wifi.pass":"kurz"})", "wifi.pass");
    bad(R"({"mqtt.on":true})", "mqtt.host");
    bad(R"({"mqtt.on":true,"mqtt.host":"h"})", "mqtt.topic");
    bad(R"({"mqtt.topic":"a/#"})", "mqtt.topic");
    bad(R"({"mqtt.pass":"p"})", "mqtt.user");
    bad(R"({"mesh.addr":"aa:bb:cc:dd:ee"})", "mesh.addr");
    bad(R"({"mesh.addr":"aa:bb:cc:dd:ee:gg"})", "mesh.addr");
    bad(R"({"mesh.contact":"01234567890123456789012345678901x"})", "mesh.contact");
    bad(R"({"mesh.on":true,"mesh.addr":"aa:bb:cc:dd:ee:ff","mesh.target":"contact"})", "mesh.contact");
}
void mesh_names() {
    Settings s = base();   // can be switched on without a node: the search needs it
    TEST_ASSERT_FALSE((bool)apply(s, R"({"mesh.on":true})")); TEST_ASSERT_FALSE((bool)validate(s));
    TEST_ASSERT_FALSE((bool)apply(s, R"({"mesh.node":"MeshCore-Dach","mesh.chName":"Netz","mesh.target":"contact","mesh.contact":"Jörg"})"));
    TEST_ASSERT_FALSE((bool)validate(s));
    TEST_ASSERT_TRUE(isPubKey("a0b1c2d3e4f5")); TEST_ASSERT_FALSE(isPubKey("a0b1c2d3e4f")); TEST_ASSERT_FALSE(isPubKey("abba"));
    TEST_ASSERT_FALSE(isPubKey("a0b1c2d3e4f5xy")); TEST_ASSERT_FALSE(isPubKey(""));
}
void push_accounts() {
    const char* K = "abcdefghijklmnopqrstuvwxyz0123";
    Settings s = base();
    TEST_ASSERT_FALSE((bool)apply(s, R"({"push2.on":true,"push2.minSev":"l2","push2.prio":"emergency","push2.gapS":43200,"push2.device":"phone,tab-1"})"));
    TEST_ASSERT_TRUE(s.push[1].on); TEST_ASSERT_FALSE(s.push[0].on); TEST_ASSERT_EQUAL(3, s.push[1].minSev);
    TEST_ASSERT_EQUAL(2, s.push[1].prio); TEST_ASSERT_EQUAL(43200, s.push[1].gapS);
    TEST_ASSERT_EQUAL_STRING("push2.user", validate(s).field.c_str());
    strcpy(s.push[1].user, K); TEST_ASSERT_EQUAL_STRING("push.token", validate(s).field.c_str());
    strcpy(s.pushToken, K); TEST_ASSERT_FALSE((bool)validate(s));
    JsonDocument d; toJson(s, d.to<JsonObject>()); std::string out; serializeJson(d, out);
    TEST_ASSERT_TRUE(out.find(K) == std::string::npos); TEST_ASSERT_TRUE(d["push2.userSet"]); TEST_ASSERT_FALSE(d["push1.userSet"]); TEST_ASSERT_TRUE(d["push.tokenSet"]);
    bad(R"({"push.token":"short"})", "push.token");
    bad(R"({"push3.user":"abcdefghijklmnopqrstuvwxyz012!"})", "push3.user");
    bad(R"({"push1.device":"my phone"})", "push1.device");
    TEST_ASSERT_TRUE((bool)apply(s, R"({"push1.gapS":4})")); TEST_ASSERT_TRUE((bool)apply(s, R"({"push4.on":true})"));
}
// Blobs of version 2.0 end here. Moving this offset would corrupt stored settings.
void blob_layout() {
    TEST_ASSERT_EQUAL((offsetof(Settings, meshChName) + sizeof(Settings::meshChName) + 3) & ~(size_t)3, offsetof(Settings, pushToken));
    TEST_ASSERT_EQUAL(128, sizeof(PushAccount));
    Settings s = base(); TEST_ASSERT_FALSE((bool)apply(s, R"({"push2.updates":false,"push2.gapS":5})")); TEST_ASSERT_TRUE(s.push[0].updates); TEST_ASSERT_FALSE(s.push[1].updates);
}
int main() {
    UNITY_BEGIN();
    RUN_TEST(defaults_valid); RUN_TEST(secrets_never_exposed); RUN_TEST(roundtrip); RUN_TEST(patch_ok);
    RUN_TEST(tls_and_mesh_exclusive);
    RUN_TEST(secret_null_deletes); RUN_TEST(patch_rejects); RUN_TEST(cross_rules); RUN_TEST(mesh_names);
    RUN_TEST(push_accounts); RUN_TEST(blob_layout);
    return UNITY_END();
}
