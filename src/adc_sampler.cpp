#include "adc_sampler.h"
#include <driver/adc.h>
#include <esp_timer.h>
#include <soc/soc_caps.h>
#include <math.h>
#include <string.h>
#include "syslog.h"

// ESP32 digital ADC (I2S0 + DMA). Facts that matter here:
//  * adc_digi_* hands out 16 bit values: [15:12] channel, [11:0] data.
//  * On the ESP32 the DMA delivers the two 16 bit halves of each 32 bit word in
//    swapped order, i.e. memory holds s1 s0 s3 s2 ... The pair swap below
//    restores chronological order. The IDF sources are not part of the
//    toolchain package, so this could not be verified offline.
//    OFS_ADC_PAIR_SWAP: 0 = never swap, 1 = always swap, 2 = auto detect (default).
//    Auto detect compares the roughness (second difference) of both orders on
//    blocks that contain a clear signal; the smooth order wins. With a single
//    channel the channel bits cannot be used for this (both halves carry the
//    same channel). HARDWARE TEST: look for the syslog line
//    "pair order: swap" / "pair order: plain" shortly after boot and make sure
//    it appears with every boot. If it says "undecided" the signal is too small.
//  * overflow of the driver ring buffer is reported as ESP_ERR_INVALID_STATE.
#ifndef OFS_ADC_PAIR_SWAP
#define OFS_ADC_PAIR_SWAP 2
#endif
// Order assumed until the auto detection has decided (or if it cannot).
#ifndef OFS_ADC_PAIR_SWAP_DEFAULT
#define OFS_ADC_PAIR_SWAP_DEFAULT 1
#endif

