// WiFi decision logic as a pure state machine (no Arduino, host-testable).
// Inputs: time (ms, wrap-safe), driver events, commands, a small settings
// summary. Outputs: Action list that src/net_manager.cpp executes.
// Contract: the machine never assumes an action succeeded; it only believes events.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace netcore {

enum class Phase : uint8_t { Idle, Wait, Scan, Connect, Dhcp, Online };
// Same order as NetState in app_state.h.
enum class State : uint8_t { Unconfigured, Connecting, Online, Fallback };
// Same order as net::TrialState.
enum class Trial : uint8_t { None, Running, Ok, Failed };
enum class Act : uint8_t {
    Connect,        // channel 0 = any, otherwise channel found by the scan; trial: use trial credentials
    Disconnect,     // esp_wifi_disconnect(), cancels connects/retries of the core
    Scan,           // directed scan for the SSID (trial: trial SSID), async
    StartAp,        // channel = last known STA channel (0 = unknown)
    StopAp,
    RestartDriver,  // WiFi off/on; the executor then calls onDriverRestarted()
    SaveTrial,      // persist trial credentials (after GOT_IP)
};
struct Action { Act act; uint8_t channel; bool trial; };

// wifi_err_reason_t values used here, plus synthetic reasons (>= 240).
enum : uint8_t {
    R_ASSOC_LEAVE = 8, R_HANDSHAKE = 15, R_NO_AP = 201, R_AUTH_FAIL = 202, R_HANDSHAKE_TO = 204,
    R_TIMEOUT = 240,    // connect attempt without any event
    R_DHCP = 241,       // associated, no IP
    R_SCAN_MISS = 242,  // SSID not seen in the directed scan
    R_LINK_CHECK = 243, // executor found the link gone without an event
    R_DRIVER = 244,     // driver call returned an error
};

constexpr uint32_t ATTEMPT_MS = 20000;
constexpr uint32_t DHCP_MS = 15000;
constexpr uint32_t SCAN_MS = 15000;
constexpr uint32_t SETTLE_MS = 300;          // pause after Disconnect before the next Connect
constexpr uint32_t TRIAL_MS = 60000;
constexpr uint32_t RESTART_MS = 10u * 60000; // failures with visible SSID before the driver restart
constexpr uint32_t SCAN_FREE_MS = 30000;     // fallback scan interval without AP clients
constexpr uint32_t SCAN_CLIENT_MS = 60000;   // with AP clients, every scan interrupts them briefly
constexpr uint32_t BLIND_EVERY = 5;          // every 5th attempt connects without a scan, in case the scan misses the network
constexpr uint32_t AP_TRIAL_MS = 120000;     // AP stays this long after a trial, the browser on it shows the result
constexpr uint32_t AP_ONLINE_GRACE_MS = 5000;
constexpr uint32_t MANUAL_IDLE_MS = 30u * 60000;
constexpr uint32_t AP_RETRY_MS = 5000;
constexpr uint32_t IGNORE_LEAVE_MS = 1500;
constexpr size_t MAX_ACTIONS = 8;

struct Config {
    bool configured = false;
    bool apAuto = true;        // ap.mode == auto
    uint32_t apDelayS = 120;
};

class Machine {
public:
    explicit Machine(uint32_t seed = 1) : rng_(seed ? seed : 1) {}

    void start(uint32_t now, const Config& c);
    void setConfig(uint32_t now, const Config& c);  // idempotent
    void reconfigure(uint32_t now);                 // ssid/pass changed
    void restartAp(uint32_t now);                   // AP name/password changed
    void connectNow(uint32_t now);
    void setAp(uint32_t now, bool on);
    void startTrial(uint32_t now);

    void onConnected(uint32_t now, uint8_t channel);
    void onDisconnected(uint32_t now, uint8_t reason);
    void onGotIp(uint32_t now);
    void onLostIp(uint32_t now);
    void onApClients(uint32_t now, uint8_t n);
    void onScanDone(uint32_t now, bool found, uint8_t channel);
    void onApFailed(uint32_t now);
    void onDriverRestarted(uint32_t now);

    // Runs due timers, returns the actions to execute (at most `max`).
    size_t step(uint32_t now, Action* out, size_t max);
    // Time until the next deadline; false = purely event driven (Idle / Online).
    bool nextWake(uint32_t now, uint32_t& inMs) const;

    Phase phase() const { return phase_; }
    State state() const;
    Trial trial() const { return trial_; }
    bool apOn() const { return apOn_; }
    bool staUp() const { return phase_ == Phase::Online; }
    uint8_t lastReason() const { return lastReason_; }
    uint32_t disconnects() const { return discCount_; }
    uint32_t driverRestarts() const { return restarts_; }
    uint8_t lastChannel() const { return lastChannel_; }
    bool scanFirst() const { return apOn_; }

    uint32_t backoffMs(uint32_t idx);  // with jitter, public for tests

private:
    static bool reached(uint32_t now, uint32_t t) { return (int32_t)(now - t) >= 0; }
    static uint32_t elapsed(uint32_t now, uint32_t t) { return now - t; }
    uint32_t rnd();
    uint32_t jitter(uint32_t ms);
    void push(Act a, uint8_t ch = 0, bool trial = false);
    void toWait(uint32_t now, uint32_t delay);
    void markOffline(uint32_t now);
    void goOffline(uint32_t now);
    void fail(uint32_t now, uint8_t reason, bool disconnect);
    void endTrial(uint32_t now);
    // With somebody on the AP the restart waits longer: it throws them out.
    uint32_t restartAfter() const { return apClients_ ? 3 * RESTART_MS : RESTART_MS; }
    uint32_t scanInterval() const { return apClients_ ? SCAN_CLIENT_MS : SCAN_FREE_MS; }
    bool apWanted() const { return (!cfg_.configured && phase_ != Phase::Online) || manualAp_ || autoAp_; }

    Config cfg_;
    Phase phase_ = Phase::Idle;
    Trial trial_ = Trial::None;
    uint32_t rng_;

    uint32_t nextAt_ = 0, deadlineAt_ = 0, connectAt_ = 0, lastScanAt_ = 0;
    uint32_t fallbackAt_ = 0, onlineAt_ = 0, apRetryAt_ = 0;
    uint32_t lastClientAt_ = 0, trialEnd_ = 0, visFailSince_ = 0, holdUntil_ = 0;
    uint32_t failIdx_ = 0, misses_ = 0, discCount_ = 0, restarts_ = 0;
    uint8_t lastChannel_ = 0, lastReason_ = 0, apClients_ = 0, visFailReason_ = 0;
    bool fallback_ = false, haveScanned_ = false, force_ = false, visFail_ = false;
    bool apOn_ = false, manualAp_ = false, autoAp_ = false, manualEnds_ = false, apSuppressed_ = false, restartAp_ = false;

    Action pend_[MAX_ACTIONS * 2];
    size_t npend_ = 0;
};

// Log rate limiter: first occurrence of a key is reported at once, later ones are
// counted and summarised after the window. add() returns how many occurrences
// should be logged now (0 = stay quiet, 1 = first, n = summary).
class RepeatLimiter {
public:
    explicit RepeatLimiter(uint32_t windowMs = 600000) : win_(windowMs) {}
    uint32_t add(uint16_t key, uint32_t now);
private:
    struct E { uint16_t key; bool used; uint32_t count; uint32_t since; };
    E e_[12] = {};
    size_t next_ = 0;
    uint32_t win_;
};

}  // namespace netcore
