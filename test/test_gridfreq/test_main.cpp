// Host tests for the frequency estimator and the alarm engine. Every test
// prints the measured numbers; limits come from the specification.
#include <unity.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <functional>
#include <vector>
#include "gridfreq.h"

using namespace gridfreq;
using namespace ofs;

void setUp() {}
void tearDown() {}

// ---------------------------------------------------------------- generator
static std::vector<float>& noiseTable() {
    static std::vector<float> t;
    if (t.empty()) {
        t.resize(1 << 20);
        uint64_t s = 88172645463325252ull;
        auto rnd = [&]() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return (s >> 11) * (1.0 / 9007199254740992.0); };
        for (size_t i = 0; i < t.size(); i += 2) {
            double u1 = rnd() + 1e-300, u2 = rnd();
            double r = sqrt(-2.0 * log(u1));
            t[i] = (float)(r * cos(2 * M_PI * u2));
            t[i + 1] = (float)(r * sin(2 * M_PI * u2));
        }
    }
    return t;
}

struct Gen {
    double fs = 20000.0;
    double dc = 2048.0, A = 600.0, h3 = 0, h5 = 0, h7 = 0, sigma = 0;
    double clip = 2047.5;  // symmetric clip level around dc
    std::function<double(double)> f = [](double) { return 50.0; };
    double zr = 1, zi = 0;
    uint64_t n = 0;
    uint32_t rng = 2463534242u;
    const float* nt;
    Gen() { nt = noiseTable().data(); }
    void fill(uint16_t* out, size_t cnt) {
        size_t i = 0;
        while (i < cnt) {
            size_t chunk = 100 - (n % 100);
            if (chunk > cnt - i) chunk = cnt - i;
            double fm = f((n + 50.0) / fs);
            double w = 2 * M_PI * fm / fs;
            double wr = cos(w), wi = sin(w);
            for (size_t k = 0; k < chunk; k++, i++, n++) {
                double r = zr * wr - zi * wi, q = zr * wi + zi * wr;
                zr = r; zi = q;
                double v = A * zr;
                if (h3 != 0 || h5 != 0 || h7 != 0) {
                    double z2r = zr * zr - zi * zi, z2i = 2 * zr * zi;
                    double z3r = z2r * zr - z2i * zi, z3i = z2r * zi + z2i * zr;
                    double z5r = z3r * z2r - z3i * z2i, z5i = z3r * z2i + z3i * z2r;
                    double z7r = z5r * z2r - z5i * z2i, z7i = z5r * z2i + z5i * z2r;
                    // fixed harmonic phases 0.7, 1.9, 0.3 rad
                    v += A * (h3 * (z3r * cos(0.7) - z3i * sin(0.7)) +
                              h5 * (z5r * cos(1.9) - z5i * sin(1.9)) +
                              h7 * (z7r * cos(0.3) - z7i * sin(0.3)));
                }
                if (v > clip) v = clip;
                if (v < -clip) v = -clip;
                if (sigma > 0) {
                    rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
                    v += sigma * nt[rng >> 12];
                }
                long q12 = lround(dc + v);
                out[i] = (uint16_t)(q12 < 0 ? 0 : (q12 > 4095 ? 4095 : q12));
            }
            double m = sqrt(zr * zr + zi * zi);
            zr /= m; zi /= m;
        }
    }
    // Samples that the ADC did not deliver; the signal goes on.
    void lose(uint64_t cnt) {
        double fm = f(n / fs);
        double w = 2 * M_PI * fm / fs * (double)cnt;
        double c = cos(w), s = sin(w);
        double r = zr * c - zi * s, q = zr * s + zi * c;
        zr = r; zi = q;
        n += cnt;
    }
    void phaseStep(double rad) {
        double c = cos(rad), s = sin(rad);
        double r = zr * c - zi * s, q = zr * s + zi * c;
        zr = r; zi = q;
    }
};

// ---------------------------------------------------------------- runner
struct Rec { double t; Estimate e; };

struct Run {
    FreqEstimator est;
    AlarmEngine al;
    Limits lim;
    std::vector<AlarmTransition> trans;
    std::vector<double> transT;
    std::vector<Rec> recs;
    bool keep = true;
    uint64_t total = 0;
    uint64_t base = 0;
    uint64_t nValid = 0;
    double fsCfg = 20000.0;
    Run() { al.configure(lim); est.configure(20000.0f, lim.minAmp); }
    void setFs(double fs) { fsCfg = fs; est.configure((float)fs, lim.minAmp); }
    void process(const Estimate& e) {
        double t = (e.sampleIndex - base) / 20000.0;
        if (keep) recs.push_back({t, e});
        if (e.valid()) nValid++;
        AlarmTransition out[8];
        int n = al.update(e, (uint32_t)t, out, 8);
        for (int i = 0; i < n; i++) { trans.push_back(out[i]); transT.push_back(t); }
    }
    void feed(Gen& g, uint64_t samples) {
        uint16_t buf[500];
        while (samples > 0) {
            size_t c = samples < 500 ? samples : 500;
            g.fill(buf, c);
            est.push(buf, c);
            total += c;
            Estimate e;
            while (est.poll(e)) process(e);
            samples -= c;
        }
    }
    void feedS(Gen& g, double seconds) { feed(g, (uint64_t)llround(seconds * 20000.0)); }
    int count(AlarmType t, Transition k) const {
        int c = 0;
        for (auto& x : trans) if (x.event.type == t && x.kind == k) c++;
        return c;
    }
    int raised() const {
        int c = 0;
        for (auto& x : trans) if (x.kind == Transition::Raised) c++;
        return c;
    }
};