namespace adc_sampler {

namespace {

constexpr uint32_t BLOCK_BYTES = BLOCK * 2;
constexpr uint32_t STORE_BYTES = 10000;          // 250 ms of data
constexpr uint32_t INTR_BYTES = BLOCK_BYTES;     // one DMA interrupt per block (25 ms)
constexpr int64_t RATE_MIN_US = 10LL * 1000000;  // first rate after 10 s
constexpr int64_t RATE_HALF_US = 600LL * 1000000;
constexpr int64_t RATE_MAX_US = 1200LL * 1000000;
constexpr int64_t SILENT_CHECK_US = 500000;
constexpr int64_t MIN_WAIT_US = 1500;            // blocked at least this long: timestamp is fresh
constexpr double SILENT_LOSS_SAMPLES = 200.0;
constexpr int RESTART_AFTER_TIMEOUTS = 3;

struct State {
    bool ready = false;
    uint8_t channel = 0;
    uint8_t buf[BLOCK_BYTES];
    uint32_t fill = 0;
    bool swap = OFS_ADC_PAIR_SWAP == 1 || (OFS_ADC_PAIR_SWAP == 2 && OFS_ADC_PAIR_SWAP_DEFAULT == 1);
    bool swapDecided = OFS_ADC_PAIR_SWAP != 2;
    int detectBlocks = 0;
    double detPlain = 0, detSwap = 0;
    int timeouts = 0;
    bool restartedGap = false;
    // rate
    uint64_t delivered = 0;  // samples since the rate windows were reset
    bool haveA = false, haveB = false, haveC = false, pendingLoss = false;
    int64_t tA = 0, tB = 0, tC = 0;
    uint64_t nA = 0, nB = 0, nC = 0;
    double rate = 0;         // latest value of the running window
    double pubRate = 0;      // value handed out: changes rarely, so f does not jump
    int64_t pubSpanUs = 0, lastPubUs = 0;
    double firstRate = 0;
    int64_t firstRateUs = 0;
    uint32_t chanErrors = 0;
    uint32_t lastChanLog = 0;
} g;

void resetRateWindows() {
    g.haveA = g.haveB = g.haveC = g.pendingLoss = false;
    g.delivered = 0;
}

// Allocates the driver once. Its buffers (about 21 KB in large blocks) are never
// given back: on a busy heap they might not be available a second time.
bool allocDriver() {
    adc_digi_init_config_t init = {};
    init.max_store_buf_size = STORE_BYTES;
    init.conv_num_each_intr = INTR_BYTES;
    init.adc1_chan_mask = 1u << g.channel;
    init.adc2_chan_mask = 0;
    esp_err_t r = adc_digi_initialize(&init);
    if (r != ESP_OK) { LOGE("adc", "initialize failed: %s", esp_err_to_name(r)); return false; }

    adc_digi_pattern_config_t pat = {};
    pat.atten = ADC_ATTEN_DB_12;
    pat.channel = g.channel;
    pat.unit = 0;                                 // ADC_NUM_1; not the legacy ADC_UNIT_1
    pat.bit_width = SOC_ADC_DIGI_MAX_BITWIDTH;    // 12 bits; not the legacy ADC_WIDTH_BIT_12
    adc_digi_configuration_t cfg = {};
    cfg.conv_limit_en = true;   // as in the IDF ESP32 example
    cfg.conv_limit_num = 250;
    cfg.pattern_num = 1;
    cfg.adc_pattern = &pat;
    cfg.sample_freq_hz = NOMINAL_RATE;
    cfg.conv_mode = ADC_CONV_SINGLE_UNIT_1;
    cfg.format = ADC_DIGI_OUTPUT_FORMAT_TYPE1;
    r = adc_digi_controller_configure(&cfg);
    if (r != ESP_OK) {
        LOGE("adc", "configure failed: %s", esp_err_to_name(r));
        adc_digi_deinitialize();
        return false;
    }
    return true;
}

bool startDriver() {
    esp_err_t r = adc_digi_start();
    if (r != ESP_OK) LOGE("adc", "start failed: %s", esp_err_to_name(r));
    return r == ESP_OK;
}

void stopDriver() {
    adc_digi_stop();
    uint32_t got;  // drop what is left in the ring buffer
    for (int i = 0; i < 64; i++)
        if (adc_digi_read_bytes(g.buf, BLOCK_BYTES, &got, 0) == ESP_ERR_TIMEOUT) break;
}

// Full restart after overflow or repeated timeouts. Alignment of the pairs and of
// the blocks is lost, so everything partial is dropped.
bool restartDriver(const char* why) {
    static uint32_t logged = 0;   // a dead ADC must not fill the log
    if (!logged || millis() - logged > 60000) { logged = millis(); LOGW("adc", "restart (%s)", why); }
    stopDriver();
    g.fill = 0;
    g.timeouts = 0;
    resetRateWindows();
    g.ready = startDriver();
    g.restartedGap = true;
    return g.ready;
}

// roughness of one block read in the given order
double roughness(const uint16_t* w, bool swap, int* minv, int* maxv) {
    int p1 = 0, p2 = 0;
    double acc = 0;
    int lo = 4095, hi = 0;
    for (size_t i = 0; i < BLOCK; i++) {
        int v = w[swap ? (i ^ 1) : i] & 0xFFF;
        if (v < lo) lo = v;
        if (v > hi) hi = v;
        if (i >= 2) { int d = v - 2 * p1 + p2; acc += (double)d * d; }
        p2 = p1; p1 = v;
    }
    *minv = lo;
    *maxv = hi;
    return acc;
}

void detectOrder(const uint16_t* w) {
    if (g.swapDecided) return;
    int lo, hi, lo2, hi2;
    double rp = roughness(w, false, &lo, &hi);
    double rs = roughness(w, true, &lo2, &hi2);
    if (hi - lo < 300) return;  // needs a clear signal
    g.detPlain += rp;
    g.detSwap += rs;
    if (++g.detectBlocks < 8) return;
    if (g.detSwap < 0.7 * g.detPlain) { g.swap = true; g.swapDecided = true; LOGI("adc", "pair order: swap"); }
    else if (g.detPlain < 0.7 * g.detSwap) { g.swap = false; g.swapDecided = true; LOGI("adc", "pair order: plain"); }
    if (!g.swapDecided) {
        LOGW("adc", "pair order: undecided, using %s", g.swap ? "swap" : "plain");
        g.detectBlocks = -80; g.detPlain = g.detSwap = 0;  // try again in 2 s
    }
}

}  // namespace

bool begin(uint8_t adc1Channel) {
    static bool allocated = false;
    if (g.ready) stopDriver();
    g.ready = false;
    g.channel = adc1Channel;
    if (!allocated && !(allocated = allocDriver())) return false;
    g.fill = 0;
    g.timeouts = 0;
    g.restartedGap = false;
    resetRateWindows();
    g.ready = startDriver();
    return g.ready;
}

Result read(uint16_t* out, size_t& n, uint32_t timeoutMs) {
    n = 0;
    if (!g.ready) { vTaskDelay(pdMS_TO_TICKS(timeoutMs < 20 ? timeoutMs : 20)); return Result::Timeout; }
    if (g.restartedGap) { g.restartedGap = false; return Result::Gap; }

    const int64_t tStart = esp_timer_get_time();
    int64_t waitedUs = 0;
    while (g.fill < BLOCK_BYTES) {
        int64_t elapsedMs = (esp_timer_get_time() - tStart) / 1000;
        int64_t left = (int64_t)timeoutMs - elapsedMs;
        if (left < 1) left = 1;
        uint32_t got = 0;
        int64_t t0 = esp_timer_get_time();
        esp_err_t r = adc_digi_read_bytes(g.buf + g.fill, BLOCK_BYTES - g.fill, &got, (uint32_t)left);
        waitedUs += esp_timer_get_time() - t0;
        if (r == ESP_ERR_INVALID_STATE) {
            restartDriver("overflow");
            return Result::Gap;
        }
        if (r == ESP_ERR_TIMEOUT) {
            g.fill += got;
            if (++g.timeouts >= RESTART_AFTER_TIMEOUTS) { restartDriver("no data"); return Result::Gap; }
            return Result::Timeout;
        }
        if (r != ESP_OK) {
            LOGE("adc", "read failed: %s", esp_err_to_name(r));
            restartDriver("read error");
            return Result::Gap;
        }
        g.fill += got;
        if (got == 0) {  // should not happen with a blocking read
            if ((esp_timer_get_time() - tStart) / 1000 >= (int64_t)timeoutMs) {
                if (++g.timeouts >= RESTART_AFTER_TIMEOUTS) { restartDriver("no data"); return Result::Gap; }
                return Result::Timeout;
            }
        }
    }
    const int64_t tNow = esp_timer_get_time();
    g.fill = 0;
    g.timeouts = 0;

    // decode: 16 bit words [15:12] channel, [11:0] data
    const uint16_t* w = reinterpret_cast<const uint16_t*>(g.buf);
    detectOrder(w);
    uint32_t bad = 0;
    for (size_t i = 0; i < BLOCK; i++) {
        uint16_t v = w[g.swap ? (i ^ 1) : i];
        out[i] = v & 0xFFF;
        if (((v >> 12) & 0xF) != g.channel) bad++;
    }
    n = BLOCK;
    if (bad) {
        g.chanErrors += bad;
        uint32_t up = (uint32_t)(tNow / 1000000);
        if (up - g.lastChanLog >= 60 || g.lastChanLog == 0) {
            g.lastChanLog = up ? up : 1;
            LOGW("adc", "channel bits differ in %u samples (total %u)", (unsigned)bad, (unsigned)g.chanErrors);
        }
    }

    // ---- sample count against esp_timer. Only timestamps of reads that really
    // waited are used: they were taken right after the DMA block was complete.
    g.delivered += BLOCK;
    bool gap = false;
    if (waitedUs >= MIN_WAIT_US) {
        if (!g.haveA) { g.haveA = true; g.tA = tNow; g.nA = g.delivered; }
        else {
            int64_t span = tNow - g.tA;
            if (span >= RATE_MIN_US) {
                g.rate = (double)(g.delivered - g.nA) * 1e6 / (double)span;
                // The endpoint timestamps jitter by a few hundred us: the relative error is
                // jitter/span. Publish only when the window has doubled (10, 20, 40 ... 640 s),
                // then once a minute, so the frequency does not wander with every block.
                // The first value needs two agreeing windows (5 s apart): samples lost right
                // after the start would otherwise shift it by a percent.
                bool agree = g.firstRate > 0 && fabs(g.rate / g.firstRate - 1.0) < 200e-6;
                if (g.pubRate == 0 && !agree) {
                    if (g.firstRate == 0 || tNow - g.firstRateUs >= 5000000) {
                        if (g.firstRate > 0) { LOGW("adc", "rate not stable yet: %.1f / %.1f Hz", g.firstRate, g.rate); resetRateWindows(); g.firstRate = 0; }
                        else { g.firstRate = g.rate; g.firstRateUs = tNow; }
                    }
                } else if (g.pubRate == 0 && tNow - g.firstRateUs < 5000000) {
                    // wait for the second window
                } else if (g.pubRate == 0 || span >= 2 * g.pubSpanUs ||
                    (span >= 600000000LL && tNow - g.lastPubUs >= 60000000LL)) {
                    if (g.pubRate == 0) LOGI("adc", "sample rate %.2f Hz", g.rate);
                    g.pubRate = g.rate;
                    g.pubSpanUs = span;
                    g.lastPubUs = tNow;
                }
            }
            if (!g.haveB && span >= RATE_HALF_US) { g.haveB = true; g.tB = tNow; g.nB = g.delivered; }
            if (g.haveB && span >= RATE_MAX_US) {
                g.tA = g.tB; g.nA = g.nB; g.haveB = false;
            }
        }
        if (g.pubRate > 0) {
            if (!g.haveC) { g.haveC = true; g.tC = tNow; g.nC = g.delivered; g.pendingLoss = false; }
            else if (tNow - g.tC >= SILENT_CHECK_US) {
                double expected = g.pubRate * (double)(tNow - g.tC) * 1e-6;
                double deficit = expected - (double)(g.delivered - g.nC);
                if (deficit > SILENT_LOSS_SAMPLES) {
                    if (g.pendingLoss) {
                        LOGW("adc", "silent sample loss, about %d samples", (int)deficit);
                        gap = true;
                        resetRateWindows();  // windows containing a gap are useless
                    } else {
                        g.pendingLoss = true;  // confirm with the next check
                    }
                } else {
                    g.pendingLoss = false;
                    g.tC = tNow; g.nC = g.delivered;
                }
            }
        }
    }
    return gap ? Result::Gap : Result::Ok;
}

float measuredRate() { return (float)g.pubRate; }
bool ready() { return g.ready; }

}  // namespace adc_sampler
