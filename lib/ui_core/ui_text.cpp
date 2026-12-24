#include "ui_text.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

namespace ui {

namespace {

const uint8_t kGlyphs[8][8] = {
    {0x00, 0x0E, 0x11, 0x04, 0x0A, 0x00, 0x04, 0x00},  // wifi
    {0x11, 0x1B, 0x15, 0x11, 0x11, 0x11, 0x11, 0x00},  // mqtt "M"
    {0x0E, 0x11, 0x15, 0x17, 0x11, 0x11, 0x0E, 0x00},  // clock
    {0x04, 0x16, 0x0D, 0x06, 0x0D, 0x16, 0x04, 0x00},  // BLE rune
    {0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F},  // solid block
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F},  // underline
    {0x08, 0x0C, 0x0E, 0x0F, 0x0E, 0x0C, 0x08, 0x00},  // cursor
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},  // partial bar (dynamic)
};

// Returns the LCD code for a Unicode code point, 0 if there is none.
uint8_t mapCp(uint32_t cp) {
    switch (cp) {
        case 0xE4: return 0xE1;  // ä
        case 0xF6: return 0xEF;  // ö
        case 0xFC: return 0xF5;  // ü
        case 0xDF: return 0xE2;  // ß
        case 0xB0: return 0xDF;  // °
        case 0xB5: return 0xE4;  // µ
        default: return 0;
    }
}

}  // namespace

bool validCell(uint8_t c) {
    if (c <= 7 || c == FULL_BLOCK) return true;
    if (c >= 0x20 && c <= 0x7D && c != 0x5C) return true;
    switch (c) { case 0xDF: case 0xE1: case 0xE2: case 0xE4: case 0xEF: case 0xF5: return true; }
    return false;
}

size_t toCells(const char* s, bool ascii, uint8_t* out, size_t max) {
    size_t n = 0;
    if (!s) return 0;
    auto emit = [&](uint8_t c) { if (n < max) out[n++] = c; };
    const uint8_t* p = (const uint8_t*)s;
    while (*p && n < max) {
        uint8_t b = *p;
        if (b < 0x80) {
            p++;
            if (b >= 1 && b <= 8) emit((uint8_t)(b - 1));
            else if (b == '\\') emit('/');
            else if (b == '~') emit('-');
            else if (b >= 0x20 && b < 0x7F) emit(b);
            else if (b == '\n' || b == '\t') emit(' ');
            else emit('?');
            continue;
        }
        uint32_t cp = 0; int len = 0;
        if ((b & 0xE0) == 0xC0) { cp = b & 0x1F; len = 2; }
        else if ((b & 0xF0) == 0xE0) { cp = b & 0x0F; len = 3; }
        else if ((b & 0xF8) == 0xF0) { cp = b & 0x07; len = 4; }
        bool ok = len > 0;
        for (int i = 1; ok && i < len; i++) {
            if ((p[i] & 0xC0) != 0x80) ok = false;   // also stops at the terminator
            else cp = (cp << 6) | (p[i] & 0x3F);
        }
        if (!ok) { p++; emit('?'); continue; }       // invalid: one byte -> '?'
        p += len;
        if (ascii) {
            switch (cp) {
                case 0xE4: emit('a'); emit('e'); continue;
                case 0xF6: emit('o'); emit('e'); continue;
                case 0xFC: emit('u'); emit('e'); continue;
                case 0xDF: emit('s'); emit('s'); continue;
                case 0xB0: emit('o'); continue;
                case 0xB5: emit('u'); continue;
            }
        } else if (uint8_t m = mapCp(cp)) { emit(m); continue; }
        switch (cp) {
            case 0xC4: emit('A'); emit('e'); break;
            case 0xD6: emit('O'); emit('e'); break;
            case 0xDC: emit('U'); emit('e'); break;
            default: emit('?'); break;
        }
    }
    return n;
}

void sanitize(char* dst, size_t n, const char* src) {
    if (!n) return;
    size_t i = 0;
    if (src) for (; src[i] && i + 1 < n; i++) {
        unsigned char c = (unsigned char)src[i];
        dst[i] = (c < 0x20 || c == 0x7F) ? '?' : (char)c;
    }
    dst[i] = 0;
}

void Screen::clear() {
    memset(cell, ' ', sizeof cell);
    memcpy(cg, kGlyphs, sizeof cg);
}

void Screen::clearRow(int row) {
    if (row >= 0 && row < ROWS) memset(cell[row], ' ', COLS);
}

void Screen::setCell(int row, int col, uint8_t code) {
    if (row >= 0 && row < ROWS && col >= 0 && col < COLS) cell[row][col] = code;
}

void Screen::put(int row, int col, const char* utf8, int width) {
    if (row < 0 || row >= ROWS || col < 0 || col >= COLS) return;
    int w = COLS - col;
    if (width >= 0 && width < w) w = width;
    uint8_t tmp[COLS];
    size_t n = toCells(utf8, ascii, tmp, (size_t)w);
    memcpy(&cell[row][col], tmp, n);
}

void Screen::line(int row, const char* utf8) { clearRow(row); put(row, 0, utf8); }

void Screen::center(int row, const char* utf8) {
    uint8_t tmp[COLS];
    size_t n = toCells(utf8, ascii, tmp, COLS);
    clearRow(row);
    if (row < 0 || row >= ROWS) return;
    size_t off = (COLS - n) / 2;
    memcpy(&cell[row][off], tmp, n);
}

void Screen::lr(int row, int col, int width, const char* left, const char* right) {
    if (row < 0 || row >= ROWS || col < 0 || width <= 0 || col + width > COLS) return;
    memset(&cell[row][col], ' ', (size_t)width);
    uint8_t r[COLS], l[COLS];
    size_t rn = toCells(right, ascii, r, (size_t)width);
    size_t ln = toCells(left, ascii, l, (size_t)width);
    size_t room = (size_t)width - rn - (rn ? 1 : 0);
    if (ln > room) ln = room;
    memcpy(&cell[row][col], l, ln);
    memcpy(&cell[row][col + width - (int)rn], r, rn);
}

void Screen::scroll(int row, int col, int width, const char* utf8, uint32_t nowMs, uint32_t epochMs) {
    if (row < 0 || row >= ROWS || col < 0 || width <= 0 || col + width > COLS) return;
    uint8_t tmp[160];
    size_t n = toCells(utf8, ascii, tmp, sizeof tmp);
    memset(&cell[row][col], ' ', (size_t)width);
    size_t off = 0;
    if (n > (size_t)width) {
        uint32_t t = nowMs - epochMs;
        if (t >= 1000) {
            uint32_t step = (t - 1000) / 500;
            uint32_t span = (uint32_t)(n - width);
            uint32_t k = step % (span + 4);
            off = k < 2 ? 0 : (k - 2 < span ? k - 2 : span);
        }
        n = (size_t)width;
    }
    memcpy(&cell[row][col], tmp + off, n);
}

void Screen::printf(int row, int col, const char* fmt, ...) {
    char buf[128];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    put(row, col, buf);
}

void Screen::linef(int row, const char* fmt, ...) {
    char buf[128];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    line(row, buf);
}

bool Screen::operator==(const Screen& o) const {
    return memcmp(cell, o.cell, sizeof cell) == 0 && memcmp(cg, o.cg, sizeof cg) == 0;
}

}  // namespace ui
