// System log: ring buffer in RTC RAM. Survives panic, watchdog and software
// resets, not power loss. Never touches flash. Safe from any task, NOT from
// ISRs. Never log passwords, tokens or PINs.
#pragma once
#include <Arduino.h>

namespace syslog {

enum class Level : uint8_t { Error, Warn, Info, Debug };

struct Line {
    uint32_t n;        // sequence number, continues across resets
    uint32_t up;       // uptime in seconds at the time of writing
    uint16_t boot;     // boot counter the line belongs to
    Level level;
    char tag[8];
    char msg[121];
};

void begin();  // first call in setup()
void write(Level level, const char* tag, const char* fmt, ...) __attribute__((format(printf, 3, 4)));

// Fetches the first line with number >= n. False if there is none.
// line.n > n means that older lines were overwritten.
bool next(uint32_t n, Line& line);
uint16_t bootCount();
uint16_t bootId();         // random, non-zero, new at every start: clients use it to detect restarts
uint32_t nextN();          // sequence number the next line will get
const char* resetReason();  // reason of the last reset, static string
bool lastResetWasCrash();
const char* levelName(Level l);

}  // namespace syslog

#define LOGE(tag, ...) syslog::write(syslog::Level::Error, tag, __VA_ARGS__)
#define LOGW(tag, ...) syslog::write(syslog::Level::Warn, tag, __VA_ARGS__)
#define LOGI(tag, ...) syslog::write(syslog::Level::Info, tag, __VA_ARGS__)
