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
    needSync_ = true;
    drained_ = haveResult_ = haveMsg_ = false;
    resolved_ = false;
    best_ = 0;
    cfg_.channelName[sizeof cfg_.channelName - 1] = 0;
    cfg_.contactName[sizeof cfg_.contactName - 1] = 0;
    if (cfg_.channelName[0]) cfg_.channel = 0;
    lastSync_ = nowMs;
    nodeTime_ = nodeTimeMs_ = lastTs_ = 0;
}

// The handshake is done: find the target.
void Session::lookup() {
    if (cfg_.target == Target::Channel) st_ = State::GetChannel;
    else if (cfg_.contactName[0]) st_ = State::GetContacts;
    else go();
}

// Final outcome of a text.
void Session::sent(Failure f) {
    if (finished()) return;
    if (!cfg_.listen) {
        if (f == Failure::None) st_ = State::Done; else fail(f);
        return;
    }
    haveResult_ = true;
    result_ = f;
    toListen();
}

bool Session::sendText(const char* text, uint32_t epoch, uint32_t now) {
    if (st_ != State::Listen || !text) return false;
    size_t n = strnlen(text, MAX_CHANNEL_TEXT);
    memcpy(cfg_.text, text, n);
    cfg_.text[n] = 0;
    textLen_ = n;
    ts_ = epoch ? epoch : nodeTime_ + (now - nodeTimeMs_) / 1000;
    if (ts_ <= lastTs_) ts_ = lastTs_ + 1;   // receivers drop repeated times
    lastTs_ = ts_;
    attempt_ = 0;
    nAcks_ = 0;
    t0_ = now;
    haveResult_ = false;
    st_ = State::Send;
    return true;
}
bool Session::takeResult(Failure& f) {
    if (!haveResult_) return false;
    haveResult_ = false;
    f = result_;
    return true;
}
bool Session::takeMessage(Parsed& m) {
    if (!haveMsg_) return false;
    haveMsg_ = false;
    m = msg_;
    return true;
}

bool Session::ackKnown(uint32_t a) const {
    for (uint8_t i = 0; i < nAcks_; i++) if (acks_[i] == a) return true;
    return false;
}

