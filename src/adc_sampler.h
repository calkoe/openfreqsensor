// Continuous ADC1 sampling via DMA. Used only by the measure task.
#pragma once
#include <Arduino.h>

namespace adc_sampler {

constexpr uint32_t NOMINAL_RATE = 20000;  // Hz
constexpr size_t BLOCK = 500;             // samples per read, 25 ms

enum class Result : uint8_t { Ok, Timeout, Gap };

bool begin(uint8_t adc1Channel);

// Blocks until BLOCK samples are available (max. timeoutMs). Samples are in
// chronological order, 12 bit. Gap: samples were lost before this block; the
// driver has been restarted if necessary and `n` may be 0.
Result read(uint16_t* out, size_t& n, uint32_t timeoutMs);

// Rate measured against esp_timer; 0 until about 15 s of gap-free data exist.
float measuredRate();

// False after a failed restart: call begin() again.
bool ready();

}  // namespace adc_sampler
