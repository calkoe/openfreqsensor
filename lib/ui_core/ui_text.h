// 4x20 character screen for HD44780 (ROM A00). Pure C++, no Arduino.
// All text is UTF-8; it is converted to LCD codes BEFORE it is padded or
// truncated, so every row is always exactly 20 cells.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace ui {

constexpr int COLS = 20;
constexpr int ROWS = 4;

// Custom character slots (CGRAM). Inside strings use the octal macros below:
// byte 0x01..0x08 selects slot 0..7.
enum Glyph : uint8_t {
    G_WIFI = 0, G_MQTT = 1, G_CLOCK = 2, G_BLE = 3,
    G_BLOCK = 4, G_UNDERLINE = 5, G_CURSOR = 6, G_PARTIAL = 7,
};
constexpr uint8_t FULL_BLOCK = 0xFF;   // in the ROM font
#define UI_S_WIFI "\001"
#define UI_S_MQTT "\002"
#define UI_S_CLOCK "\003"
#define UI_S_BLE "\004"
#define UI_S_BLOCK "\005"
#define UI_S_UNDERLINE "\006"
#define UI_S_CURSOR "\007"
#define UI_S_PARTIAL "\010"

// Converts UTF-8 to LCD codes. Returns the number of cells written (<= max).
// ASCII mode writes ae/oe/ue/ss instead of the ROM umlauts.
size_t toCells(const char* utf8, bool ascii, uint8_t* out, size_t max);

// Replaces control bytes (incl. glyph escapes) in untrusted text with '?'.
void sanitize(char* dst, size_t n, const char* src);

struct Screen {
    uint8_t cell[ROWS][COLS];
    uint8_t cg[8][8];
    bool ascii = false;

    Screen() { clear(); }
    void clear();                                  // blank cells, default glyphs
    void clearRow(int row);
    // Writes at (row,col), clipped to `width` cells (-1 = to the end of the row). No padding.
    void put(int row, int col, const char* utf8, int width = -1);
    void line(int row, const char* utf8);          // whole row, padded
    void center(int row, const char* utf8);
    // Left text and right-aligned text inside [col, col+width); left is cut first.
    void lr(int row, int col, int width, const char* left, const char* right);
    void lr(int row, const char* left, const char* right) { lr(row, 0, COLS, left, right); }
    // Text longer than `width` scrolls after 1 s (step 500 ms, pauses at the ends).
    void scroll(int row, int col, int width, const char* utf8, uint32_t nowMs, uint32_t epochMs);
    void setCell(int row, int col, uint8_t code);
    void printf(int row, int col, const char* fmt, ...) __attribute__((format(printf, 4, 5)));
    void linef(int row, const char* fmt, ...) __attribute__((format(printf, 3, 4)));
    bool operator==(const Screen& o) const;
};

// Valid LCD code that the converter may emit (used by tests).
bool validCell(uint8_t c);

}  // namespace ui
