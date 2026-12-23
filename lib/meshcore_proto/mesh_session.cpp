#include "mesh_session.h"
#include <string.h>

namespace mcp {

static bool before(uint32_t now, uint32_t end) { return (int32_t)(end - now) > 0; }

void Session::start(const SessionCfg& cfg, uint32_t nowMs) {
    cfg_ = cfg;
    cfg_.text[MAX_CHANNEL_TEXT] = 0;
    cfg_.appName[sizeof cfg_.appName - 1] = 0;
    textLen_ = strlen(cfg_.text);
    if (cfg_.maxAttempts == 0) cfg_.maxAttempts = 1;
    st_ = State::Connect;
    fail_ = Failure::None;
    t0_ = nowMs;
    stepEnd_ = 0;
    ts_ = cfg_.epoch;
    attempt_ = 0;
    nAcks_ = 0;
    junk_ = 0;
}

bool Session::ackKnown(uint32_t a) const {
    for (uint8_t i = 0; i < nAcks_; i++) if (acks_[i] == a) return true;
    return false;
}

Session::Act Session::poll(uint32_t now, uint8_t* frame, size_t& len) {
    len = 0;
    if (finished() || st_ == State::Idle) return Act::None;

    if (!before(now, t0_ + cfg_.totalMs)) {
        fail(st_ == State::WaitAck ? Failure::NoAck : Failure::Deadline);
        return Act::None;
    }
    // step timeouts
    switch (st_) {
        case State::WaitConnect: case State::WaitSecure: case State::WaitDiscover:
        case State::WaitQuery: case State::WaitSelf: case State::WaitTime:
        case State::WaitChannel: case State::WaitSend:
            if (!before(now, stepEnd_)) {
                fail(st_ == State::WaitConnect ? Failure::Connect
                     : st_ == State::WaitSecure ? Failure::Pair
                     : st_ == State::WaitDiscover ? Failure::Discover : Failure::Timeout);
                return Act::None;
            }
            break;
        case State::WaitAck:
            if (!before(now, stepEnd_)) {
                if (attempt_ >= cfg_.maxAttempts) { fail(Failure::NoAck); return Act::None; }
                st_ = State::Send;    // same timestamp, next attempt number
            }
            break;
        default: break;
    }

    switch (st_) {
        case State::Connect:  waitFor(State::WaitConnect, now, cfg_.connectMs); return Act::Connect;
        case State::Secure:   waitFor(State::WaitSecure, now, cfg_.secureMs); return Act::Secure;
        case State::Discover: waitFor(State::WaitDiscover, now, cfg_.discoverMs); return Act::Discover;
        case State::Query:
            len = encDeviceQuery(frame, MAX_FRAME);
            waitFor(State::WaitQuery, now, cfg_.replyMs); return Act::Write;
        case State::AppStart:
            len = encAppStart(frame, MAX_FRAME, cfg_.appName);
            waitFor(State::WaitSelf, now, cfg_.replyMs); return Act::Write;
        case State::GetTime:
            len = encGetTime(frame, MAX_FRAME);
            waitFor(State::WaitTime, now, cfg_.replyMs); return Act::Write;
        case State::GetChannel:
            len = encGetChannel(frame, MAX_FRAME, cfg_.channel);
            waitFor(State::WaitChannel, now, cfg_.replyMs); return Act::Write;
        case State::Send:
            if (cfg_.target == Target::Channel)
                len = encChannelText(frame, MAX_FRAME, cfg_.channel, ts_, cfg_.text, textLen_);
            else
                len = encDirectText(frame, MAX_FRAME, attempt_, ts_, cfg_.pub, cfg_.text, textLen_);
            if (len == 0) { fail(Failure::Protocol); return Act::None; }
            if (cfg_.target == Target::Contact) attempt_++;
            waitFor(State::WaitSend, now, cfg_.replyMs); return Act::Write;
        default: return Act::None;
    }
}

void Session::onConnected(bool ok) {
    if (st_ != State::WaitConnect) return;
    if (ok) st_ = State::Secure; else fail(Failure::Connect);
}
void Session::onSecured(bool ok) {
    if (st_ != State::WaitSecure) return;
    if (ok) st_ = State::Discover; else fail(Failure::Pair);
}
void Session::onDiscovered(bool ok) {
    if (st_ != State::WaitDiscover) return;
    if (ok) st_ = State::Query; else fail(Failure::Discover);
}
void Session::onLinkLost() {
    if (!finished() && st_ != State::Idle) fail(Failure::Disconnected);
}

void Session::onFrame(const uint8_t* data, size_t len, uint32_t now) {
    if (finished() || st_ == State::Idle) return;
    Parsed p;
    if (!decode(data, len, p)) { junk(); return; }

    // A delivery confirmation counts in every state after the first send.
    if (p.kind == Kind::SendConfirmed) {
        if (cfg_.target == Target::Contact && ackKnown(p.ack)) st_ = State::Done;
        return;
    }
    if (p.kind == Kind::Push) return;   // advert, msg waiting, ...: not for us

    switch (st_) {
        case State::WaitQuery:
            if (p.kind == Kind::DeviceInfo) st_ = State::AppStart;
            else if (p.kind == Kind::Err) fail(Failure::Protocol); else junk();
            break;
        case State::WaitSelf:
            if (p.kind == Kind::SelfInfo) {
                if (ts_ == 0) st_ = State::GetTime;
                else st_ = cfg_.target == Target::Channel ? State::GetChannel : State::Send;
            } else if (p.kind == Kind::Err) fail(Failure::Protocol); else junk();
            break;
        case State::WaitTime:
            if (p.kind == Kind::Time) {
                ts_ = p.time;
                st_ = cfg_.target == Target::Channel ? State::GetChannel : State::Send;
            } else if (p.kind == Kind::Err) fail(Failure::Protocol); else junk();
            break;
        case State::WaitChannel:
            if (p.kind == Kind::ChannelInfo) { if (p.chIdx == cfg_.channel) st_ = State::Send; else junk(); }
            else if (p.kind == Kind::Err) fail(p.err == ERR_NOT_FOUND ? Failure::NoChannel : Failure::Protocol);
            else junk();
            break;
        case State::WaitSend:
            if (cfg_.target == Target::Channel) {
                if (p.kind == Kind::Ok) st_ = State::Done;
                else if (p.kind == Kind::Err) fail(p.err == ERR_NOT_FOUND ? Failure::NoChannel : Failure::Protocol);
                else junk();
            } else {
                if (p.kind == Kind::Sent) {
                    if (nAcks_ < sizeof acks_ / sizeof acks_[0]) acks_[nAcks_++] = p.ack;
                    uint32_t wait = p.timeoutMs < 2000 ? 2000 : p.timeoutMs > 15000 ? 15000 : p.timeoutMs;
                    waitFor(State::WaitAck, now, wait);
                } else if (p.kind == Kind::Err) {
                    fail(p.err == ERR_NOT_FOUND ? Failure::NoContact : Failure::Protocol);
                } else junk();
            }
            break;
        default:
            junk();   // e.g. late reply while waiting for an ack
            break;
    }
}

}  // namespace mcp
