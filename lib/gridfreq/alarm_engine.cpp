#include "gridfreq.h"
#include <math.h>

namespace gridfreq {

namespace {
enum { SIG = 0, ROC = 1, DEV = 2 };
constexpr int32_t NO_SIGNAL_MS = 500;
constexpr int32_t ARM_MS = 1000;
constexpr int32_t SIGNAL_CLEAR_MS = 1000;
constexpr int32_t DEV_CLEAR_MS = 5000;
constexpr int32_t ROCOF_CLEAR_MS = 2000;
constexpr int ROCOF_COUNT = 5;
constexpr float ROCOF_CLEAR_FACTOR = 0.6f;
}  // namespace

AlarmEngine::AlarmEngine() {}

void AlarmEngine::configure(const ofs::Limits& l) { lim_ = l; }

const ofs::AlarmEvent* AlarmEngine::current() const {
    const ofs::AlarmEvent* best = nullptr;
    for (int i = 0; i < 3; i++) {
        const ofs::AlarmEvent& e = ev_[i];
        if (!e.active) continue;
        if (!best || e.sev > best->sev || (e.sev == best->sev && e.id > best->id)) best = &e;
    }
    return best;
}

int AlarmEngine::disarm(uint32_t upS, ofs::AlarmTransition* out, int max) {
    int n = 0;
    for (ofs::AlarmEvent& a : ev_) {
        if (!a.active) continue;
        a.active = false;
        a.endUp = upS;
        if (n < max) { out[n].kind = ofs::Transition::Cleared; out[n].event = a; n++; }
    }
    armed_ = haveT_ = false;
    noSigMs_ = validMs_ = 0;
    devAcc_[0] = devAcc_[1] = devAcc_[2] = 0;
    devClr_ = rocofClr_ = 0;
    rocofCount_ = rocofSign_ = 0;
    return n;
}

int AlarmEngine::update(const ofs::Estimate& e, uint32_t upS, ofs::AlarmTransition* out, int max) {
    int n = 0;
    auto emit = [&](ofs::Transition k, const ofs::AlarmEvent& ev) {
        if (n < max) { out[n].kind = k; out[n].event = ev; n++; }
    };
    auto raise = [&](int slot, ofs::AlarmType t, ofs::Severity s, float hz, float rocof) {
        ofs::AlarmEvent& a = ev_[slot];
        a = ofs::AlarmEvent();
        a.id = nextId_++;
        a.type = t;
        a.sev = s;
        a.startUp = upS;
        a.peakHz = hz;
        a.peakRocof = rocof;
        a.active = true;
        emit(ofs::Transition::Raised, a);
    };
    auto clear = [&](int slot) {
        ofs::AlarmEvent& a = ev_[slot];
        if (!a.active) return;
        a.active = false;
        a.endUp = upS;
        emit(ofs::Transition::Cleared, a);
    };

    // Time base: samples at the actual rate. Gaps count as elapsed time. Only
    // differences are converted, so a refined rate never makes the time jump.
    int64_t ds = haveT_ ? (int64_t)(e.sampleIndex - lastIndex_) : 0;
    if (ds < 0) ds = 0;
    lastIndex_ = e.sampleIndex;
    int64_t t = lastT_ + (int64_t)((float)ds * 1000.0f / fs_ + 0.5f);
    int32_t dt = 0;
    if (haveT_) {
        int64_t d = t - lastT_;
        dt = d < 0 ? 0 : (d > 250 ? 250 : (int32_t)d);
    }
    haveT_ = true;
    lastT_ = t;

    const bool valid = e.flags & ofs::EST_VALID;
    const bool gap = e.flags & ofs::EST_GAP;
    const bool suspect = e.flags & ofs::EST_SUSPECT;
    const bool noSig = !valid && !gap && e.amplitude < lim_.minAmp;

    // ---- Signal
    if (noSig) {
        noSigMs_ += dt;
        validMs_ = 0;
    } else if (valid) {
        noSigMs_ = 0;
        validMs_ += dt;
        if (validMs_ >= ARM_MS) armed_ = true;
    } else {
        noSigMs_ = 0;  // refilling after a gap or a returning signal
    }
    {
        ofs::AlarmEvent& s = ev_[SIG];
        if (!s.active && armed_ && noSigMs_ >= NO_SIGNAL_MS) {
            raise(SIG, ofs::AlarmType::Signal, ofs::Severity::Level1, 0, 0);
            // frequency and rocof are meaningless without a signal
            clear(ROC);
            clear(DEV);
            rocofCount_ = rocofSign_ = 0;
            devAcc_[0] = devAcc_[1] = devAcc_[2] = 0;
            devClr_ = rocofClr_ = 0;
        } else if (s.active && validMs_ >= SIGNAL_CLEAR_MS) {
            clear(SIG);
        }
    }

    // ---- Deviation and Rocof need a complete, gap free measurement
    if (!valid || gap || !armed_) {
        rocofCount_ = 0;
        return n;
    }
    const float f = e.fFast;
    const float dev = fabsf(f - ofs::NOMINAL_HZ);

    // Deviation. Suspect estimates neither advance nor reset the timers.
    if (!suspect) {
        const float thr[3] = {lim_.alert, lim_.level1, lim_.level2};
        const ofs::Severity sevOf[3] = {ofs::Severity::Alert, ofs::Severity::Level1, ofs::Severity::Level2};
        int reached = -1;
        for (int i = 0; i < 3; i++) {
            if (dev >= thr[i]) {
                devAcc_[i] += dt;
                if (devAcc_[i] >= (int32_t)lim_.holdMs) reached = i;
            } else {
                devAcc_[i] = 0;
            }
        }
        ofs::AlarmEvent& d = ev_[DEV];
        if (!d.active) {
            if (reached >= 0) {
                raise(DEV, ofs::AlarmType::Deviation, sevOf[reached], f, e.rocof);
                devClr_ = 0;
            }
        } else {
            if (reached >= 0 && sevOf[reached] > d.sev) {
                d.sev = sevOf[reached];
                if (dev > fabsf(d.peakHz - ofs::NOMINAL_HZ)) d.peakHz = f;
                emit(ofs::Transition::Escalated, d);
            }
            if (dev > fabsf(d.peakHz - ofs::NOMINAL_HZ)) d.peakHz = f;
            if (dev < lim_.alert - lim_.hyst) {
                devClr_ += dt;
                if (devClr_ >= DEV_CLEAR_MS) {
                    clear(DEV);
                    devAcc_[0] = devAcc_[1] = devAcc_[2] = 0;
                    devClr_ = 0;
                }
            } else {
                devClr_ = 0;
            }
        }
    }

    // Rocof: the sign must stay the same for 5 estimates. Phase steps (lost
    // samples, vector shifts) are removed in the estimator (FreqEstimator
    // flags them as EST_GAP and restarts its windows), so the residual is
    // deliberately not used as a veto here: real ramp onsets reach 0.05 rad.
    {
        const float mag = fabsf(e.rocof);
        const int sign = e.rocof > 0 ? 1 : -1;
        ofs::AlarmEvent& r = ev_[ROC];
        if (mag >= lim_.rocof) {
            if (sign == rocofSign_) rocofCount_++;
            else { rocofSign_ = sign; rocofCount_ = 1; }
        } else {
            rocofCount_ = 0;
        }
        if (!r.active) {
            if (rocofCount_ >= ROCOF_COUNT) {
                raise(ROC, ofs::AlarmType::Rocof, ofs::Severity::Level1, f, e.rocof);
                rocofClr_ = 0;
            }
        } else {
            if (mag > fabsf(r.peakRocof)) r.peakRocof = e.rocof;
            if (dev > fabsf(r.peakHz - ofs::NOMINAL_HZ)) r.peakHz = f;
            if (mag < lim_.rocof * ROCOF_CLEAR_FACTOR) {
                rocofClr_ += dt;
                if (rocofClr_ >= ROCOF_CLEAR_MS) { clear(ROC); rocofClr_ = 0; rocofCount_ = 0; }
            } else {
                rocofClr_ = 0;
            }
        }
    }
    return n;
}

}  // namespace gridfreq
