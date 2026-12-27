// Executes the actions of the pure WiFi state machine (lib/net_core).
// Rules: only this task touches the WiFi API; WiFi events are only queued;
// nothing here derives decisions from WiFi.status().
#include "net_manager.h"
#include <WiFi.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <esp_wifi.h>
#include <esp_netif.h>
#include <esp_sntp.h>
#include <stdarg.h>
#include <string.h>
#include <time.h>
#include "app_state.h"
#include "board.h"
#include "config_store.h"
#include "mesh_link.h"
#include "net_core.h"
#include "syslog.h"

// The Arduino core allows the driver 32 + 32 dynamic buffers of 1.6 KB. A short burst
// could then eat the whole heap. Linked with --wrap=esp_wifi_init.
extern "C" esp_err_t __real_esp_wifi_init(const wifi_init_config_t* c);
extern "C" esp_err_t __wrap_esp_wifi_init(const wifi_init_config_t* c) {
    wifi_init_config_t m = *c;
    m.dynamic_rx_buf_num = 10;
    m.dynamic_tx_buf_num = 10;
    if (mesh_link::active()) {   // Bluetooth leaves less; the static ones are only taken under load as well
        m.dynamic_rx_buf_num = 6;
        m.static_rx_buf_num = 4;
        m.static_tx_buf_num = 4;
        m.rx_ba_win = 4;
    }
    return __real_esp_wifi_init(&m);
}