struct Stats {
    double maxErr = 0, sum = 0, sum2 = 0, maxDispErr = 0;
    uint64_t n = 0;
};
// error statistics of valid estimates after t0 against `ref(t)`
static Stats stats(const Run& r, double t0, double t1, double ref, const char** why = nullptr) {
    (void)why;
    Stats s;
    for (auto& x : r.recs) {
        if (x.t < t0 || x.t > t1 || !x.e.valid()) continue;
        double d = x.e.fFast - ref;
        s.n++; s.sum += d; s.sum2 += d * d;
        if (fabs(d) > s.maxErr) s.maxErr = fabs(d);
        double dd = fabs(x.e.fDisplay - ref);
        if (dd > s.maxDispErr) s.maxDispErr = dd;
    }
    return s;
}
static double stdOf(const Stats& s) {
    if (!s.n) return 0;
    double m = s.sum / s.n;
    return sqrt(fmax(0.0, s.sum2 / s.n - m * m));
}
#define mHz(x) ((x) * 1000.0)

// ================================================================= estimator
void static_clean() {
    const double fr[] = {47.5, 49.0, 49.5, 50.0, 50.37, 51.0, 52.0};
    for (double f : fr) {
        Gen g; g.f = [f](double) { return f; };
        Run r; r.feedS(g, 15);
        Stats s = stats(r, 2.0, 15, f);
        printf("  static %.2f Hz clean: fast maxErr %.4f mHz, display maxErr %.4f mHz, n=%llu\n", f,
               mHz(s.maxErr), mHz(s.maxDispErr), (unsigned long long)s.n);
        TEST_ASSERT_TRUE(s.n > 100);
        TEST_ASSERT_EQUAL(0, r.est.stepDetections());
        TEST_ASSERT_TRUE_MESSAGE(mHz(s.maxErr) < 0.5, "clean static error");
    }
}

void actual_sample_rate_scales() {
    // the sample clock runs at 19400 Hz instead of 20000: 50 Hz still reads 50 Hz
    const double fsA[] = {19400.0, 20300.0, 19990.0};
    for (double fs : fsA) {
        Gen g; g.fs = fs; g.h3 = 0.03; g.h5 = 0.05; g.h7 = 0.04; g.sigma = 10;
        Run r; r.setFs(fs); r.feedS(g, 20);
        Stats s = stats(r, 2.0, 20, 50.0);
        printf("  fs=%.0f: fast max %.3f mHz std %.3f, display max %.3f\n", fs, mHz(s.maxErr), mHz(stdOf(s)), mHz(s.maxDispErr));
        TEST_ASSERT_TRUE(mHz(s.maxErr) < 2.5);
        TEST_ASSERT_TRUE(mHz(s.maxDispErr) < 1.0);
    }
}

void fs_small_change_keeps_windows() {
    Gen g; g.sigma = 5;
    Run r; r.feedS(g, 5);
    r.est.configure(20001.0f, 70);  // 50 ppm
    r.feedS(g, 0.2);
    Estimate last = r.recs.back().e;
    TEST_ASSERT_TRUE(last.valid());
}

void harmonics_and_noise() {
    const double fr[] = {50.0, 49.2, 50.73};
    for (double f : fr) {
        Gen g; g.A = 600; g.h3 = 0.03; g.h5 = 0.05; g.h7 = 0.04; g.sigma = 10; g.f = [f](double) { return f; };
        Run r; r.feedS(g, 120);
        Stats s = stats(r, 2.0, 120, f);
        printf("  harmonics+noise10 %.2f Hz: fast std %.4f mHz, max %.4f mHz, display max %.4f mHz\n", f,
               mHz(stdOf(s)), mHz(s.maxErr), mHz(s.maxDispErr));
        TEST_ASSERT_TRUE(mHz(stdOf(s)) < 0.5);
        TEST_ASSERT_TRUE(mHz(s.maxDispErr) < 1.0);
    }
}

void noise_sigma30() {
    Gen g; g.A = 600; g.h3 = 0.03; g.h5 = 0.05; g.h7 = 0.04; g.sigma = 30;
    Run r; r.feedS(g, 300);
    Stats s = stats(r, 2.0, 300, 50.0);
    printf("  noise 30: fast max %.3f mHz std %.3f, display max %.3f mHz, step detections %u (thr %.3f)\n",
           mHz(s.maxErr), mHz(stdOf(s)), mHz(s.maxDispErr), r.est.stepDetections(), r.est.stepThreshold());
    TEST_ASSERT_TRUE(mHz(s.maxErr) < 4.0);
    TEST_ASSERT_EQUAL(0, r.raised());
}

