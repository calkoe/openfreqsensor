// Measurement task: ADC blocks -> estimator -> alarm engine -> consumers.
// Does nothing else and never blocks except in adc_sampler::read (max 200 ms).
#include "measure_task.h"
#include <Arduino.h>
#include <esp_task_wdt.h>
#include "adc_sampler.h"
#include "app_state.h"
#include "board.h"
#include "config_store.h"
#include "data_store.h"
#include "gridfreq.h"
#include "mesh_link.h"
#include "mqtt_link.h"
#include "push_link.h"
#include "syslog.h"

namespace {

constexpr uint32_t STACK_BYTES = 6144;
constexpr uint32_t READ_TIMEOUT_MS = 200;
constexpr uint32_t ADC_RETRY_MS = 5000;
constexpr uint32_t SYNTH_AFTER_MS = 500;   // no data for this long: feed "no signal"

StaticTask_t g_tcb;
StackType_t g_stack[STACK_BYTES / sizeof(StackType_t)];

gridfreq::FreqEstimator g_est;
gridfreq::AlarmEngine g_alarms;
gridfreq::SettleFilter g_settle;
config::Ref g_cfg;

struct Ctx {
    ofs::Limits lim;
    float appliedFs = 0;
    MeasureStatus st;
    uint16_t winMin = 4095, winMax = 0;
    uint64_t winStartMs = 0;
    uint64_t lastDataMs = 0;
    uint64_t synthIndex = 0;
    uint32_t synthCount = 0;
    int every = 5;
    bool paused = false;
    bool prevSuspect = false;
} c;

void publish() { app::measure.set(c.st); }

void applyRate(bool force) {
    float r = adc_sampler::measuredRate();
    float fs = r > 0 ? r * (1.0f + g_cfg->adcPpm * 1e-6f) : (float)adc_sampler::NOMINAL_RATE;
    if (force || fs != c.appliedFs) {
        g_est.configure(fs, c.lim.minAmp);
        g_alarms.setSampleRate(fs);
        c.appliedFs = fs;
    }
    c.st.sampleRate = r;
}

void applyConfig() {
    g_cfg = config::current();
    c.lim = g_cfg->limits();
    g_alarms.configure(c.lim);
    c.every = 20 / g_cfg->measRateHz();
    g_est.setDisplayEvery(c.every);
    store::setRate(g_cfg->measRateHz());
    applyRate(true);
}

void report(const ofs::AlarmTransition* tr, int n) {
    for (int i = 0; i < n; i++) {
        store::apply(tr[i]);
        mqtt_link::alarm(tr[i]);
        mesh_link::alarm(tr[i]);   // before Pushover, which makes MeshCore pause
        push_link::alarm(tr[i]);
        LOGI("alarm", "%s %s %s id=%u f=%.3f", tr[i].kind == ofs::Transition::Raised ? "raised" :
             tr[i].kind == ofs::Transition::Escalated ? "escalated" : "cleared",
             ofs::alarmTypeName(tr[i].event.type), ofs::severityName(tr[i].event.sev),
             (unsigned)tr[i].event.id, (double)tr[i].event.peakHz);
    }
}

// Standby: alarms end, nothing is evaluated or stored (the history shows a gap).
// The ADC keeps running, so its rate is known at once afterwards.
void setPaused(bool on) {
    c.paused = on;
    if (on) {
        ofs::AlarmTransition tr[3];
        report(tr, g_alarms.disarm(app::upS(), tr, 3));
        c.st.est = ofs::Estimate();
        publish();
    } else {
        g_est.restart();
        applyRate(true);
        g_settle.restart();
        c.lastDataMs = app::upMs();
    }
}

void handleEstimate(ofs::Estimate e) {
    const uint64_t upMs = app::upMs();
    // Without a measured sample rate the frequency can be off by percent, and far
    // from the nominal rate the estimator aliases into a plausible but wrong value.
    const float rate = adc_sampler::measuredRate();
    if (rate <= 0) e.flags = (e.flags & ~ofs::EST_VALID) | ofs::EST_GAP;  // not ready, not "no signal"
    else if (rate < 18000 || rate > 22000) { e.flags = 0; e.amplitude = 0; }

    g_settle.apply(e);

    ofs::AlarmTransition tr[4];
    report(tr, g_alarms.update(e, app::upS(), tr, 4));
    if (e.flags & ofs::EST_DISPLAY) {
        store::push(e, upMs);
        // Nothing goes to the broker before the first stable signal.
        if (g_alarms.armed()) mqtt_link::telemetry(e, upMs, g_alarms.current());
    }
    bool suspect = e.flags & ofs::EST_SUSPECT;
    if (suspect && !c.prevSuspect) c.st.suspects++;
    c.prevSuspect = suspect;
    c.st.est = e;
    c.st.estUpMs = upMs;
    publish();
}

void drainEstimator() {
    ofs::Estimate e;
    while (g_est.poll(e)) {
        c.synthIndex = e.sampleIndex;
        handleEstimate(e);
    }
}

void note(const uint16_t* s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (s[i] < c.winMin) c.winMin = s[i];
        if (s[i] > c.winMax) c.winMax = s[i];
    }
    uint64_t now = app::upMs();
    if (now - c.winStartMs >= 1000) {
        c.st.adcMin = c.winMin;
        c.st.adcMax = c.winMax;
        c.winMin = 4095;
        c.winMax = 0;
        c.winStartMs = now;
    }
}

