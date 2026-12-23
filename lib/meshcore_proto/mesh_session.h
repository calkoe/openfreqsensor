// One delivery session as a pure state machine. The driver performs the
// action poll() returns and reports the outcome through the on*() functions.
// Time is passed in (ms), the machine never blocks.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "meshcore_proto.h"

namespace mcp {

enum class Target : uint8_t { Channel, Contact };
enum class Failure : uint8_t {
    None, Connect, Pair, Discover, Protocol, Timeout, NoChannel, NoContact, NoAck, Disconnected, Deadline,
};

struct SessionCfg {
    Target target = Target::Channel;
    uint8_t channel = 0;
    uint8_t pub[PUBKEY_PREFIX] = {0};
    // Names, looked up on the node after the handshake. Empty: channel / pub are used.
    char channelName[33] = "";
    char contactName[33] = "";
    char appName[24] = "OpenFreqSensor";
    char text[MAX_CHANNEL_TEXT + 1] = "";
    uint32_t epoch = 0;          // current Unix time if known, 0: ask the node
    uint32_t totalMs = 45000;
    uint32_t connectMs = 12000, secureMs = 15000, discoverMs = 8000, replyMs = 5000;
    uint32_t contactsMs = 40000;   // whole list; the driver may leave out names that do not match
    // Listening: after the handshake the session stays open, fetches the messages of
    // the node and sends texts on request (sendText). `text` is not used.
    bool listen = false;
    uint32_t pollMs = 60000;     // fetch at least this often, also proves that the link works
    uint8_t maxAttempts = 3;     // contact: sends with the same timestamp
};

class Session {
public:
    enum class Act : uint8_t { None, Connect, Secure, Discover, Write };
    enum class State : uint8_t {
        Idle, Connect, WaitConnect, Secure, WaitSecure, Discover, WaitDiscover,
        Query, WaitQuery, AppStart, WaitSelf, GetTime, WaitTime, GetChannel, WaitChannel,
        GetContacts, WaitContacts,
        Send, WaitSend, WaitAck, Listen, WaitSync, Done, Failed,
    };

    void start(const SessionCfg& cfg, uint32_t nowMs);
    // Next action to perform; for Act::Write the frame is in frame[0..len).
    // frame must hold MAX_FRAME bytes. Also checks all deadlines.
    Act poll(uint32_t nowMs, uint8_t* frame, size_t& len);

    void onConnected(bool ok);
    void onSecured(bool ok);
    void onDiscovered(bool ok);
    void onFrame(const uint8_t* data, size_t len, uint32_t nowMs);
    void onLinkLost();

    // ---- listening only
    bool ready() const { return st_ == State::Listen; }
    bool listening() const { return st_ >= State::Send && st_ <= State::WaitSync; }
    // All messages that were waiting at the start have been fetched.
    bool drained() const { return drained_; }
    // Unix time (epoch) or 0 to use the clock of the node. False if not ready().
    bool sendText(const char* text, uint32_t epoch, uint32_t nowMs);
    // Outcome of the last sendText(), once. A lost link ends the session instead.
    bool takeResult(Failure& f);
    // Message fetched by the last onFrame(), once.
    bool takeMessage(Parsed& m);

    // Target in use; a name is resolved once resolved() is true.
    bool resolved() const { return resolved_; }
    uint8_t channel() const { return cfg_.channel; }
    const uint8_t* pub() const { return cfg_.pub; }

    bool finished() const { return st_ == State::Done || st_ == State::Failed; }
    bool ok() const { return st_ == State::Done; }
    Failure failure() const { return fail_; }
    State state() const { return st_; }
    uint8_t attempts() const { return attempt_; }   // direct sends issued so far
    uint32_t timestamp() const { return ts_; }
    uint32_t ignored() const { return junk_; }      // frames that did not fit the state

private:
    void fail(Failure f) { if (!finished()) { st_ = State::Failed; fail_ = f; } }
    void sent(Failure f);
    void lookup();
    void go() { resolved_ = true; st_ = cfg_.listen ? State::Listen : State::Send; }
    void toListen() { st_ = State::Listen; junk_ = 0; }
    void waitFor(State s, uint32_t nowMs, uint32_t ms) { st_ = s; stepEnd_ = nowMs + ms; }
    bool ackKnown(uint32_t a) const;
    void junk() { if (++junk_ > 24) fail(Failure::Protocol); }

    SessionCfg cfg_;
    size_t textLen_ = 0;
    State st_ = State::Idle;
    Failure fail_ = Failure::None;
    uint32_t t0_ = 0, stepEnd_ = 0, ts_ = 0, junk_ = 0;
    uint8_t attempt_ = 0;
    uint32_t acks_[8] = {0};
    uint8_t nAcks_ = 0;
    bool needSync_ = false, drained_ = false, haveResult_ = false, haveMsg_ = false;
    Failure result_ = Failure::None;
    bool resolved_ = false;
    int best_ = 0;               // quality of the contact found so far, see nameMatch()
    Parsed msg_;
    uint32_t lastSync_ = 0, nodeTime_ = 0, nodeTimeMs_ = 0, lastTs_ = 0;
};

}  // namespace mcp