void dc_offsets() {
    const double dcs[] = {1500, 2048, 2600, 3300};
    for (double dc : dcs) {
        Gen g; g.dc = dc; g.A = 600; g.h3 = 0.03; g.h5 = 0.05; g.sigma = 5; g.f = [](double) { return 50.8; };
        Run r; r.feedS(g, 20);
        Stats s = stats(r, 2.0, 20, 50.8);
        printf("  dc %.0f: fast max %.3f mHz\n", dc, mHz(s.maxErr));
        TEST_ASSERT_TRUE(mHz(s.maxErr) < 0.5);
    }
    // DC jumps by 200 counts
    Gen g; g.sigma = 3; Run r; r.feedS(g, 5); g.dc = 2248; r.feedS(g, 10);
    Stats s = stats(r, 8.0, 15, 50.0);
    printf("  dc step +200 after settling: fast max %.3f mHz\n", mHz(s.maxErr));
    TEST_ASSERT_TRUE(mHz(s.maxErr) < 1.0);
}

void clipping() {
    const double clips[] = {0.8, 0.5};
    for (double c : clips) {
        Gen g; g.A = 600 / c; g.clip = 600; g.dc = 2048;  // flat tops above c * A
        g.f = [](double) { return 50.31; };
        g.A = 600.0 / c;
        Run r; r.feedS(g, 20);
        Stats s = stats(r, 2.0, 20, 50.31);
        printf("  clipping at %.0f%% of the amplitude: fast max %.4f mHz, amp %.0f\n", c * 100, mHz(s.maxErr),
               r.recs.back().e.amplitude);
        if (c >= 0.8) TEST_ASSERT_TRUE(mHz(s.maxErr) < 0.5);  // 50%: only reported
    }
}

void notified_gap() {
    const uint32_t lost[] = {1000, 7777, 0};
    for (uint32_t l : lost) {
        Gen g; g.A = 600; g.h3 = 0.03; g.h5 = 0.05; g.sigma = 10; g.f = [](double) { return 50.12; };
        Run r; r.feedS(g, 6);
        uint32_t ln = l ? l : 333;
        g.lose(ln);
        r.est.notifyGap(l);
        double tg = (r.total + ln) / 20000.0;  // lost samples count as elapsed time
        r.feedS(g, 6);
        // validity back
        double tValid = -1;
        for (auto& x : r.recs) if (x.t > tg && x.e.valid()) { tValid = x.t - tg; break; }
        bool sawGap = false, nonValidDuringGap = true;
        for (auto& x : r.recs) {
            if (x.t > tg && x.t < tg + 1.0) { if (x.e.flags & EST_GAP) sawGap = true; if (x.e.valid()) nonValidDuringGap = false; }
        }
        // output error over ALL estimates (valid or held)
        double maxAll = 0;
        for (auto& x : r.recs) if (x.t > 2.0) maxAll = fmax(maxAll, fmax(fabs(x.e.fDisplay - 50.12), x.e.valid() ? fabs(x.e.fFast - 50.12) : 0));
        printf("  notified gap lost=%u: valid again after %.3f s, max output err %.3f mHz, alarms %d\n", l, tValid,
               mHz(maxAll), r.raised());
        TEST_ASSERT_TRUE(sawGap);
        TEST_ASSERT_TRUE(nonValidDuringGap);
        TEST_ASSERT_TRUE(tValid > 0 && tValid <= 1.3);
        TEST_ASSERT_TRUE(mHz(maxAll) < 2.0);
        TEST_ASSERT_EQUAL(0, r.raised());
    }
}

// unnotified loss: returns the maximum |display - 50| in mHz
static void unnotified_loss_case(uint32_t lost, double sigma, double f, double* dispErr, double* fastErr, int* alarms, uint32_t* steps) {
    Gen g; g.A = 600; g.h3 = 0.03; g.h5 = 0.05; g.sigma = sigma; g.f = [f](double) { return f; };
    Run r; r.feedS(g, 6);
    g.lose(lost);
    r.feedS(g, 8);
    Stats s = stats(r, 3.0, 14, f);
    double dmax = 0;
    for (auto& x : r.recs) if (x.t > 3.0) dmax = fmax(dmax, fabs(x.e.fDisplay - f));
    *dispErr = mHz(dmax);
    *fastErr = mHz(s.maxErr);
    *alarms = r.raised();
    *steps = r.est.stepDetections();
}

void unnotified_loss() {
    const uint32_t lost[] = {1, 5, 100, 256};
    const double sig[] = {10, 30};
    for (double sg : sig)
        for (uint32_t l : lost) {
            double dispErr = 0, fastErr = 0; int alarms = 0; uint32_t steps = 0;
            unnotified_loss_case(l, sg, 50.0, &dispErr, &fastErr, &alarms, &steps);
            printf("  unnotified loss %3u samples, sigma %2.0f: display max err %.3f mHz, fast max err %.2f mHz, steps detected %u, alarms %d\n",
                   l, sg, dispErr, fastErr, steps, alarms);
            TEST_ASSERT_EQUAL(0, alarms);
            if (l >= 5) TEST_ASSERT_TRUE(steps >= 1);
        }
}