Session::Act Session::poll(uint32_t now, uint8_t* frame, size_t& len) {
    len = 0;
    if (finished() || st_ == State::Idle) return Act::None;

    const bool idle = st_ == State::Listen || st_ == State::WaitSync;   // no overall deadline
    if (!idle && !before(now, t0_ + cfg_.totalMs)) {
        if (st_ == State::WaitAck) sent(Failure::NoAck); else fail(Failure::Deadline);
        return Act::None;
    }
    // step timeouts
    switch (st_) {
        case State::WaitConnect: case State::WaitSecure: case State::WaitDiscover:
        case State::WaitQuery: case State::WaitSelf: case State::WaitTime:
        case State::WaitChannel: case State::WaitContacts: case State::WaitSend: case State::WaitSync:
            if (!before(now, stepEnd_)) {
                fail(st_ == State::WaitConnect ? Failure::Connect
                     : st_ == State::WaitSecure ? Failure::Pair
                     : st_ == State::WaitDiscover ? Failure::Discover : Failure::Timeout);
                return Act::None;
            }
            break;
        case State::WaitAck:
            if (!before(now, stepEnd_)) {
                if (attempt_ >= cfg_.maxAttempts) { sent(Failure::NoAck); return Act::None; }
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
        case State::GetContacts:
            len = encGetContacts(frame, MAX_FRAME);
            t0_ = now;   // a long list must not use up the time for the message
            waitFor(State::WaitContacts, now, cfg_.contactsMs); return Act::Write;
        case State::Listen:
            if (!needSync_ && now - lastSync_ < cfg_.pollMs) return Act::None;
            needSync_ = false;
            lastSync_ = now;
            len = encSyncNext(frame, MAX_FRAME);
            waitFor(State::WaitSync, now, cfg_.replyMs); return Act::Write;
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
        if (cfg_.target == Target::Contact && ackKnown(p.ack) &&
            (!cfg_.listen || st_ == State::Send || st_ == State::WaitSend || st_ == State::WaitAck)) sent(Failure::None);
        return;
    }
    if (p.code == PUSH_MSG_WAITING) needSync_ = true;
    if (p.kind == Kind::Push) return;   // advert, msg waiting, ...: not for us

    switch (st_) {
        case State::WaitQuery:
            if (p.kind == Kind::DeviceInfo) st_ = State::AppStart;
            else if (p.kind == Kind::Err) fail(Failure::Protocol); else junk();
            break;
        case State::WaitSelf:
            if (p.kind == Kind::SelfInfo) {
                if (ts_ == 0) st_ = State::GetTime;
                else lookup();
            } else if (p.kind == Kind::Err) fail(Failure::Protocol); else junk();
            break;
        case State::WaitTime:
            if (p.kind == Kind::Time) {
                ts_ = nodeTime_ = p.time;
                nodeTimeMs_ = now;
                lookup();
            } else if (p.kind == Kind::Err) fail(Failure::Protocol); else junk();
            break;
        case State::WaitChannel:
            if (p.kind == Kind::ChannelInfo) {
                if (p.chIdx != cfg_.channel) junk();
                else if (!cfg_.channelName[0] || nameMatch(p.chName, cfg_.channelName)) go();
                else if (cfg_.channel >= 39) fail(Failure::NoChannel);
                else { cfg_.channel++; st_ = State::GetChannel; }
            }
            else if (p.kind == Kind::Err) fail(p.err == ERR_NOT_FOUND ? Failure::NoChannel : Failure::Protocol);
            else junk();
            break;
        case State::WaitContacts:
            // The node sends the whole list; the reply to the next command comes after it.
            if (p.kind == Kind::Contact) {
                int m = p.advType == 1 ? nameMatch(p.nodeName, cfg_.contactName) : 0;
                if (m > best_) { best_ = m; memcpy(cfg_.pub, p.from, sizeof cfg_.pub); }
            } else if (p.kind == Kind::ContactsEnd) {
                t0_ = now;
                if (best_) go(); else fail(Failure::NoContact);
            } else if (p.kind == Kind::Err) fail(Failure::Protocol);
            else if (p.kind != Kind::ContactsStart) junk();
            break;
        case State::WaitSend:
            if (cfg_.target == Target::Channel) {
                if (p.kind == Kind::Ok) sent(Failure::None);
                else if (p.kind == Kind::Err) sent(p.err == ERR_NOT_FOUND ? Failure::NoChannel : Failure::Protocol);
                else junk();
            } else {
                if (p.kind == Kind::Sent) {
                    if (nAcks_ < sizeof acks_ / sizeof acks_[0]) acks_[nAcks_++] = p.ack;
                    uint32_t wait = p.timeoutMs < 2000 ? 2000 : p.timeoutMs > 15000 ? 15000 : p.timeoutMs;
                    waitFor(State::WaitAck, now, wait);
                } else if (p.kind == Kind::Err) {
                    sent(p.err == ERR_NOT_FOUND ? Failure::NoContact : Failure::Protocol);
                } else junk();
            }
            break;
        case State::Listen: break;       // late reply, harmless
        case State::WaitSync:
            // One reply per request: a message, something we do not know, or the end.
            if (p.kind == Kind::NoMoreMessages) drained_ = true;
            else {
                if (p.kind == Kind::ContactMsg || p.kind == Kind::ChannelMsg) { msg_ = p; haveMsg_ = true; }
                needSync_ = p.kind != Kind::Err;
            }
            toListen();
            break;
        default:
            junk();   // e.g. late reply while waiting for an ack
            break;
    }
}

}  // namespace mcp
