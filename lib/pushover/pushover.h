// Requests to and answers from the Pushover message API (https://pushover.net/api).
// Pure text handling, host-tested. The connection is made in src/push_link.cpp.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "ofs_types.h"

namespace pushover {

constexpr const char* HOST = "api.pushover.net";
constexpr size_t MAX_REQUEST = 2560;

struct Message {
    const char* token = "";
    const char* user = "";
    const char* device = "";    // comma separated, empty: all devices
    const char* title = "";
    const char* text = "";
    int priority = 0;           // -2 .. 2
    uint32_t epoch = 0;         // time of the event, 0: time of arrival
};

// How loud alarms of level 1 and 2 are. Everything else has normal priority.
enum class Loud : uint8_t { Normal = 0, High = 1, Emergency = 2 };
int priorityFor(Loud l, const ofs::AlarmTransition& t);

constexpr size_t MAX_TEXT = 480;
// "Still active" message for a running alarm.
void buildUpdate(char* out, size_t cap, const ofs::AlarmEvent& e, uint32_t nowUp);

struct Stats {
    struct Range { bool ok = false; float lo = 0, hi = 0; };
    bool valid = false;         // hz and rocof are current values
    float hz = 0, rocof = 0;
    Range m15, h1, h24;
    unsigned alarms = 0;        // in the last 24 h
    uint32_t upS = 0;
};
void addStats(char* text, size_t cap, const Stats& s);   // appends some lines

// Complete HTTP request. Returns its length, 0 if it does not fit.
size_t buildRequest(char* out, size_t cap, const Message& m);

enum class Verdict : uint8_t { Sent, Rejected, Retry };   // Rejected: the same request can never succeed
// Judges the (possibly incomplete) HTTP answer. `err` gets a short text, empty if sent.
Verdict judge(const char* answer, char* err, size_t cap);

}  // namespace pushover