void phase_steps() {
    const double deg[] = {5, 8, 10, 15, 20, 30};
    const double sig[] = {10, 30};
    int cases = 0, caught = 0;
    double worstFast = 0, wd = 0, ws = 0; int wo = 0; uint32_t wdet = 0;
    for (double sg : sig)
        for (double d : deg)
            for (int sgn = -1; sgn <= 1; sgn += 2)
                for (int off = 0; off < 1000; off += 137) {
                    Gen g; g.A = 600; g.h3 = 0.03; g.h5 = 0.05; g.sigma = sg; g.f = [](double) { return 50.0; };
                    g.rng = 12345 + off;
                    Run r; r.feedS(g, 4); r.feed(g, off);
                    g.phaseStep(sgn * d * M_PI / 180.0);
                    r.feedS(g, 4);
                    cases++;
                    if (r.est.stepDetections()) caught++;
                    Stats s = stats(r, 3.0, 9, 50.0);
                    if (s.maxErr > worstFast) { worstFast = s.maxErr; wd = d * sgn; wo = off; ws = sg; wdet = r.est.stepDetections(); }
                    if (r.raised() != 0) {
                        printf("  FAIL step %.0f deg x %d off %d sigma %.0f: %d alarms (type %d), steps %u\n", d, sgn, off, sg,
                               r.raised(), (int)r.trans[0].event.type, r.est.stepDetections());
                    }
                    TEST_ASSERT_EQUAL(0, r.raised());
                }
    printf("  phase steps: %d cases, %d detected by the estimator, worst fast error %.1f mHz (step %.0f deg, offset %d, sigma %.0f, detections %u), no alarm\n",
           cases, caught, mHz(worstFast), wd, wo, ws, wdet);
}

// Negative control: without the discontinuity detector phase steps do raise
// rocof alarms, so the detector is what keeps them quiet.
void phase_step_needs_discriminator() {
    int alarmsOff = 0, alarmsOn = 0;
    for (double d : {30.0, 90.0, -90.0, -130.0}) {
        for (int mode = 0; mode < 2; mode++) {
            Gen g; g.A = 600; g.sigma = 10;
            Run r; r.est.setStepDetection(mode == 1);
            r.feedS(g, 4); g.phaseStep(d * M_PI / 180.0); r.feedS(g, 4);
            (mode ? alarmsOn : alarmsOff) += r.count(AlarmType::Rocof, Transition::Raised);
        }
    }
    printf("  phase steps 30/90/-90/-130 deg: rocof alarms without detector %d, with detector %d\n", alarmsOff, alarmsOn);
    TEST_ASSERT_TRUE(alarmsOff >= 2);
    TEST_ASSERT_EQUAL(0, alarmsOn);
}

// A real ramp must alarm, a phase step must not: show the discriminator numbers
void ramp_below_limit() {
    Gen g; g.A = 600; g.h3 = 0.03; g.sigma = 10;
    double t0 = 5.0;
    g.f = [t0](double t) { return t < t0 ? 50.0 : (t < t0 + 0.5 ? 50.0 + 0.3 * (t - t0) : 50.15); };
    Run r; r.feedS(g, 12);
    printf("  ramp 0.3 Hz/s for 0.5 s: alarms %d\n", r.raised());
    TEST_ASSERT_EQUAL(0, r.raised());
}

static uint32_t gRampSteps = 0;
static double rampCase(double rate, double sigma, double* peakRocof, bool* signOk, double t0 = 5.0, double dur = 2.0) {
    Gen g; g.A = 600; g.h3 = 0.03; g.h5 = 0.05; g.sigma = sigma;
    g.f = [=](double t) { return t < t0 ? 50.0 : (t < t0 + dur ? 50.0 + rate * (t - t0) : 50.0 + rate * dur); };
    Run r; r.feedS(g, t0 + dur + 2);
    gRampSteps = r.est.stepDetections();
    double tr = -1;
    *signOk = false;
    for (size_t i = 0; i < r.trans.size(); i++) {
        auto& x = r.trans[i];
        if (x.event.type == AlarmType::Rocof && x.kind == Transition::Raised) {
            tr = r.transT[i] - t0;
            *signOk = (x.event.peakRocof * rate) > 0;
            *peakRocof = x.event.peakRocof;
            break;
        }
    }
    return tr;
}

void ramps_alarm() {
    const double rates[] = {0.6, -0.6, 1.0, -1.0, 4.0, -4.0};
    double worst = 0;
    for (double sg : {10.0, 30.0})
        for (double rt : rates) {
            // slightly different start offsets inside the 50 ms raster
            double worstCase = 0;
            for (int k = 0; k < 5; k++) {
                double pk = 0; bool ok = false;
                double tr = rampCase(rt, sg, &pk, &ok, 5.0 + k * 0.011);
                if (tr > worstCase) worstCase = tr;
                TEST_ASSERT_TRUE_MESSAGE(tr > 0, "ramp not detected");
                TEST_ASSERT_TRUE_MESSAGE(ok, "wrong sign");
                TEST_ASSERT_EQUAL_MESSAGE(0, gRampSteps, "a real ramp must never look like a phase step");
            }
            printf("  ramp %+.1f Hz/s sigma %.0f: rocof alarm after %.2f s (worst of 5 offsets)\n", rt, sg, worstCase);
            if (worstCase > worst) worst = worstCase;
            TEST_ASSERT_TRUE_MESSAGE(worstCase <= 1.2, "ramp alarm later than 1.2 s");
        }
    printf("  slowest ramp alarm: %.2f s\n", worst);
}

