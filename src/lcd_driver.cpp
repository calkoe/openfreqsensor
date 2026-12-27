#include "lcd_driver.h"
#include <Wire.h>
#include <string.h>
#include "board.h"
#include "syslog.h"

namespace lcd {
namespace {

constexpr uint8_t RS = 0x01, EN = 0x04, BL = 0x08;
constexpr uint8_t ROW_OFF[4] = {0x00, 0x40, 0x14, 0x54};
constexpr size_t MAX_TX = 112;                 // below the 128 byte Wire buffer
constexpr uint32_t REPROBE_MS = 10000, REFRESH_STEP_MS = 5000;

uint8_t addr_ = 0;
bool present_ = false, wireUp_ = false;
uint8_t consecutive_ = 0;
uint32_t errors_ = 0, lastProbe_ = 0, lastRefresh_ = 0;
uint8_t refreshRow_ = 0;
bool resync_ = false;                          // a transfer failed half way

ui::Screen want_;
uint8_t shadow_[ui::ROWS][ui::COLS];
uint32_t unknown_[ui::ROWS];                   // bit per column: LCD content unknown
uint8_t shadowCg_[8][8];
uint8_t cgDirty_ = 0xFF;

// ---- encoding: every byte carries the backlight bit; E is pulsed per nibble.
// RS must be stable before E rises, but the port expander switches all outputs at once.
// So each byte starts with RS alone. Otherwise the first character after a command gets lost at times.
constexpr size_t NIBBLE = 3, BYTE = 5;
size_t putNibble(uint8_t* b, uint8_t nib, uint8_t rs, bool setup = true) {
    const uint8_t v = (uint8_t)((nib << 4) | BL | rs);
    size_t n = 0;
    if (setup) b[n++] = v;
    b[n++] = v | EN; b[n++] = v;
    return n;
}
size_t putByte(uint8_t* b, uint8_t val, uint8_t rs) {
    size_t n = putNibble(b, val >> 4, rs);
    return n + putNibble(b + n, val & 0x0F, rs, false);
}

void wireStart() {
    Wire.begin(board::PIN_SDA, board::PIN_SCL, 100000);
    Wire.setTimeOut(20);
    wireUp_ = true;
}

// Frees a slave that holds SDA low (interrupted transfer): up to 9 clocks, then STOP.
void recoverBus() {
    if (wireUp_) Wire.end();
    wireUp_ = false;
    pinMode(board::PIN_SDA, INPUT_PULLUP);
    pinMode(board::PIN_SCL, OUTPUT);
    digitalWrite(board::PIN_SCL, HIGH);
    delayMicroseconds(5);
    for (int i = 0; i < 9 && digitalRead(board::PIN_SDA) == LOW; i++) {
        digitalWrite(board::PIN_SCL, LOW); delayMicroseconds(5);
        digitalWrite(board::PIN_SCL, HIGH); delayMicroseconds(5);
    }
    pinMode(board::PIN_SDA, OUTPUT);               // STOP: SDA low -> high while SCL is high
    digitalWrite(board::PIN_SDA, LOW); delayMicroseconds(5);
    digitalWrite(board::PIN_SCL, HIGH); delayMicroseconds(5);
    digitalWrite(board::PIN_SDA, HIGH); delayMicroseconds(5);
    pinMode(board::PIN_SDA, INPUT_PULLUP);
    wireStart();
}

void markMissing(uint32_t now) {
    if (present_) LOGW("lcd", "Display no longer responds");
    present_ = false;
    consecutive_ = 0;
    lastProbe_ = now;
    recoverBus();
}

bool tx(const uint8_t* b, size_t n, uint32_t now) {
    Wire.beginTransmission(addr_);
    Wire.write(b, n);
    uint8_t err = Wire.endTransmission(true);
    if (err == 0) { consecutive_ = 0; return true; }
    errors_++;
    resync_ = true;
    if (++consecutive_ >= 3) markMissing(now);
    return false;
}

bool cmd(uint8_t c, uint32_t now, uint8_t waitMs = 0) {
    uint8_t b[BYTE];
    bool ok = tx(b, putByte(b, c, 0), now);
    if (ok && waitMs) delay(waitMs);
    return ok;
}

bool probe(uint8_t a) {
    Wire.beginTransmission(a);
    return Wire.endTransmission(true) == 0;
}

void allUnknown() {
    for (auto& u : unknown_) u = 0xFFFFF;
    cgDirty_ = 0xFF;
}

// 3,3,3,2 nibble sequence works from any state (8-bit, 4-bit, half a byte
// pending), so it also recovers a display that kept running through our reset.
bool initSeq(bool hard, uint32_t now) {
    const uint8_t seq[4] = {3, 3, 3, 2};
    const uint8_t wait[4] = {5, 1, 1, 1};
    for (int i = 0; i < 4; i++) {
        uint8_t b[NIBBLE];
        if (!tx(b, putNibble(b, seq[i], 0), now)) return false;
        delay(wait[i]);
    }
    if (!cmd(0x28, now)) return false;                  // 4 bit, 2 lines, 5x8
    if (hard) {
        if (!cmd(0x08, now)) return false;              // display off
        if (!cmd(0x01, now, 3)) return false;           // clear
    }
    if (!cmd(0x06, now)) return false;                  // increment, no shift
    if (!cmd(0x0C, now)) return false;                  // display on, no cursor
    resync_ = false;
    return true;
}

bool tryInit(uint32_t now) {
    uint8_t found = 0;
    if (probe(0x27)) found = 0x27;
    else if (probe(0x3F)) found = 0x3F;
    if (!found) return false;
    addr_ = found;
    consecutive_ = 0;
    if (!initSeq(true, now)) return false;
    allUnknown();
    present_ = true;
    LOGI("lcd", "Display found at 0x%02X", addr_);
    return true;
}

bool sendCg(uint32_t now) {
    for (int s = 0; s < 8; s++) {
        if (!(cgDirty_ & (1 << s))) continue;
        uint8_t b[9 * BYTE]; size_t n = putByte(b, (uint8_t)(0x40 | (s << 3)), 0);
        for (int k = 0; k < 8; k++) n += putByte(b + n, want_.cg[s][k] & 0x1F, RS);
        if (!tx(b, n, now)) return false;
        memcpy(shadowCg_[s], want_.cg[s], 8);
        cgDirty_ &= (uint8_t)~(1 << s);
        return true;                                    // one glyph per pass
    }
    return true;
}

bool cellDiffers(int r, int c) { return (unknown_[r] >> c & 1) || shadow_[r][c] != want_.cell[r][c]; }

// Sends the changed cells of the first row that has any. Returns false on error.
bool sendRow(uint32_t now) {
    for (int r = 0; r < ui::ROWS; r++) {
        uint8_t b[MAX_TX]; size_t n = 0; uint32_t cover = 0;
        for (int c = 0; c < ui::COLS;) {
            if (!cellDiffers(r, c)) { c++; continue; }
            if (n + 2 * BYTE > MAX_TX) break;
            n += putByte(b + n, (uint8_t)(0x80 | (ROW_OFF[r] + c)), 0);
            while (c < ui::COLS && n + BYTE <= MAX_TX) {
                bool d = cellDiffers(r, c);
                if (!d && !(c + 1 < ui::COLS && cellDiffers(r, c + 1))) break;   // gap of one cell is cheaper to rewrite
                n += putByte(b + n, want_.cell[r][c], RS);
                cover |= 1u << c; c++;
            }
        }
        if (!n) continue;
        if (!tx(b, n, now)) return false;
        for (int c = 0; c < ui::COLS; c++) if (cover >> c & 1) { shadow_[r][c] = want_.cell[r][c]; unknown_[r] &= ~(1u << c); }
        return true;
    }
    return true;
}

}  // namespace

bool begin() {
    memset(shadow_, 0, sizeof shadow_);
    memset(shadowCg_, 0, sizeof shadowCg_);
    allUnknown();
    wireStart();
    uint32_t now = millis();
    lastProbe_ = now; lastRefresh_ = now;
    for (int i = 0; i < 3 && !present_; i++) {
        delay(20);                                      // power-up time of the controller
        tryInit(now);
    }
    return present_;
}

void show(const ui::Screen& s) { want_ = s; }

bool isPresent() { return present_; }
uint32_t errors() { return errors_; }

void service(uint32_t now) {
    if (!present_) {
        if (now - lastProbe_ >= REPROBE_MS) { lastProbe_ = now; if (tryInit(now)) lastRefresh_ = now; }
        return;
    }
    for (int s = 0; s < 8; s++) if (memcmp(shadowCg_[s], want_.cg[s], 8)) cgDirty_ |= (uint8_t)(1 << s);

    // After a failed transfer the display may be half a byte off and take everything wrongly.
    if (resync_) {
        if (initSeq(false, now)) allUnknown();
        return;
    }
    // silent refresh against noise: one row per 5 s, soft re-init and glyphs every 20 s
    if (now - lastRefresh_ >= REFRESH_STEP_MS) {
        lastRefresh_ = now;
        if (refreshRow_ == 0) { if (!initSeq(false, now)) return; cgDirty_ = 0xFF; }
        unknown_[refreshRow_] = 0xFFFFF;
        refreshRow_ = (uint8_t)((refreshRow_ + 1) % ui::ROWS);
        return;
    }
    if (cgDirty_) { sendCg(now); return; }
    sendRow(now);
}

}  // namespace lcd
