#include "gridfreq.h"
#include <math.h>
#include <string.h>

namespace gridfreq {

namespace {
constexpr double PI = 3.14159265358979323846;
constexpr double TWO_PI = 2.0 * PI;
constexpr double SUSPECT_RES = 0.03;       // rad
constexpr uint32_t SUSPECT_HOLD_HOPS = 20; // 1 s
constexpr double STEP_FLOOR = 0.04;        // rad, minimum phase discontinuity
constexpr double STEP_SIGMAS = 7.0;
constexpr double STEP_EMA = 1.0 / 2048.0;

inline double wrap(double a) {
    while (a > PI) a -= TWO_PI;
    while (a <= -PI) a += TWO_PI;
    return a;
}
}  // namespace

FreqEstimator::FreqEstimator() {
    for (int n = 0; n < 400; n++) {
        double a = TWO_PI * n / 400.0;
        cosT_[n] = (int16_t)lround(4096.0 * cos(a));
        sinT_[n] = (int16_t)lround(4096.0 * sin(a));
    }
    for (int k = 0; k < 4; k++) {
        int32_t c = 0, s = 0;
        for (int n = 100 * k; n < 100 * (k + 1); n++) { c += cosT_[n]; s += sinT_[n]; }
        cc_[k] = c;
        cs_[k] = s;
    }
    hannSum_ = 0;
    for (int k = 0; k < WIN; k++) {
        hann_[k] = 0.5 - 0.5 * cos(TWO_PI * (k + 0.5) / WIN);
        hannSum_ += hann_[k];
    }
    restart(0);
}

void FreqEstimator::restart(uint64_t sampleIndex) {
    sampleIndex_ = sampleIndex;
    idx_ = (uint16_t)(sampleIndex % 400);
    blockPos_ = 0;
    skip_ = (uint16_t)((BLOCK - sampleIndex % BLOCK) % BLOCK);
    accI_ = accQ_ = accS_ = 0;
    memset(bi_, 0, sizeof(bi_));
    memset(bq_, 0, sizeof(bq_));
    head_ = 0;
    memset(raw4_, 0, sizeof(raw4_));
    raw4pos_ = 0;
    blocksSeen_ = 0;
    dcInit_ = false;
    dc_ = 2048.0;
    amp4_ = 0;
    for (double& v : u_) v = 0;
    gate_ = false;
    gap_ = false;
    holdoff_ = 0;
    tEma_ = 1e-4;
    thr_ = 0.07;
    hopCount_ = 0;
    heldFast_ = heldDisp_ = heldRocof_ = 0;
    dispInit_ = false;
    qh_ = qn_ = 0;
    resetWindows();
}

void FreqEstimator::resetWindows() {
    bsr_ = 0;
    winCount_ = 0;
    np_ = 0;
    nf_ = 0;
    phAcc_ = 0;
    lastRaw_ = 0;
    suspectHops_ = 0;
}

void FreqEstimator::configure(float fsActual, float minAmp) {
    if (minAmp > 0) minAmp_ = minAmp;
    if (!(fsActual > 1000.0f)) return;
    if (fabs((double)fsActual - fs_) > 0.01 * fs_) {
        // The windows assume one constant rate: restart on large changes.
        resetWindows();
    }
    fs_ = fsActual;
}

void FreqEstimator::notifyGap(uint32_t lost) {
    sampleIndex_ += lost;
    idx_ = (uint16_t)(sampleIndex_ % 400);
    blockPos_ = 0;
    accI_ = accQ_ = accS_ = 0;
    skip_ = (uint16_t)((BLOCK - sampleIndex_ % BLOCK) % BLOCK);
    resetWindows();
    gap_ = true;
}

void FreqEstimator::push(const uint16_t* s, size_t n) {
    while (n > 0) {
        if (skip_) {
            size_t t = n < skip_ ? n : skip_;
            sampleIndex_ += t;
            idx_ = (uint16_t)((idx_ + t) % 400);
            skip_ -= (uint16_t)t;
            s += t;
            n -= t;
            continue;
        }
        size_t take = BLOCK - blockPos_;
        if (take > n) take = n;
        uint16_t ix = idx_;
        int32_t ai = accI_, aq = accQ_, as = accS_;
        for (size_t i = 0; i < take; i++) {
            int32_t x = s[i] & 0xFFF;
            ai += x * cosT_[ix];
            aq += x * sinT_[ix];
            as += x;
            if (++ix == 400) ix = 0;
        }
        accI_ = ai; accQ_ = aq; accS_ = as;
        idx_ = ix;
        blockPos_ += (uint16_t)take;
        sampleIndex_ += take;
        s += take;
        n -= take;
        if (blockPos_ == BLOCK) {
            endBlock();
            blockPos_ = 0;
            accI_ = accQ_ = accS_ = 0;
        }
    }
}

void FreqEstimator::endBlock() {
    const uint32_t k = (uint32_t)(((sampleIndex_ / BLOCK) - 1) & 3);
    raw4_[raw4pos_] = accS_;
    raw4pos_ = (raw4pos_ + 1) & 3;
    blocksSeen_++;
    if (blocksSeen_ >= 4) {
        double m400 = ((double)raw4_[0] + raw4_[1] + raw4_[2] + raw4_[3]) / 400.0;
        if (!dcInit_) { dc_ = m400; dcInit_ = true; }
        else dc_ += (m400 - dc_) * (1.0 / 64.0);
    }
    // mix: psi = atan2(-sum x sin, sum x cos); subtract the DC leakage
    const double bi = (double)accI_ - dc_ * cc_[k];
    const double bq = -(double)accQ_ + dc_ * cs_[k];
    head_ = (uint8_t)((head_ + 1) % WIN);
    bi_[head_] = bi;
    bq_[head_] = bq;
    if (bsr_ < 0xFFFFFFF0u) bsr_++;

    // full period sum (cancels the double frequency term exactly)
    double z4i = 0, z4q = 0;
    for (int j = 0; j < 4; j++) {
        int h = (head_ + WIN - j) % WIN;
        z4i += bi_[h];
        z4q += bq_[h];
    }
    amp4_ = blocksSeen_ >= 4 ? sqrt(z4i * z4i + z4q * z4q) / (4096.0 * 200.0) : 0.0;
    for (int i = 8; i > 0; i--) u_[i] = u_[i - 1];
    u_[0] = atan2(z4q, z4i);

    // signal gate
    if (!gate_) {
        if (blocksSeen_ >= 4 && amp4_ >= minAmp_) {
            gate_ = true;
            resetWindows();
            winCount_ = 1;
            bsr_ = 1;
            holdoff_ = 0;
        }
    } else if (amp4_ < 0.9 * minAmp_) {
        gate_ = false;
        gap_ = false;
        resetWindows();
    } else if (winCount_ < WIN) {
        winCount_++;
    }

    // Phase discontinuity detector: an unnotified loss of samples shifts the
    // phase of the mains signal. A real grid frequency cannot do that within
    // 20 ms. T is the second difference (spacing 20 ms) of the phase of the
    // 4-block sums; a step of D rad gives |T| = D for about 4 blocks, a ramp of
    // 4 Hz/s only 0.01 rad. The threshold follows the measured noise.
    if (stepDetect_ && gate_ && bsr_ >= 12 && holdoff_ == 0) {
        double d1 = wrap(u_[0] - u_[4]);
        double d0 = wrap(u_[4] - u_[8]);
        double T = wrap(d1 - d0);
        double thr = STEP_SIGMAS * sqrt(tEma_);
        if (thr < STEP_FLOOR) thr = STEP_FLOOR;
        // Away from 50 Hz the image of the mixer (at -(100+df) Hz) no longer cancels
        // in the 20 ms sum: ripple of about 1.3e-3 * df^2 rad, so widen the threshold.
        const double df = d1 / (TWO_PI * 0.02);
        const double dfc = fabs(df) > 12.0 ? 12.0 : fabs(df);
        thr += 0.004 * dfc * dfc;
        if (thr > 1.5) thr = 1.5;
        thr_ = thr;
        if (dfc < 3.0) {
            double t2 = T * T;
            if (t2 > thr * thr) t2 = thr * thr;
            tEma_ += (t2 - tEma_) * STEP_EMA;
        }
        if (fabs(T) > thr) {
            steps_++;
            resetWindows();
            gap_ = true;
            holdoff_ = 16;
        }
    } else if (holdoff_ > 0) {
        holdoff_--;
    }

    if (sampleIndex_ % (BLOCK * HOP_BLOCKS) == 0) hop();
}

void FreqEstimator::hop() {
    ofs::Estimate e;
    e.sampleIndex = sampleIndex_;
    hopCount_++;
    const bool tick = (hopCount_ % (uint32_t)every_) == 0;
    double amp = amp4_;

    if (gate_ && winCount_ >= (uint32_t)WIN) {
        double zi = 0, zq = 0;
        for (int j = 0; j < WIN; j++) {
            int h = (head_ + 1 + j) % WIN;  // oldest first
            zi += hann_[j] * bi_[h];
            zq += hann_[j] * bq_[h];
        }
        amp = sqrt(zi * zi + zq * zq) / (4096.0 * 50.0 * hannSum_);
        double raw = atan2(zq, zi);
        if (np_ == 0) {
            phAcc_ = 0;
        } else {
            phAcc_ += wrap(raw - lastRaw_);
        }
        lastRaw_ = raw;
        if (np_ == P_DISP) {
            for (int i = 0; i < P_DISP - 1; i++) ph_[i] = ph_[i + 1];
            np_--;
        }
        ph_[np_++] = phAcc_;
        if (fabs(phAcc_) > 100.0) {  // keep numbers small, only differences matter
            for (int i = 0; i < np_; i++) ph_[i] -= phAcc_;
            phAcc_ = 0;
        }
    }

    double fast = heldFast_, disp = heldDisp_, rocof = 0, res = 0;
    bool valid = false;
    const double f0 = fs_ / 400.0;
    const double k2f = fs_ / (TWO_PI * 1000.0);  // rad per hop -> Hz offset
    if (gate_ && np_ >= P_FAST) {
        // linear slope and quadratic residual of the last 11 phases
        const double* p = ph_ + (np_ - P_FAST);
        double sx = 0, sxx = 0;
        for (int i = 0; i < P_FAST; i++) { double t = i - 5; sx += t * (p[i] - p[0]); sxx += t * t; }
        double slope = sx / sxx;
        fast = f0 + slope * k2f;
        // residual of the quadratic fit: orthogonal basis 1, t, t^2-10
        double s0 = 0, s2 = 0, s2n = 0, tot = 0;
        for (int i = 0; i < P_FAST; i++) {
            double t = i - 5, q = t * t - 10.0, y = p[i] - p[0];
            s0 += y; s2 += q * y; s2n += q * q; tot += y * y;
        }
        double ss = tot - s0 * s0 / P_FAST - sx * sx / sxx - s2 * s2 / s2n;
        if (ss < 0) ss = 0;
        res = sqrt(ss / P_FAST);
        // fast value history for rocof
        if (nf_ == P_FAST) {
            for (int i = 0; i < P_FAST - 1; i++) ff_[i] = ff_[i + 1];
            nf_--;
        }
        ff_[nf_++] = fast;
        if (np_ >= P_DISP && nf_ >= P_FAST) {
            valid = true;
            double r = 0, rn = 0;
            for (int i = 0; i < P_FAST; i++) { double t = i - 5; r += t * (ff_[i] - ff_[0]); rn += t * t; }
            rocof = r / rn / 0.05;
            double sx21 = 0, sxx21 = 0;
            for (int i = 0; i < P_DISP; i++) { double t = i - 10; sx21 += t * (ph_[i] - ph_[0]); sxx21 += t * t; }
            double dispNew = f0 + (sx21 / sxx21) * k2f;
            const bool suspect = res > SUSPECT_RES;
            if (suspect) suspectHops_++; else suspectHops_ = 0;
            if (!dispInit_) { heldDisp_ = dispNew; dispInit_ = true; }
            else if (tick) {
                if (!suspect || suspectHops_ > SUSPECT_HOLD_HOPS) heldDisp_ = dispNew;
            }
            heldFast_ = fast;
            heldRocof_ = rocof;
            disp = heldDisp_;
            gap_ = false;
        }
    }
    if (!valid) {
        fast = heldFast_;
        disp = heldDisp_;
        rocof = 0;
    }
    uint8_t fl = 0;
    if (valid) {
        fl |= ofs::EST_VALID;
        if (res > SUSPECT_RES) fl |= ofs::EST_SUSPECT;
    }
    if (gap_ && gate_) fl |= ofs::EST_GAP;
    if (tick) fl |= ofs::EST_DISPLAY;
    e.fFast = (float)fast;
    e.fDisplay = (float)disp;
    e.rocof = (float)rocof;
    e.amplitude = (float)amp;
    e.residual = (float)res;
    e.flags = fl;
    enqueue(e);
}

void FreqEstimator::enqueue(const ofs::Estimate& e) {
    if (qn_ == QUEUE) {  // drop the oldest
        qh_ = (qh_ + 1) % QUEUE;
        qn_--;
        qOverflow_++;
    }
    q_[(qh_ + qn_) % QUEUE] = e;
    qn_++;
}

bool FreqEstimator::poll(ofs::Estimate& out) {
    if (qn_ == 0) return false;
    out = q_[qh_];
    qh_ = (qh_ + 1) % QUEUE;
    qn_--;
    return true;
}

}  // namespace gridfreq