void deviation_event() {
    Gen g; g.A = 600; g.h3 = 0.03; g.h5 = 0.05; g.sigma = 10;
    g.f = [](double t) { return (t >= 5 && t < 15) ? 50.21 : 50.0; };
    Run r; r.feedS(g, 40);
    printf("  0.21 Hz deviation for 10 s: transitions %zu\n", r.trans.size());
    for (size_t i = 0; i < r.trans.size(); i++)
        printf("    t=%.2f kind %d type %s sev %s peak %.3f\n", r.transT[i], (int)r.trans[i].kind,
               alarmTypeName(r.trans[i].event.type), severityName(r.trans[i].event.sev), r.trans[i].event.peakHz);
    TEST_ASSERT_EQUAL(2, (int)r.trans.size());
    TEST_ASSERT_EQUAL((int)Transition::Raised, (int)r.trans[0].kind);
    TEST_ASSERT_EQUAL((int)AlarmType::Deviation, (int)r.trans[0].event.type);
    TEST_ASSERT_EQUAL((int)Transition::Cleared, (int)r.trans[1].kind);
    TEST_ASSERT_EQUAL(1, (int)r.trans[0].event.id);
    TEST_ASSERT_TRUE(r.al.current() == nullptr);
    TEST_ASSERT_TRUE(r.transT[0] > 6.0 && r.transT[0] < 7.5);
    TEST_ASSERT_TRUE(r.transT[1] > 20.0 && r.transT[1] < 22.0);
}

void signal_loss_and_return() {
    Gen g; g.A = 600; g.h3 = 0.03; g.sigma = 10;
    Run r; r.feedS(g, 6);
    g.A = 0; g.sigma = 2; g.h3 = 0;
    r.feedS(g, 3);
    g.A = 600; g.h3 = 0.03; g.sigma = 10; g.phaseStep(1.1);
    double tBack = r.total / 20000.0;
    r.feedS(g, 6);
    double tValid = -1;
    for (auto& x : r.recs) if (x.t > tBack && x.e.valid()) { tValid = x.t - tBack; break; }
    printf("  signal loss/return: valid again after %.3f s, alarms %d:", tValid, r.raised());
    for (size_t i = 0; i < r.trans.size(); i++)
        printf(" [t=%.2f k%d %s]", r.transT[i], (int)r.trans[i].kind, alarmTypeName(r.trans[i].event.type));
    printf("\n");
    // return must never be reported valid with a wrong frequency
    double worst = 0;
    for (auto& x : r.recs) if (x.t > tBack && x.e.valid()) worst = fmax(worst, fabs(x.e.fFast - 50.0));
    printf("  worst valid error after return %.3f mHz\n", mHz(worst));
    TEST_ASSERT_TRUE(tValid > 0 && tValid <= 1.3);
    TEST_ASSERT_TRUE(mHz(worst) < 1.0);
    TEST_ASSERT_EQUAL(1, r.raised());
    TEST_ASSERT_EQUAL(1, r.count(AlarmType::Signal, Transition::Raised));
    TEST_ASSERT_EQUAL(1, r.count(AlarmType::Signal, Transition::Cleared));
    // no valid flag while the signal is missing; estimates keep coming at 20 Hz, display at 4 Hz
    int n = 0, disp = 0;
    for (auto& x : r.recs) if (x.t > 6.5 && x.t < 8.9) { n++; TEST_ASSERT_FALSE(x.e.valid()); if (x.e.flags & EST_DISPLAY) disp++; }
    TEST_ASSERT_TRUE(n >= 47 && n <= 49);
    TEST_ASSERT_TRUE(disp >= 9 && disp <= 10);
}

void boot_without_signal() {
    Gen g; g.A = 0; g.sigma = 2;
    Run r; r.feedS(g, 10);
    TEST_ASSERT_EQUAL(0, r.raised());          // not plugged in yet: no incident
    g.A = 600; r.feedS(g, 4);
    TEST_ASSERT_EQUAL(0, r.raised());
    g.A = 0; r.feedS(g, 2);
    TEST_ASSERT_EQUAL(1, r.count(AlarmType::Signal, Transition::Raised));
}

void settle_filter() {
    SettleFilter s; Estimate e;
    auto run = [&](uint32_t fl) { e.flags = fl; s.apply(e); return e.flags; };
    for (int i = 0; i < SettleFilter::COUNT; i++) {
        uint32_t f = run(EST_VALID | EST_DISPLAY);
        TEST_ASSERT_FALSE(f & EST_VALID); TEST_ASSERT_TRUE(f & EST_GAP); TEST_ASSERT_TRUE(f & EST_DISPLAY);
    }
    TEST_ASSERT_TRUE(run(EST_VALID) & EST_VALID);
    run(EST_GAP); TEST_ASSERT_TRUE(run(EST_VALID) & EST_VALID);    // lost samples: no new wait
    run(0); TEST_ASSERT_FALSE(run(EST_VALID) & EST_VALID);         // signal was gone
}