namespace net {
namespace {

using netcore::Act;
using netcore::Action;

// ---- shared with other tasks -----------------------------------------------
enum : uint32_t { CMD_AP_ON = 1, CMD_AP_OFF = 2, CMD_NEWPASS = 4, CMD_NOW = 8, CMD_SCAN = 16, CMD_TRIAL = 32 };
volatile uint32_t g_cmds = 0;
volatile TrialState g_trial = TrialState::None;
volatile bool g_trialPending = false;  // requested, not yet seen by the net task
volatile ScanState g_scanState = ScanState::Idle;
volatile bool g_bleWanted = false;
volatile bool g_ntpSynced = false;
portMUX_TYPE g_mux = portMUX_INITIALIZER_UNLOCKED;
char g_trialSsid[33], g_trialPass[65];
ScanEntry g_scan[24];
size_t g_scanCount = 0;

void postCmd(uint32_t c) { __atomic_fetch_or(&g_cmds, c, __ATOMIC_SEQ_CST); }

// ---- task state ---------------------------------------------------------------
enum : uint8_t { EV_CONNECTED, EV_DISCONNECTED, EV_GOTIP, EV_LOSTIP };
struct NetEv { uint8_t type, a; };
QueueHandle_t g_q = nullptr;

netcore::Machine core(1);
netcore::RepeatLimiter limiter(600000);
DNSServer dns;
config::Ref cur;     // settings in use by the net task
bool ownWifi = false;  // the net task itself saved new credentials and already uses them
NetStatus st;
char ntpHost[65];    // lwip keeps the pointer
char hostName[32];

enum class ScanKind : uint8_t { None, Directed, User };
ScanKind scanKind = ScanKind::None;
bool directedPending = false, userPending = false;
bool directedTrial = false;
uint32_t scanStartedAt = 0, userRequestedAt = 0;

bool apRunning = false;
bool dnsRunning = false;
bool mdnsRunning = false;
bool prevUp = false, firstOnline = true;
uint32_t lastGen = 0, lastLinkCheck = 0, lastPublish = 0, lastClientPoll = 0, lastNtp = 0;
uint8_t apClients = 0;
netcore::State lastState = netcore::State::Unconfigured;

const char* reasonName(uint8_t r) {
    switch (r) {
        case 1: return "UNSPECIFIED";
        case 2: return "AUTH_EXPIRE";
        case 3: return "AUTH_LEAVE";
        case 4: return "ASSOC_EXPIRE";
        case 8: return "ASSOC_LEAVE";
        case 15: return "4WAY_TIMEOUT";
        case 200: return "BEACON_TIMEOUT";
        case 201: return "NO_AP_FOUND";
        case 202: return "AUTH_FAIL";
        case 203: return "ASSOC_FAIL";
        case 204: return "HANDSHAKE_TIMEOUT";
        case 205: return "CONNECTION_FAIL";
        case netcore::R_TIMEOUT: return "TIMEOUT";
        case netcore::R_DHCP: return "NO_IP";
        case netcore::R_SCAN_MISS: return "SSID_NOT_SEEN";
        case netcore::R_LINK_CHECK: return "LINK_LOST";
        case netcore::R_DRIVER: return "DRIVER_ERROR";
        default: return "?";
    }
}

// Rate limited logging: first occurrence at once, then a summary per window.
void logRl(uint16_t key, syslog::Level lvl, const char* fmt, ...) __attribute__((format(printf, 3, 4)));
void logRl(uint16_t key, syslog::Level lvl, const char* fmt, ...) {
    uint32_t n = limiter.add(key, millis());
    if (!n) return;
    char buf[100];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n > 1) syslog::write(lvl, "net", "%s (%ux in 10 min)", buf, (unsigned)n);
    else syslog::write(lvl, "net", "%s", buf);
}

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

void applyHostname() {
    sanitizeHost(cur->devName, hostName, sizeof hostName);
    WiFi.setHostname(hostName);
    esp_netif_t* n = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (n) esp_netif_set_hostname(n, hostName);
}

void applyPowerSave() {
    // The Bluetooth controller, once started, runs until the next restart, and the
    // WiFi driver aborts if modem sleep is switched off meanwhile.
    static bool bleStarted = cur->meshOn;
    g_bleWanted = cur->meshOn || bleStarted;
    WiFi.setSleep(g_bleWanted ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE);
}

void ntpSynced(struct timeval*) { g_ntpSynced = true; }

void startNtp() {
    strlcpy(ntpHost, cur->ntp, sizeof ntpHost);
    sntp_set_time_sync_notification_cb(ntpSynced);
    configTzTime(cur->tz, ntpHost);
    lastNtp = millis();
}

void ipToStr(const IPAddress& ip, char* out, size_t cap) {
    snprintf(out, cap, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
}

netcore::Config coreConfig() {
    netcore::Config c;
    c.configured = cur->wifiSsid[0] != 0;
    c.apAuto = cur->apMode == (uint8_t)ApMode::Auto;
    c.apDelayS = cur->apDelayS;
    return c;
}

void onWifiEvent(arduino_event_id_t id, arduino_event_info_t info) {
    NetEv e{0, 0};
    switch (id) {
        case ARDUINO_EVENT_WIFI_STA_CONNECTED: e = {EV_CONNECTED, info.wifi_sta_connected.channel}; break;
        case ARDUINO_EVENT_WIFI_STA_DISCONNECTED: {
            uint8_t r = info.wifi_sta_disconnected.reason;
            e = {EV_DISCONNECTED, r ? r : (uint8_t)1};
            break;
        }
        case ARDUINO_EVENT_WIFI_STA_GOT_IP: e = {EV_GOTIP, 0}; break;
        case ARDUINO_EVENT_WIFI_STA_LOST_IP: e = {EV_LOSTIP, 0}; break;
        default: return;
    }
    if (g_q) xQueueSend(g_q, &e, 0);  // callback only enqueues; a lost event heals via timeouts
}

// ---- action execution --------------------------------------------------------------
void ensureApPass() {
    if (strlen(cur->apPass) >= 8) return;
    auto s = config::edit();
    if (!s) return;
    config::newApPassword(s->apPass, app::ui.get().lcdPresent);
    if (config::save(*s)) cur = config::current();
}

void startAp(uint8_t channel, uint32_t now) {
    ensureApPass();
    IPAddress ip(192, 168, 4, 1);
    bool ok = WiFi.softAPConfig(ip, ip, IPAddress(255, 255, 255, 0)) &&
              WiFi.softAP(cur->devName, cur->apPass, channel ? channel : 1, 0, 4);
    if (!ok) {
        LOGW("net", "Access point could not be started");
        core.onApFailed(now);
        return;
    }
    dns.setErrorReplyCode(DNSReplyCode::NoError);
    dnsRunning = dns.start(53, "*", ip);
    apRunning = true;
    logRl(0x310, syslog::Level::Info, "Access point on");
}

void stopAp() {
    if (dnsRunning) { dns.stop(); dnsRunning = false; }
    WiFi.softAPdisconnect(false);
    WiFi.enableAP(false);
    apRunning = false;
    apClients = 0;
    logRl(0x311, syslog::Level::Info, "Access point off");
}

// The core gives a scan up after 20 x the time per channel. Next to our own access point
// it takes longer than that, and the network would count as missing although it is there.
constexpr uint32_t SCAN_LIMIT_MS = 12000;
struct ScanLimit : WiFiScanClass { static void set(uint32_t ms) { _scanTimeout = ms; } };

void startDirectedScan(bool trial, uint32_t now) {
    const char* ssid = trial ? g_trialSsid : cur->wifiSsid;
    directedTrial = trial;
    int16_t r = WiFi.scanNetworks(true, true, false, 120, 0, ssid);
    ScanLimit::set(SCAN_LIMIT_MS);
    if (r == WIFI_SCAN_FAILED) {
        logRl(0x321, syslog::Level::Warn, "WiFi scan could not be started");
        core.onScanDone(now, false, 0);
        return;
    }
    scanKind = ScanKind::Directed;
    scanStartedAt = now;
}

void doConnect(const Action& a, uint32_t now) {
    char ssid[33], pass[65];
    if (a.trial) {
        portENTER_CRITICAL(&g_mux);
        strlcpy(ssid, g_trialSsid, sizeof ssid);
        strlcpy(pass, g_trialPass, sizeof pass);
        portEXIT_CRITICAL(&g_mux);
    } else {
        strlcpy(ssid, cur->wifiSsid, sizeof ssid);
        strlcpy(pass, cur->wifiPass, sizeof pass);
    }
    WiFi.setMinSecurity(pass[0] ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN);
    wl_status_t r = WiFi.begin(ssid, pass[0] ? pass : nullptr, a.channel);
    if (r == WL_CONNECT_FAILED) {
        logRl(0x320, syslog::Level::Warn, "WiFi.begin failed");
        core.onDisconnected(now, netcore::R_DRIVER);
    }
}

void initDriver() {
    WiFi.persistent(false);
    WiFi.setAutoReconnect(false);
    WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
    WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
    applyHostname();
    WiFi.mode(WIFI_STA);
    applyPowerSave();
}

void driverOff() {
    if (dnsRunning) { dns.stop(); dnsRunning = false; }
    if (mdnsRunning) { MDNS.end(); mdnsRunning = false; }
    scanKind = ScanKind::None;
    directedPending = false;
    WiFi.scanDelete();
    WiFi.disconnect(true, false);
    WiFi.mode(WIFI_OFF);
    vTaskDelay(pdMS_TO_TICKS(500));
    xQueueReset(g_q);
    apRunning = false;
    apClients = 0;
}

void restartDriver(uint32_t now) {
    LOGW("net", "Restarting the WiFi driver");
    driverOff();
    initDriver();
    core.onDriverRestarted(now);
}

void saveTrial() {
    char ssid[33], pass[65];
    portENTER_CRITICAL(&g_mux);
    strlcpy(ssid, g_trialSsid, sizeof ssid);
    strlcpy(pass, g_trialPass, sizeof pass);
    portEXIT_CRITICAL(&g_mux);
    auto s = config::edit();
    if (s) {
        strlcpy(s->wifiSsid, ssid, sizeof s->wifiSsid);
        strlcpy(s->wifiPass, pass, sizeof s->wifiPass);
    }
    if (s && config::save(*s)) { ownWifi = config::generation() != lastGen; LOGI("net", "New WiFi credentials saved"); }
    else LOGE("net", "WiFi credentials could not be saved");
}

void execute(const Action& a, uint32_t now) {
    switch (a.act) {
        case Act::Connect: doConnect(a, now); break;
        case Act::Disconnect: WiFi.disconnect(false, false); break;
        case Act::Scan:
            if (scanKind == ScanKind::User) { directedPending = true; directedTrial = a.trial; }
            else startDirectedScan(a.trial, now);
            break;
        case Act::StartAp: startAp(a.channel, now); break;
        case Act::StopAp: stopAp(); break;
        case Act::RestartDriver: restartDriver(now); break;
        case Act::SaveTrial: saveTrial(); break;
    }
}

// ---- scans --------------------------------------------------------------------------
void finishUserScan(int16_t n) {
    portENTER_CRITICAL(&g_mux);
    g_scanCount = 0;
    portEXIT_CRITICAL(&g_mux);
    ScanEntry tmp[24];
    size_t cnt = 0;
    for (int i = 0; i < n && cnt < 24; i++) {
        String s = WiFi.SSID(i);
        if (!s.length()) continue;
        int dup = -1;
        for (size_t k = 0; k < cnt; k++) if (s.equals(tmp[k].ssid)) { dup = (int)k; break; }
        int8_t rssi = WiFi.RSSI(i);
        if (dup >= 0) {
            if (rssi > tmp[dup].rssi) { tmp[dup].rssi = rssi; tmp[dup].channel = WiFi.channel(i); }
            continue;
        }
        strlcpy(tmp[cnt].ssid, s.c_str(), sizeof tmp[cnt].ssid);
        tmp[cnt].rssi = rssi;
        tmp[cnt].channel = WiFi.channel(i);
        tmp[cnt].open = WiFi.encryptionType(i) == WIFI_AUTH_OPEN;
        cnt++;
    }
    for (size_t i = 1; i < cnt; i++)  // sort by signal, strongest first
        for (size_t j = i; j > 0 && tmp[j].rssi > tmp[j - 1].rssi; j--) { ScanEntry t = tmp[j]; tmp[j] = tmp[j - 1]; tmp[j - 1] = t; }
    portENTER_CRITICAL(&g_mux);
    memcpy(g_scan, tmp, cnt * sizeof(ScanEntry));
    g_scanCount = cnt;
    portEXIT_CRITICAL(&g_mux);
    g_scanState = ScanState::Done;
}

void pollScan(uint32_t now) {
    if (scanKind != ScanKind::None) {
        int16_t n = WiFi.scanComplete();
        bool timeout = (uint32_t)(now - scanStartedAt) > SCAN_LIMIT_MS;
        if (n == WIFI_SCAN_RUNNING && !timeout) return;
        if (n < 0) {
            esp_wifi_scan_stop();
            logRl(0x322, syslog::Level::Warn, "WiFi scan without a result");
        }
        ScanKind k = scanKind;
        scanKind = ScanKind::None;
        if (k == ScanKind::Directed) {
            bool found = false;
            uint8_t ch = 0;
            int best = -1000;
            const char* want = directedTrial ? g_trialSsid : cur->wifiSsid;
            for (int i = 0; i < n; i++) {
                if (WiFi.RSSI(i) > best && WiFi.SSID(i).equals(want)) {
                    best = WiFi.RSSI(i);
                    ch = WiFi.channel(i);
                    found = true;
                }
            }
            WiFi.scanDelete();
            core.onScanDone(now, found, ch);
        } else {
            finishUserScan(n > 0 ? n : 0);
            WiFi.scanDelete();
        }
    }
    if (scanKind == ScanKind::None && directedPending) {
        directedPending = false;
        startDirectedScan(directedTrial, now);
    }
    if (scanKind == ScanKind::None && userPending) {
        netcore::Phase p = core.phase();
        if (p == netcore::Phase::Idle || p == netcore::Phase::Online || p == netcore::Phase::Wait) {
            userPending = false;
            if (WiFi.scanNetworks(true, false, false, 300) == WIFI_SCAN_FAILED) g_scanState = ScanState::Done;
            else { ScanLimit::set(SCAN_LIMIT_MS); scanKind = ScanKind::User; scanStartedAt = now; }
        } else if ((uint32_t)(now - userRequestedAt) > 25000) {
            userPending = false;
            portENTER_CRITICAL(&g_mux); g_scanCount = 0; portEXIT_CRITICAL(&g_mux);
            g_scanState = ScanState::Done;
        }
    }
}

// ---- settings -----------------------------------------------------------------------
void applySettings(uint32_t now, bool first) {
    config::Ref fresh = config::current();
    if (first) { cur = fresh; return; }
    bool wifiCh = !ownWifi && (strcmp(fresh->wifiSsid, cur->wifiSsid) || strcmp(fresh->wifiPass, cur->wifiPass));
    ownWifi = false;
    bool nameCh = strcmp(fresh->devName, cur->devName);
    bool apCh = nameCh || strcmp(fresh->apPass, cur->apPass);
    bool timeCh = strcmp(fresh->tz, cur->tz) || strcmp(fresh->ntp, cur->ntp);
    bool psCh = fresh->meshOn != cur->meshOn;
    cur = fresh;
    core.setConfig(now, coreConfig());
    if (nameCh) applyHostname();
    if (psCh) applyPowerSave();
    if (wifiCh || nameCh) core.reconfigure(now);
    if (apCh) core.restartAp(now);
    if (timeCh) { setenv("TZ", cur->tz, 1); tzset(); if (core.staUp()) startNtp(); }
    LOGI("net", "Settings applied%s%s", wifiCh ? " (WiFi)" : "", apCh ? " (AP)" : "");
}

// ---- status -------------------------------------------------------------------------
void onOnline(uint32_t now) {
    st.staSinceUp = app::upS();
    if (!firstOnline) st.reconnects++;
    firstOnline = false;
    if (mdnsRunning) MDNS.end();
    mdnsRunning = MDNS.begin(hostName);
    if (mdnsRunning) MDNS.addService("http", "tcp", 80);
    if (!g_ntpSynced && !st.timeSynced) startNtp();
    (void)now;
    char ip[16];
    ipToStr(WiFi.localIP(), ip, sizeof ip);
    logRl(0x301, syslog::Level::Info, "Online, IP %s, channel %u", ip, (unsigned)core.lastChannel());
}

void publish(uint32_t now, bool force) {
    NetStatus n = st;
    n.state = (NetState)core.state();
    n.staUp = core.staUp();
    n.apUp = apRunning;
    n.apClients = apClients;
    n.lastReason = core.lastReason();
    strlcpy(n.ssid, cur->wifiSsid, sizeof n.ssid);
    strlcpy(n.apSsid, apRunning ? cur->devName : "", sizeof n.apSsid);
    strlcpy(n.apIp, apRunning ? "192.168.4.1" : "", sizeof n.apIp);
    if (n.staUp) ipToStr(WiFi.localIP(), n.ip, sizeof n.ip);
    else n.ip[0] = 0;
    if (!n.staUp) n.rssi = 0;
    if (force || memcmp(&n, &st, sizeof n) != 0 || (uint32_t)(now - lastPublish) >= 5000) {
        st = n;
        app::net.set(st);
        lastPublish = now;
    }
}

void handleCommands(uint32_t now) {
    uint32_t c = __atomic_exchange_n(&g_cmds, 0, __ATOMIC_SEQ_CST);
    if (!c) return;
    if (c & CMD_AP_ON) core.setAp(now, true);
    else if (c & CMD_AP_OFF) core.setAp(now, false);
    if (c & CMD_NEWPASS) {
        auto s = config::edit();
        if (s) config::newApPassword(s->apPass, app::ui.get().lcdPresent);
        if (s && config::save(*s)) LOGI("net", "New AP password generated");   // generation change restarts the AP
    }
    if (c & CMD_NOW) core.connectNow(now);
    if (c & CMD_SCAN) { if (!userPending && scanKind != ScanKind::User) { userPending = true; userRequestedAt = now; } }
    if (c & CMD_TRIAL) { core.startTrial(now); g_trialPending = false; }
}

// Radio off until the sensor is activated again. mqtt gets time to say goodbye.
void runStandby() {
    for (int i = 0; i < 50 && app::standby() && app::mqtt.get().connected; i++) { app::beat(TaskId::Net); vTaskDelay(pdMS_TO_TICKS(100)); }
    LOGI("net", "Sensor in standby, WiFi off");
    driverOff();
    NetStatus off = st;
    off.staUp = off.apUp = false;
    off.state = cur->wifiSsid[0] ? NetState::Connecting : NetState::Unconfigured;
    off.apClients = 0; off.rssi = 0; off.ip[0] = off.apIp[0] = off.apSsid[0] = 0;
    app::net.set(off);
    while (app::standby()) { app::beat(TaskId::Net); vTaskDelay(pdMS_TO_TICKS(100)); }
    LOGI("net", "Sensor active again");
    limiter = netcore::RepeatLimiter(600000);
    initDriver();
    prevUp = false;
    core.onDriverRestarted(millis());
    lastPublish = millis() - 5000;
}

void netTask(void*) {
    uint32_t now = millis();
    lastGen = config::generation();
    applySettings(now, true);
    setenv("TZ", cur->tz, 1);
    tzset();
    initDriver();
    core.start(now, coreConfig());
    LOGI("net", "Network started (%s)", cur->wifiSsid[0] ? "WiFi configured" : "no WiFi configured");

    for (;;) {
        // Sleep until the next deadline, an event, or a poll interval.
        uint32_t wait = 1000, w = 0;
        if (core.nextWake(now, w) && w < wait) wait = w;
        if (apRunning && wait > 20) wait = 20;
        else if ((scanKind != ScanKind::None || userPending || directedPending) && wait > 100) wait = 100;
        if (wait < 5) wait = 5;
        NetEv e;
        if (xQueueReceive(g_q, &e, pdMS_TO_TICKS(wait)) == pdTRUE) {
            do {
                now = millis();
                switch (e.type) {
                    case EV_CONNECTED: core.onConnected(now, e.a); break;
                    case EV_DISCONNECTED:
                        core.onDisconnected(now, e.a);
                        logRl(0x100 + e.a, syslog::Level::Warn, "WiFi disconnected: %s (%u)", reasonName(e.a), (unsigned)e.a);
                        break;
                    case EV_GOTIP: core.onGotIp(now); break;
                    case EV_LOSTIP: core.onLostIp(now); break;
                }
            } while (xQueueReceive(g_q, &e, 0) == pdTRUE);
        }
        now = millis();
        if (app::standby()) { runStandby(); now = millis(); }

        if (config::generation() != lastGen) { lastGen = config::generation(); applySettings(now, false); }
        handleCommands(now);

        if (apRunning && dnsRunning) dns.processNextRequest();
        if (apRunning && (uint32_t)(now - lastClientPoll) >= 250) {
            lastClientPoll = now;
            uint8_t n = WiFi.softAPgetStationNum();
            if (n != apClients) { apClients = n; core.onApClients(now, n); }
        } else if (!apRunning && apClients) {
            apClients = 0;
            core.onApClients(now, 0);
        }
        pollScan(now);

        // Link check without WiFi.status(): the driver knows whether it has an AP.
        if (core.staUp() && (uint32_t)(now - lastLinkCheck) >= 5000) {
            lastLinkCheck = now;
            wifi_ap_record_t ap;
            if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) st.rssi = ap.rssi;
            else {
                core.onDisconnected(now, netcore::R_LINK_CHECK);
                logRl(0x100 + netcore::R_LINK_CHECK, syslog::Level::Warn, "WiFi connection lost without an event");
            }
        }

        Action acts[netcore::MAX_ACTIONS];
        size_t n = core.step(now, acts, netcore::MAX_ACTIONS);
        for (size_t i = 0; i < n; i++) execute(acts[i], now);

        bool up = core.staUp();
        if (up && !prevUp) onOnline(now);
        if (!up && prevUp) { if (mdnsRunning) { MDNS.end(); mdnsRunning = false; } }
        prevUp = up;
        netcore::State s = core.state();
        if (s != lastState) {
            lastState = s;
            if (s == netcore::State::Fallback) logRl(0x303, syslog::Level::Warn, "No WiFi: fallback to access point");
            else if (s == netcore::State::Connecting) logRl(0x302, syslog::Level::Info, "Connecting to WiFi");
        }
        if (!g_trialPending) g_trial = (TrialState)core.trial();

        if (g_ntpSynced) {
            g_ntpSynced = false;
            st.timeSynced = true;
            app::setClockSynced();
            logRl(0x304, syslog::Level::Info, "Time synchronised");
        } else if (up && !st.timeSynced && (uint32_t)(now - lastNtp) >= 60000) {
            startNtp();  // retry: lwip backs off for a long time after a failed first request
        }

        publish(now, false);
        app::beat(TaskId::Net);
    }
}

}  // namespace

