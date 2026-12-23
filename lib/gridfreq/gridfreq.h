// Mains frequency measurement and alarm logic. Pure C++17: no Arduino, no heap
// after construction, no floating point in the per-sample path.
//
// Signal chain (20 kHz, 12 bit):
//   sample -> mix with the nominal 50 Hz (400 entry Q12 table, sample locked)
//   -> int32 sums over 100 samples (5 ms block)
//   -> Hann window over 40 blocks (200 ms) every 10 blocks (50 ms) -> phase
//   -> unwrapped phase series (relative to the window start)
//   -> fFast = slope of 11 phases (0.5 s), fDisplay = slope of 21 phases (1 s)
//   -> rocof = slope of 11 fFast values.
// All frequencies scale with the actual sample rate: f = fs * (1/400 + dphi/(2 pi 1000)).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "ofs_types.h"

namespace gridfreq {

class FreqEstimator {
public:
    static constexpr int BLOCK = 100;      // samples per block
    static constexpr int WIN = 40;         // blocks per Hann window
    static constexpr int HOP_BLOCKS = 10;  // one phase every 10 blocks
    static constexpr int P_FAST = 11;
    static constexpr int P_DISP = 21;
    static constexpr int QUEUE = 32;

    FreqEstimator();
    // Drops all state and starts counting at `sampleIndex` (tests, restarts).
    void restart(uint64_t sampleIndex = 0);
    // Changes below 1% keep the windows, larger ones restart them.
    void configure(float fsActual, float minAmp);
    // fDisplay and EST_DISPLAY every n estimates (20 per second), i.e. 20/n Hz.
    void setDisplayEvery(int n) { every_ = n < 1 ? 1 : n; }
    void push(const uint16_t* s, size_t n);
    // lostSamples = 0: unknown count.
    void notifyGap(uint32_t lostSamples);
    bool poll(ofs::Estimate& out);

    // Test hook: the phase discontinuity detector is on by default.
    void setStepDetection(bool on) { stepDetect_ = on; }

    // Statistics
    uint32_t stepDetections() const { return steps_; }
    uint32_t queueOverflows() const { return qOverflow_; }
    float stepThreshold() const { return (float)thr_; }

private:
    void endBlock();
    void hop();
    void resetWindows();
    void enqueue(const ofs::Estimate& e);

    // tables
    int16_t cosT_[400], sinT_[400];
    int32_t cc_[4], cs_[4];
    double hann_[WIN];
    double hannSum_ = 0;

    // configuration
    double fs_ = 20000.0;
    double minAmp_ = 70.0;

    // sample level
    uint64_t sampleIndex_ = 0;
    uint16_t idx_ = 0;       // sampleIndex_ % 400
    uint16_t blockPos_ = 0;
    uint16_t skip_ = 0;
    int32_t accI_ = 0, accQ_ = 0, accS_ = 0;

    // block level
    double bi_[WIN], bq_[WIN];
    uint8_t head_ = 0;       // index of the newest block
    int32_t raw4_[4] = {0, 0, 0, 0};
    uint8_t raw4pos_ = 0;
    uint32_t blocksSeen_ = 0;
    double dc_ = 2048.0;
    bool dcInit_ = false;
    double amp4_ = 0;
    double u_[9];            // angle of the 4 block sum, newest at u_[0]
    uint32_t bsr_ = 0;       // blocks since window reset
    uint32_t winCount_ = 0;
    bool gate_ = false;
    bool gap_ = false;
    uint32_t holdoff_ = 0;
    double tEma_ = 1e-4;
    double thr_ = 0.04;
    uint32_t steps_ = 0;
    bool stepDetect_ = true;

    // hop level
    double ph_[P_DISP];
    double lastRaw_ = 0;
    double phAcc_ = 0;
    int np_ = 0;
    double ff_[P_FAST];
    int nf_ = 0;
    uint32_t hopCount_ = 0;
    int every_ = 5;
    uint32_t suspectHops_ = 0;
    double heldFast_ = 0, heldDisp_ = 0, heldRocof_ = 0;
    bool dispInit_ = false;

    ofs::Estimate q_[QUEUE];
    uint8_t qh_ = 0, qn_ = 0;
    uint32_t qOverflow_ = 0;
};

// Hides the first second after a start or a returned signal: plugging in causes
// transients that would look like a frequency jump. Lost samples do not count.
class SettleFilter {
public:
    static constexpr int COUNT = 20;   // estimates, 1 s
    void restart() { left_ = COUNT; }
    void apply(ofs::Estimate& e) {
        const bool valid = e.flags & ofs::EST_VALID, gap = e.flags & ofs::EST_GAP;
        if (!valid) { if (!gap) left_ = COUNT; return; }
        if (left_ > 0) { left_--; e.flags = (e.flags & ~(ofs::EST_VALID | ofs::EST_SUSPECT)) | ofs::EST_GAP; }
    }
private:
    int left_ = COUNT;
};

// Independent alarms (signal, rocof, deviation), see AlarmEngine::update.
class AlarmEngine {
public:
    AlarmEngine();
    void configure(const ofs::Limits& l);
    void setSampleRate(float fs) { if (fs > 1000.0f) fs_ = fs; }
    // One call per estimate. Returns the number of transitions written to out.
    int update(const ofs::Estimate& e, uint32_t upS, ofs::AlarmTransition* out, int max);
    // Active event with the highest severity, newest first on ties.
    const ofs::AlarmEvent* current() const;
    // No alarm at all before the first stable signal since start or disarm(): a
    // sensor that is not plugged in yet is not an incident.
    bool armed() const { return armed_; }
    // Closes active alarms and waits for a signal again.
    int disarm(uint32_t upS, ofs::AlarmTransition* out, int max);

private:
    ofs::Limits lim_;
    ofs::AlarmEvent ev_[3];  // signal, rocof, deviation
    uint32_t nextId_ = 1;
    bool haveT_ = false;
    int64_t lastT_ = 0;
    uint64_t lastIndex_ = 0;
    float fs_ = 20000.0f;
    bool armed_ = false;
    // signal
    int32_t noSigMs_ = 0, validMs_ = 0;
    // deviation
    int32_t devAcc_[3] = {0, 0, 0};
    int32_t devClr_ = 0;
    // rocof
    int rocofCount_ = 0, rocofSign_ = 0;
    int32_t rocofClr_ = 0;
};

}  // namespace gridfreq