void display_rate() {
    for (int every : {2, 4, 5, 10, 20}) {
        Gen g; g.A = 600; Run r; r.est.setDisplayEvery(every); r.feedS(g, 10);
        int n = 0; for (auto& x : r.recs) if (x.e.flags & EST_DISPLAY) n++;
        TEST_ASSERT_INT_WITHIN(2, 200 / every, n);
    }
}

void signal_during_deviation_clears_all() {
    Gen g; g.A = 600; g.sigma = 5;
    g.f = [](double t) { return t >= 4 ? 51.0 : 50.0; };
    Run r; r.feedS(g, 9);
    TEST_ASSERT_EQUAL(1, r.count(AlarmType::Deviation, Transition::Raised));
    g.A = 0;
    r.feedS(g, 2);
    TEST_ASSERT_EQUAL(1, r.count(AlarmType::Signal, Transition::Raised));
    TEST_ASSERT_EQUAL(1, r.count(AlarmType::Deviation, Transition::Cleared));
    TEST_ASSERT_TRUE(r.al.current() && r.al.current()->type == AlarmType::Signal);
}

void long_run_precision() {
    const uint64_t starts[] = {4294967296ull - 30000, 4294967296ull * 3 + 12345, 1ull << 40, (1ull << 50) + 777};
    for (uint64_t st : starts) {
        Gen g; g.A = 600; g.h3 = 0.03; g.h5 = 0.05; g.sigma = 10; g.f = [](double) { return 50.0123; };
        g.n = st;
        Run r; r.est.restart(st); r.base = st;
        r.feedS(g, 30);
        Stats s = stats(r, 2.0, 30, 50.0123);
        printf("  start index 2^%.1f: fast max err %.3f mHz, std %.3f, display max %.3f, hop aligned %d\n",
               log2((double)st), mHz(s.maxErr), mHz(stdOf(s)), mHz(s.maxDispErr),
               (int)(r.recs.back().e.sampleIndex % 1000 == 0));
        TEST_ASSERT_TRUE(mHz(stdOf(s)) < 0.5);
        TEST_ASSERT_TRUE(mHz(s.maxDispErr) < 1.0);
        TEST_ASSERT_TRUE(r.recs.back().e.sampleIndex % 1000 == 0 && r.recs.back().e.sampleIndex > st + r.total - 1000 && r.recs.back().e.sampleIndex <= st + r.total);
    }
}

void long_run_24h() {
    // 24 h of 20 kHz data with noise, harmonics and a slow wander of +-0.06 Hz
    const double hours = getenv("OFS_TEST_HOURS") ? atof(getenv("OFS_TEST_HOURS")) : 24.0;
    Gen g; g.A = 600; g.h3 = 0.03; g.h5 = 0.05; g.h7 = 0.04; g.sigma = 25;
    g.f = [](double t) { return 50.0 + 0.06 * sin(2 * M_PI * t / 311.0) + 0.02 * sin(2 * M_PI * t / 47.0); };
    Run r; r.keep = false;
    // sampleIndex wraps past 2^32 after 59.6 h only, so also start close to it
    uint64_t total = (uint64_t)(hours * 3600.0 * 20000.0);
    double maxDev = 0, maxRocof = 0;
    uint16_t buf[500];
    uint64_t done = 0;
    while (done < total) {
        g.fill(buf, 500);
        r.est.push(buf, 500);
        done += 500;
        Estimate e;
        while (r.est.poll(e)) {
            r.process(e);
            if (e.valid()) { maxDev = fmax(maxDev, fabs(e.fFast - 50.0)); maxRocof = fmax(maxRocof, fabs(e.rocof)); }
        }
    }
    printf("  %.1f h noise: alarms %d, valid %.4f%%, max |f-50| %.3f Hz, max |rocof| %.3f Hz/s, step detections %u (thr %.3f)\n",
           hours, r.raised(), 100.0 * r.nValid / (total / 1000.0), maxDev, maxRocof, r.est.stepDetections(), r.est.stepThreshold());
    TEST_ASSERT_EQUAL(0, r.raised());
}

// ================================================================= alarm engine
static Estimate mk(uint64_t sampleIdx, double f, double rocof = 0, uint8_t flags = EST_VALID, double amp = 600) {
    Estimate e; e.sampleIndex = sampleIdx; e.fFast = (float)f; e.fDisplay = (float)f; e.rocof = (float)rocof;
    e.amplitude = (float)amp; e.flags = flags; return e;
}

