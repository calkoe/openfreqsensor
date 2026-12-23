// Minimal HD44780 driver behind a PCF8574 I2C backpack (4-bit mode, ROM A00).
// Only the UI task may call it. Every call returns within ~50 ms.
#pragma once
#include <Arduino.h>
#include "ui_text.h"

namespace lcd {

// Starts the I2C bus (100 kHz, 20 ms timeout) and looks for the display at
// 0x27, then 0x3F. Returns true if one was found. A missing display is not an
// error: begin() / service() keep probing every 10 s.
bool begin();

// Sets the screen that should be visible (cheap, no I2C traffic).
void show(const ui::Screen& s);

// Does at most one I2C transaction (~10 ms): changed custom character or one
// run of changed cells. Also handles recovery, re-probing and the silent
// refresh (one row every 15 s, soft re-initialisation every 60 s).
void service(uint32_t nowMs);

bool isPresent();
bool idle();               // nothing left to send
uint32_t errors();         // failed I2C transactions since boot

}  // namespace lcd