// ---- public API ---------------------------------------------------------------------
void begin() {
    g_q = xQueueCreate(16, sizeof(NetEv));
    core = netcore::Machine(esp_random());
    WiFi.onEvent(onWifiEvent);
    TaskHandle_t h = nullptr;
    xTaskCreatePinnedToCore(netTask, "net", 6144, nullptr, board::PRIO_NET, &h, 0);
    app::registerTask(TaskId::Net, h);
}

void setAp(bool on) {
    if (on) { __atomic_fetch_and(&g_cmds, ~(uint32_t)CMD_AP_OFF, __ATOMIC_SEQ_CST); postCmd(CMD_AP_ON); }
    else { __atomic_fetch_and(&g_cmds, ~(uint32_t)CMD_AP_ON, __ATOMIC_SEQ_CST); postCmd(CMD_AP_OFF); }
}
void newApPassword() { postCmd(CMD_NEWPASS); }
void connectNow() { postCmd(CMD_NOW); }
void startScan() {
    g_scanState = ScanState::Running;
    postCmd(CMD_SCAN);
}

bool tryCredentials(const char* ssid, const char* pass) {
    if (!ssid || !ssid[0] || strlen(ssid) > 32) return false;
    if (!pass) pass = "";
    if (strlen(pass) > 64) return false;
    bool ok = false;
    portENTER_CRITICAL(&g_mux);
    if (g_trial != TrialState::Running) {
        strlcpy(g_trialSsid, ssid, sizeof g_trialSsid);
        strlcpy(g_trialPass, pass, sizeof g_trialPass);
        g_trial = TrialState::Running;
        g_trialPending = true;
        ok = true;
    }
    portEXIT_CRITICAL(&g_mux);
    if (ok) postCmd(CMD_TRIAL);
    return ok;
}
TrialState trialState() { return g_trial; }
ScanState scanState() { return g_scanState; }

size_t scanResults(ScanEntry* out, size_t max) {
    portENTER_CRITICAL(&g_mux);
    size_t n = g_scanCount < max ? g_scanCount : max;
    memcpy(out, g_scan, n * sizeof(ScanEntry));
    portEXIT_CRITICAL(&g_mux);
    return n;
}

bool bleWanted() { return g_bleWanted; }

}  // namespace net