struct Drive {
    AlarmEngine al; std::vector<AlarmTransition> tr; std::vector<double> tt; uint64_t idx = 0;
    Drive() { al.configure(Limits()); }
    void run(double seconds, double f, double rocof = 0, uint8_t flags = EST_VALID, double amp = 600) {
        int n = (int)llround(seconds * 20);
        for (int i = 0; i < n; i++) {
            idx += 1000;
            AlarmTransition o[4];
            int c = al.update(mk(idx, f, rocof, flags, amp), (uint32_t)(idx / 20000), o, 4);
            for (int k = 0; k < c; k++) { tr.push_back(o[k]); tt.push_back(idx / 20000.0); }
        }
    }
};

void alarm_escalation() {
    Drive d;
    d.run(5, 50.0);
    d.run(2, 50.25);   // alert
    d.run(2, 50.9);    // level 1
    d.run(2, 52.7);    // level 2
    d.run(2, 50.9);    // lower again: severity stays
    d.run(10, 50.0);   // clear after 5 s
    for (size_t i = 0; i < d.tr.size(); i++)
        printf("    t=%.2f kind %d sev %s id %u peak %.2f\n", d.tt[i], (int)d.tr[i].kind, severityName(d.tr[i].event.sev),
               d.tr[i].event.id, d.tr[i].event.peakHz);
    TEST_ASSERT_EQUAL(4, (int)d.tr.size());
    TEST_ASSERT_EQUAL((int)Transition::Raised, (int)d.tr[0].kind);
    TEST_ASSERT_EQUAL((int)Severity::Alert, (int)d.tr[0].event.sev);
    TEST_ASSERT_EQUAL((int)Transition::Escalated, (int)d.tr[1].kind);
    TEST_ASSERT_EQUAL((int)Severity::Level1, (int)d.tr[1].event.sev);
    TEST_ASSERT_EQUAL((int)Transition::Escalated, (int)d.tr[2].kind);
    TEST_ASSERT_EQUAL((int)Severity::Level2, (int)d.tr[2].event.sev);
    TEST_ASSERT_EQUAL((int)Transition::Cleared, (int)d.tr[3].kind);
    TEST_ASSERT_EQUAL((int)Severity::Level2, (int)d.tr[3].event.sev);
    for (auto& t : d.tr) TEST_ASSERT_EQUAL(1, (int)t.event.id);
    TEST_ASSERT_FLOAT_WITHIN(0.01, 52.7, d.tr[3].event.peakHz);
    // 1.0 s hold: raise between 1.0 and 1.1 s after the start of the deviation
    TEST_ASSERT_TRUE(d.tt[0] >= 6.0 && d.tt[0] <= 6.15);
    TEST_ASSERT_TRUE(d.tt[3] - 13.0 >= 4.9 && d.tt[3] - 13.0 <= 5.2);
}

void alarm_short_deviation_ignored() {
    Drive d;
    d.run(2, 50.0); d.run(0.8, 50.5); d.run(2, 50.0);
    TEST_ASSERT_EQUAL(0, (int)d.tr.size());
}

void alarm_ids_increase() {
    Drive d;
    d.run(2, 50.0);
    d.run(2, 50.3); d.run(8, 50.0);    // id 1
    d.run(2, 50.3); d.run(8, 50.0);    // id 2
    d.run(1, 50.0, 0.8, EST_VALID);    // rocof sustained 1 s
    d.run(8, 50.0, 0.0);
    int ids[3] = {0, 0, 0}, k = 0;
    for (auto& t : d.tr) if (t.kind == Transition::Raised && k < 3) ids[k++] = t.event.id;
    TEST_ASSERT_EQUAL(1, ids[0]); TEST_ASSERT_EQUAL(2, ids[1]); TEST_ASSERT_EQUAL(3, ids[2]);
}

void alarm_rocof_rules() {
    {   // 4 estimates are not enough, 5 are
        Drive d; d.run(1, 50.0);
        d.run(0.2, 50.0, 0.7); d.run(1, 50.0, 0.0);
        TEST_ASSERT_EQUAL(0, (int)d.tr.size());
        d.run(0.25, 50.0, 0.7);
        TEST_ASSERT_EQUAL(1, (int)d.tr.size());
        TEST_ASSERT_EQUAL((int)AlarmType::Rocof, (int)d.tr[0].event.type);
        TEST_ASSERT_EQUAL((int)Severity::Level1, (int)d.tr[0].event.sev);
    }
    {   // alternating sign never accumulates
        Drive d; d.run(1, 50.0);
        for (int i = 0; i < 20; i++) d.run(0.05, 50.0, (i & 1) ? -0.8 : 0.8);
        TEST_ASSERT_EQUAL(0, (int)d.tr.size());
    }
    {   // ignored while gap or invalid
        Drive d; d.run(1, 50.0);
        d.run(1, 50.0, 0.9, EST_VALID | EST_GAP);
        d.run(1, 50.0, 0.9, 0);
        TEST_ASSERT_EQUAL(0, (int)d.tr.size());
    }
    {   // clear below 0.6 * limit for 2 s, not before
        Drive d; d.run(1, 50.0);
        d.run(1, 50.0, 0.9);
        d.run(1.9, 50.0, 0.29);
        TEST_ASSERT_EQUAL(1, (int)d.tr.size());
        d.run(0.3, 50.0, 0.29);
        TEST_ASSERT_EQUAL(2, (int)d.tr.size());
        TEST_ASSERT_EQUAL((int)Transition::Cleared, (int)d.tr[1].kind);
        TEST_ASSERT_FLOAT_WITHIN(0.01, 0.9, d.tr[1].event.peakRocof);
    }
}

