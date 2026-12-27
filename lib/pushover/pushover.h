// Requests to and answers from the Pushover message API (https://pushover.net/api).
// Pure text handling, host-tested. The connection is made in src/push_link.cpp.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "ofs_types.h"

namespace pushover {

constexpr const char* HOST = "api.pushover.net";
constexpr size_t MAX_REQUEST = 2048;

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

// Complete HTTP request. Returns its length, 0 if it does not fit.
size_t buildRequest(char* out, size_t cap, const Message& m);

enum class Verdict : uint8_t { Sent, Rejected, Retry };   // Rejected: the same request can never succeed
// Judges the (possibly incomplete) HTTP answer. `err` gets a short text, empty if sent.
Verdict judge(const char* answer, char* err, size_t cap);

}  // namespace pushover
