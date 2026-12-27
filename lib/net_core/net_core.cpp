#include "net_core.h"
#include <string.h>

namespace netcore {

uint32_t Machine::rnd() {
    rng_ ^= rng_ << 13; rng_ ^= rng_ >> 17; rng_ ^= rng_ << 5;
    return rng_;
}

uint32_t Machine::jitter(uint32_t ms) {  // 80..120 %
    return (uint32_t)((uint64_t)ms * (80 + rnd() % 41) / 100);
}

uint32_t Machine::backoffMs(uint32_t idx) {
    static const uint32_t t[] = {2000, 5000, 10000, 30000, 60000};
    return jitter(t[idx < 4 ? idx : 4]);
}

void Machine::push(Act a, uint8_t ch, bool trial) {
    if (npend_ < sizeof(pend_) / sizeof(pend_[0])) pend_[npend_++] = Action{a, ch, trial};
}

State Machine::state() const {
    if (phase_ == Phase::Online) return State::Online;
    if (phase_ == Phase::Idle && trial_ != Trial::Running) return State::Unconfigured;
    return fallback_ ? State::Fallback : State::Connecting;
}

void Machine::toWait(uint32_t now, uint32_t delay) {
    phase_ = Phase::Wait;
    nextAt_ = now + (delay < SETTLE_MS ? SETTLE_MS : delay);
}

void Machine::markOffline(uint32_t now) {
    fallback_ = false;
    fallbackAt_ = now + cfg_.apDelayS * 1000u;
    failIdx_ = misses_ = 0;
    visFail_ = false;
}

void Machine::goOffline(uint32_t now) {
    markOffline(now);
    apSuppressed_ = false;  // a new outage
    toWait(now, jitter(2000));
}

void Machine::start(uint32_t now, const Config& c) {
    cfg_ = c;
    lastClientAt_ = now;
    apRetryAt_ = now;
    holdUntil_ = now;
    markOffline(now);
    if (cfg_.configured) toWait(now, 0);
    else { phase_ = Phase::Idle; autoAp_ = true; }
}

void Machine::setConfig(uint32_t now, const Config& c) {
    bool delayChanged = c.apDelayS != cfg_.apDelayS;
    cfg_ = c;
    if (!c.configured) {
        autoAp_ = true;
        if (phase_ != Phase::Idle && trial_ != Trial::Running) {
            push(Act::Disconnect);
            phase_ = Phase::Idle;
        }
    } else if (phase_ == Phase::Idle) {
        markOffline(now);
        toWait(now, 0);
        force_ = true;
    }
    if (!c.apAuto) {
        fallback_ = false;
        if (c.configured) autoAp_ = false;
    } else if (delayChanged && phase_ != Phase::Online) {
        fallbackAt_ = now + c.apDelayS * 1000u;  // simple: measured from the change
    }
}

void Machine::reconfigure(uint32_t now) {
    if (!cfg_.configured || trial_ == Trial::Running) return;
    if (phase_ != Phase::Idle && phase_ != Phase::Wait) push(Act::Disconnect);
    markOffline(now);
    toWait(now, 0);
    force_ = true;
}

void Machine::restartAp(uint32_t) { restartAp_ = true; }

void Machine::connectNow(uint32_t now) {
    if (phase_ == Phase::Wait) { nextAt_ = now; force_ = true; }
}

void Machine::setAp(uint32_t now, bool on) {
    if (on) {
        manualAp_ = true; apSuppressed_ = false; lastClientAt_ = now;
        manualEnds_ = phase_ != Phase::Online;   // switched on for want of WiFi: ends with it
    } else {
        manualAp_ = false;
        autoAp_ = false;
        if (cfg_.configured) apSuppressed_ = true;
    }
}

void Machine::startTrial(uint32_t now) {
    if (phase_ == Phase::Scan || phase_ == Phase::Connect || phase_ == Phase::Dhcp || phase_ == Phase::Online)
        push(Act::Disconnect);
    if (phase_ == Phase::Online) markOffline(now);
    trial_ = Trial::Running;
    trialEnd_ = now + TRIAL_MS;
    if (!cfg_.configured || cfg_.apAuto) { autoAp_ = true; apSuppressed_ = false; }
    failIdx_ = misses_ = 0;
    visFail_ = false;
    toWait(now, 0);
    force_ = true;
}

void Machine::endTrial(uint32_t now) {  // failed
    trial_ = Trial::Failed;
    holdUntil_ = now + AP_TRIAL_MS;
    if (phase_ == Phase::Scan || phase_ == Phase::Connect || phase_ == Phase::Dhcp) push(Act::Disconnect);
    failIdx_ = 0;
    visFail_ = false;
    if (cfg_.configured) { toWait(now, 0); force_ = true; }
    else phase_ = Phase::Idle;
}

void Machine::fail(uint32_t now, uint8_t reason, bool disconnect) {
    lastReason_ = reason;
    if (reason != R_NO_AP && reason != R_SCAN_MISS) {
        if (!visFail_) { visFail_ = true; visFailSince_ = now; }
        visFailReason_ = reason;
    } else {
        visFail_ = false;
    }
    if (disconnect) push(Act::Disconnect);
    if (trial_ == Trial::Running &&
        (reason == R_AUTH_FAIL || reason == R_HANDSHAKE || reason == R_HANDSHAKE_TO)) {
        endTrial(now);
        return;
    }
    uint32_t delay = backoffMs(failIdx_);
    if (apOn_ && delay > scanInterval()) delay = scanInterval();
    toWait(now, delay);
    if (failIdx_ < 100) failIdx_++;
}

// ---- events -------------------------------------------------------------

void Machine::onConnected(uint32_t now, uint8_t channel) {
    if (channel) lastChannel_ = channel;
    if (phase_ == Phase::Connect || phase_ == Phase::Wait || phase_ == Phase::Scan) {
        // also accepted in Wait/Scan: the core retries by itself in some cases
        phase_ = Phase::Dhcp;
        deadlineAt_ = now + DHCP_MS;
    }
}

void Machine::onDisconnected(uint32_t now, uint8_t reason) {
    discCount_++;
    lastReason_ = reason;
    switch (phase_) {
        case Phase::Connect:
            if (reason == R_ASSOC_LEAVE && elapsed(now, connectAt_) < IGNORE_LEAVE_MS) return;  // stale
            fail(now, reason, true);
            break;
        case Phase::Dhcp:
            fail(now, reason, true);
            break;
        case Phase::Online:
            goOffline(now);
            break;
        default:
            break;  // Idle / Wait / Scan: our own disconnect or a retry of the core
    }
}

void Machine::onGotIp(uint32_t now) {
    if (phase_ == Phase::Idle) return;
    bool wasOnline = phase_ == Phase::Online;
    phase_ = Phase::Online;
    if (wasOnline) return;
    failIdx_ = misses_ = 0;
    visFail_ = false;
    fallback_ = false;
    apSuppressed_ = false;
    force_ = false;
    onlineAt_ = now;
    if (manualAp_ && manualEnds_) { manualAp_ = false; autoAp_ = true; }
    if (trial_ == Trial::Running) {
        trial_ = Trial::Ok;
        holdUntil_ = now + AP_TRIAL_MS;  // the browser on the AP should see the result
        cfg_.configured = true;
        push(Act::SaveTrial, 0, true);
    }
}

void Machine::onLostIp(uint32_t now) {
    if (phase_ != Phase::Online) return;
    markOffline(now);
    apSuppressed_ = false;
    phase_ = Phase::Dhcp;
    deadlineAt_ = now + DHCP_MS;
}

void Machine::onApClients(uint32_t now, uint8_t n) {
    apClients_ = n;
    if (n) lastClientAt_ = now;
}

void Machine::onScanDone(uint32_t now, bool found, uint8_t channel) {
    if (phase_ != Phase::Scan) return;
    if (found) {
        if (channel) lastChannel_ = channel;
        push(Act::Connect, channel, trial_ == Trial::Running);
        phase_ = Phase::Connect;
        connectAt_ = now;
        deadlineAt_ = now + ATTEMPT_MS;
        if (!visFail_) { visFail_ = true; visFailSince_ = now; visFailReason_ = R_TIMEOUT; }
    } else {
        misses_++;
        fail(now, R_SCAN_MISS, false);
    }
}

void Machine::onApFailed(uint32_t now) {
    apOn_ = false;
    apRetryAt_ = now + AP_RETRY_MS;
}

void Machine::onDriverRestarted(uint32_t now) {
    restarts_++;
    apOn_ = false;
    apRetryAt_ = now;
    failIdx_ = 0;
    visFailSince_ = now;
    if (phase_ == Phase::Online) markOffline(now);
    if (cfg_.configured || trial_ == Trial::Running) toWait(now, 1000);
    else phase_ = Phase::Idle;
}

// ---- timers -------------------------------------------------------------

size_t Machine::step(uint32_t now, Action* out, size_t max) {
    // trial limit
    if (trial_ == Trial::Running && reached(now, trialEnd_)) endTrial(now);

    // entering the fallback
    if (!fallback_ && cfg_.configured && cfg_.apAuto && phase_ != Phase::Idle && phase_ != Phase::Online &&
        reached(now, fallbackAt_)) {
        fallback_ = true;
        if (!apSuppressed_) autoAp_ = true;
    }

    // Old stamps would look like the future after 2^31 ms (24.8 days).
    if (reached(now, apRetryAt_)) apRetryAt_ = now;
    if (reached(now, holdUntil_)) holdUntil_ = now;

    // access point lifetime
    if (apClients_) lastClientAt_ = now;
    if (manualAp_ && !apClients_ && elapsed(now, lastClientAt_) >= MANUAL_IDLE_MS) manualAp_ = false;
    // WiFi is back: the access point goes, also with somebody on it.
    if (autoAp_ && cfg_.configured && phase_ == Phase::Online && elapsed(now, onlineAt_) >= AP_ONLINE_GRACE_MS && reached(now, holdUntil_))
        autoAp_ = false;
    if (restartAp_) {
        restartAp_ = false;
        if (apOn_) { push(Act::StopAp); apOn_ = false; }
    }
    bool want = apWanted();
    if (want && !apOn_) {
        if (reached(now, apRetryAt_)) { push(Act::StartAp, lastChannel_); apOn_ = true; }
    } else if (!want && apOn_) {
        push(Act::StopAp);
        apOn_ = false;
    }

    // driver restart: failures although the SSID is visible
    if (visFail_ && phase_ != Phase::Online && trial_ != Trial::Running &&
        visFailReason_ != R_AUTH_FAIL && elapsed(now, visFailSince_) >= restartAfter()) {
        visFailSince_ = now;
        push(Act::RestartDriver);
    }

    // phases
    switch (phase_) {
        case Phase::Wait:
            if (reached(now, nextAt_)) {
                bool scan = apOn_;
                const bool t = trial_ == Trial::Running;   // somebody is waiting: no pauses
                if (scan && !force_ && !t && haveScanned_ && elapsed(now, lastScanAt_) < scanInterval()) {
                    nextAt_ = now + (scanInterval() - elapsed(now, lastScanAt_));
                } else {
                    force_ = false;
                    const bool blind = misses_ >= (t ? 1 : BLIND_EVERY - 1);
                    if (blind) misses_ = 0;
                    if (scan) { lastScanAt_ = now; haveScanned_ = true; }
                    if (scan && !blind) {
                        push(Act::Scan, 0, t);
                        phase_ = Phase::Scan;
                        deadlineAt_ = now + SCAN_MS;
                    } else {
                        push(Act::Connect, 0, t);
                        phase_ = Phase::Connect;
                        connectAt_ = now;
                        deadlineAt_ = now + ATTEMPT_MS;
                    }
                }
            }
            break;
        case Phase::Scan:
            if (reached(now, deadlineAt_)) { misses_++; fail(now, R_SCAN_MISS, false); }
            break;
        case Phase::Connect:
            if (reached(now, deadlineAt_)) fail(now, R_TIMEOUT, true);
            break;
        case Phase::Dhcp:
            if (reached(now, deadlineAt_)) fail(now, R_DHCP, true);
            break;
        default:
            break;
    }

    size_t n = npend_ < max ? npend_ : max;
    memcpy(out, pend_, n * sizeof(Action));
    memmove(pend_, pend_ + n, (npend_ - n) * sizeof(Action));
    npend_ -= n;
    return n;
}

bool Machine::nextWake(uint32_t now, uint32_t& inMs) const {
    bool has = false;
    uint32_t best = 0;
    auto consider = [&](uint32_t t) {
        int32_t d = (int32_t)(t - now);
        uint32_t u = d < 0 ? 0 : (uint32_t)d;
        if (!has || u < best) best = u;
        has = true;
    };
    if (npend_) consider(now);
    switch (phase_) {
        case Phase::Wait: consider(nextAt_); break;
        case Phase::Scan: case Phase::Connect: case Phase::Dhcp: consider(deadlineAt_); break;
        default: break;
    }
    if (!fallback_ && cfg_.configured && cfg_.apAuto && phase_ != Phase::Idle && phase_ != Phase::Online)
        consider(fallbackAt_);
    if (trial_ == Trial::Running) consider(trialEnd_);
    if (apWanted() && !apOn_) consider(apRetryAt_);
    if (manualAp_ && !apClients_) consider(lastClientAt_ + MANUAL_IDLE_MS);
    if (autoAp_ && cfg_.configured && phase_ == Phase::Online) {
        uint32_t g = onlineAt_ + AP_ONLINE_GRACE_MS;
        consider((int32_t)(holdUntil_ - g) > 0 ? holdUntil_ : g);
    }
    if (visFail_ && phase_ != Phase::Online && trial_ != Trial::Running && visFailReason_ != R_AUTH_FAIL)
        consider(visFailSince_ + restartAfter());
    inMs = best;
    return has;
}

// ---- log limiter ----------------------------------------------------------

uint32_t RepeatLimiter::add(uint16_t key, uint32_t now) {
    for (auto& e : e_) {
        if (e.used && e.key == key) {
            e.count++;
            if (now - e.since >= win_) {
                uint32_t c = e.count;
                e.count = 0;
                e.since = now;
                return c;
            }
            return 0;
        }
    }
    E& e = e_[next_];
    next_ = (next_ + 1) % (sizeof(e_) / sizeof(e_[0]));
    e = E{key, true, 0, now};
    return 1;
}

}  // namespace netcore