void alarm_signal_rules() {
    {   // 500 ms of missing amplitude
        Drive d; d.run(2, 50.0);
        d.run(0.4, 50.0, 0, 0, 3);
        TEST_ASSERT_EQUAL(0, (int)d.tr.size());
        d.run(0.2, 50.0, 0, 0, 3);
        TEST_ASSERT_EQUAL(1, (int)d.tr.size());
        d.run(0.9, 50.0);
        TEST_ASSERT_EQUAL(1, (int)d.tr.size());
        d.run(0.2, 50.0);
        TEST_ASSERT_EQUAL(2, (int)d.tr.size());
    }
    {   // gap is not a signal loss
        Drive d; d.run(2, 50.0);
        d.run(5, 50.0, 0, EST_GAP, 600);
        d.run(5, 50.0, 0, 0, 600);
        TEST_ASSERT_EQUAL(0, (int)d.tr.size());
    }
    {   // never before the first stable signal
        Drive d; d.run(60, 50.0, 0, 0, 0);
        d.run(0.5, 52.0);
        d.run(20, 50.0, 0, 0, 0);
        TEST_ASSERT_EQUAL(0, (int)d.tr.size());
    }
}

void alarm_disarm() {
    Drive d; d.run(2, 50.0); d.run(2, 51.0);
    TEST_ASSERT_TRUE(d.al.current());
    AlarmTransition tr[3];
    TEST_ASSERT_EQUAL(1, d.al.disarm(77, tr, 3));
    TEST_ASSERT_EQUAL((int)Transition::Cleared, (int)tr[0].kind); TEST_ASSERT_EQUAL(77, tr[0].event.endUp);
    TEST_ASSERT_FALSE(d.al.armed()); TEST_ASSERT_FALSE(d.al.current());
    size_t n = d.tr.size();
    d.run(60, 50.0, 0, 0, 0); TEST_ASSERT_EQUAL(n, d.tr.size());   // still unplugged
    d.run(3, 50.0); d.run(1, 50.0, 0, 0, 0); TEST_ASSERT_EQUAL(n + 1, d.tr.size());
}

void alarm_current_severity() {
    Drive d; d.run(2, 50.0);
    d.run(2, 50.3);
    TEST_ASSERT_TRUE(d.al.current() && d.al.current()->sev == Severity::Alert);
    d.run(2, 50.3, 0.9);
    TEST_ASSERT_TRUE(d.al.current() && d.al.current()->type == AlarmType::Rocof && d.al.current()->sev == Severity::Level1);
}

void diag_undetected_steps() {
    for (double d : {10.0, 30.0, 90.0, -130.0}) {
        Gen g; g.A = 600; g.sigma = 10;
        Run r; r.est.setStepDetection(false);
        r.feedS(g, 4); g.phaseStep(d * M_PI / 180.0); r.feedS(g, 4);
        double pr = 0, pf = 0;
        for (auto& x : r.recs) if (x.e.valid() && x.t > 4) { pr = fmax(pr, fabs(x.e.rocof)); pf = fmax(pf, fabs(x.e.fFast - 50)); }
        printf("  undetected step %.0f deg: peak |rocof| %.2f Hz/s, peak |fFast-50| %.3f Hz, alarms %d\n", d, pr, pf, r.raised());
    }
    for (double rt : {4.0, 1.0}) {
        double pk; bool ok; rampCase(rt, 10, &pk, &ok);
        printf("  ramp %.1f: step detections %u\n", rt, gRampSteps);
    }
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(static_clean);
    RUN_TEST(actual_sample_rate_scales);
    RUN_TEST(fs_small_change_keeps_windows);
    RUN_TEST(harmonics_and_noise);
    RUN_TEST(noise_sigma30);
    RUN_TEST(dc_offsets);
    RUN_TEST(clipping);
    RUN_TEST(notified_gap);
    RUN_TEST(unnotified_loss);
    RUN_TEST(phase_steps);
    RUN_TEST(diag_undetected_steps);
    RUN_TEST(phase_step_needs_discriminator);
    RUN_TEST(ramp_below_limit);
    RUN_TEST(ramps_alarm);
    RUN_TEST(deviation_event);
    RUN_TEST(signal_loss_and_return);
    RUN_TEST(boot_without_signal);
    RUN_TEST(settle_filter);
    RUN_TEST(alarm_disarm);
    RUN_TEST(display_rate);
    RUN_TEST(signal_during_deviation_clears_all);
    RUN_TEST(long_run_precision);
    RUN_TEST(alarm_escalation);
    RUN_TEST(alarm_short_deviation_ignored);
    RUN_TEST(alarm_ids_increase);
    RUN_TEST(alarm_rocof_rules);
    RUN_TEST(alarm_signal_rules);
    RUN_TEST(alarm_current_severity);
    RUN_TEST(long_run_24h);
    return UNITY_END();
}
