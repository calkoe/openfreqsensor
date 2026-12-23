// Pin assignment and fixed hardware parameters. Override with -D if needed.
#pragma once
#include <stdint.h>

#ifndef OFS_ADC_CHANNEL
#define OFS_ADC_CHANNEL 6        // ADC1 channel 6 = GPIO34
#endif
#ifndef OFS_PIN_UP
#define OFS_PIN_UP 23
#endif
#ifndef OFS_PIN_DOWN
#define OFS_PIN_DOWN 19
#endif
#ifndef OFS_PIN_MUTE
#define OFS_PIN_MUTE 18
#endif
#ifndef OFS_PIN_SDA
#define OFS_PIN_SDA 21
#endif
#ifndef OFS_PIN_SCL
#define OFS_PIN_SCL 22
#endif
#ifndef OFS_PIN_BUZZER
#define OFS_PIN_BUZZER 25
#endif

#ifndef OFS_VERSION
#define OFS_VERSION "2.0.0"
#endif

namespace board {
constexpr uint8_t ADC_CHANNEL = OFS_ADC_CHANNEL;
constexpr uint8_t PIN_UP = OFS_PIN_UP, PIN_DOWN = OFS_PIN_DOWN, PIN_MUTE = OFS_PIN_MUTE;
constexpr uint8_t PIN_SDA = OFS_PIN_SDA, PIN_SCL = OFS_PIN_SCL, PIN_BUZZER = OFS_PIN_BUZZER;
constexpr uint32_t CPU_MHZ = 240;

// Task layout: measurement and UI on core 1, everything that may wait for a
// network on core 0. Stack sizes in bytes.
constexpr int PRIO_MEASURE = 10, PRIO_NET = 3, PRIO_UI = 2, PRIO_MQTT = 2, PRIO_HTTP = 2, PRIO_MESH = 2;
}  // namespace board