// While the ADC delivers nothing the alarm logic must still run, otherwise a dead
// sensor would never raise "no signal". 20 Hz, no valid flag, amplitude 0.
void synthesize() {
    if (c.paused) return;
    uint64_t now = app::upMs();
    if (now - c.lastDataMs < SYNTH_AFTER_MS) return;
    static uint64_t lastSynth = 0;
    if (now - lastSynth < 50) return;
    lastSynth = now;
    c.synthIndex += 1000;
    c.synthCount++;
    ofs::Estimate e;
    e.sampleIndex = c.synthIndex;
    e.flags = (c.synthCount % c.every == 0) ? ofs::EST_DISPLAY : 0;
    handleEstimate(e);
}

void task(void*) {
    if (esp_task_wdt_add(nullptr) != ESP_OK) {
        esp_task_wdt_init(10, true);
        esp_task_wdt_add(nullptr);
    }
    uint32_t cfgGen = config::generation();
    applyConfig();

    bool adcOk = false;
    uint64_t lastTry = 0;
    bool firstTry = true;
    uint16_t buf[adc_sampler::BLOCK];
    c.winStartMs = app::upMs();
    c.lastDataMs = app::upMs();

    for (;;) {
        esp_task_wdt_reset();
        app::beat(TaskId::Measure);

        uint32_t gen = config::generation();
        if (gen != cfgGen) {
            cfgGen = gen;
            applyConfig();
        }
        if (app::standby() != c.paused) setPaused(!c.paused);

        if (!adcOk) {
            uint64_t now = app::upMs();
            if (firstTry || now - lastTry >= ADC_RETRY_MS) {
                firstTry = false;
                lastTry = now;
                adcOk = adc_sampler::begin(board::ADC_CHANNEL);
                if (adcOk) LOGI("measure", "ADC started, channel %u", (unsigned)board::ADC_CHANNEL);
                else LOGE("measure", "ADC init failed, retry in %u s", (unsigned)(ADC_RETRY_MS / 1000));
                c.lastDataMs = app::upMs();
            }
            if (!adcOk) {
                c.st.running = false;
                synthesize();
                publish();
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }
        }

        size_t n = 0;
        adc_sampler::Result r = adc_sampler::read(buf, n, READ_TIMEOUT_MS);
        applyRate(false);
        if (!adc_sampler::ready()) adcOk = false;  // retried above every ADC_RETRY_MS
        // Judged by data, not by return codes: a dead ADC also reports gaps.
        if (app::upMs() - c.lastDataMs > 1000) c.st.running = false;
        if (r == adc_sampler::Result::Timeout) {
            synthesize();
            publish();
            continue;
        }
        if (r == adc_sampler::Result::Gap) {
            c.st.overflows++;
            g_est.notifyGap(0);
            static uint32_t logged = 0;
            if (!logged || millis() - logged > 60000) { logged = millis(); LOGW("measure", "sample gap (%u so far)", (unsigned)c.st.overflows); }
        }
        if (n > 0) {
            c.st.running = true;
            c.lastDataMs = app::upMs();
            note(buf, n);
            if (!c.paused) g_est.push(buf, n);
        }
        drainEstimator();
    }
}

}  // namespace

namespace measure {

void begin() {
    TaskHandle_t h = xTaskCreateStaticPinnedToCore(task, "measure", STACK_BYTES / sizeof(StackType_t), nullptr,
                                                   board::PRIO_MEASURE, g_stack, &g_tcb, 1);
    app::registerTask(TaskId::Measure, h);
}

}  // namespace measure
