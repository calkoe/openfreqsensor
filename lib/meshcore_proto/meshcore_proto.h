// MeshCore companion radio protocol (BLE frames), encoder/decoder and message
// texts. Pure C++, no Arduino dependency, host-tested.
// Frame layout verified against MeshCore examples/companion_radio/MyMesh.cpp
// (v1.19.0). All integers little endian. One GATT write = one frame.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "ofs_types.h"

namespace mcp {

constexpr size_t MAX_FRAME = 176;          // BaseSerialInterface.h
constexpr size_t MAX_CHANNEL_TEXT = 160;   // BaseChatMesh.h MAX_TEXT_LEN, incl. "<node>: "
constexpr size_t MAX_MSG = 120;            // our own limit for generated texts
constexpr size_t PUBKEY_PREFIX = 6;
constexpr uint8_t APP_PROTO_VER = 3;

enum : uint8_t {
    CMD_APP_START = 1, CMD_SEND_TXT_MSG = 2, CMD_SEND_CHANNEL_TXT_MSG = 3, CMD_GET_CONTACTS = 4,
    CMD_GET_DEVICE_TIME = 5, CMD_SYNC_NEXT_MESSAGE = 10, CMD_DEVICE_QUERY = 22, CMD_GET_CHANNEL = 31,
};
enum : uint8_t {
    RESP_OK = 0, RESP_ERR = 1, RESP_CONTACTS_START = 2, RESP_CONTACT = 3, RESP_END_OF_CONTACTS = 4,
    RESP_SELF_INFO = 5, RESP_SENT = 6, RESP_CURR_TIME = 9,
    RESP_CONTACT_MSG = 7, RESP_CHANNEL_MSG = 8, RESP_NO_MORE_MESSAGES = 10,
    RESP_CONTACT_MSG_V3 = 16, RESP_CHANNEL_MSG_V3 = 17,
    RESP_DEVICE_INFO = 13, RESP_CHANNEL_INFO = 18,
    PUSH_SEND_CONFIRMED = 0x82, PUSH_MSG_WAITING = 0x83,
};
enum : uint8_t { ERR_UNSUPPORTED = 1, ERR_NOT_FOUND = 2, ERR_TABLE_FULL = 3, ERR_BAD_STATE = 4,
                 ERR_FILE_IO = 5, ERR_ILLEGAL_ARG = 6 };

// ---- encoder: return the frame length, 0 if it does not fit / is invalid ----
size_t encDeviceQuery(uint8_t* out, size_t cap);
size_t encAppStart(uint8_t* out, size_t cap, const char* appName);
size_t encGetTime(uint8_t* out, size_t cap);
size_t encSyncNext(uint8_t* out, size_t cap);
size_t encGetContacts(uint8_t* out, size_t cap);
size_t encGetChannel(uint8_t* out, size_t cap, uint8_t idx);
size_t encChannelText(uint8_t* out, size_t cap, uint8_t idx, uint32_t time, const char* text, size_t len);
size_t encDirectText(uint8_t* out, size_t cap, uint8_t attempt, uint32_t time,
                     const uint8_t* pub6, const char* text, size_t len);

// ---- decoder ----
enum class Kind : uint8_t {
    Invalid,        // empty or too short for its code
    Ok, Err, DeviceInfo, SelfInfo, Time, ChannelInfo, Sent, SendConfirmed,
    ContactMsg, ChannelMsg, NoMoreMessages,
    ContactsStart, Contact, ContactsEnd,
    Push,           // other push (>= 0x80), ignorable
    Other,          // other response code, ignorable
};
struct Parsed {
    Kind kind = Kind::Invalid;
    uint8_t code = 0;        // first byte
    uint8_t err = 0;         // Err
    uint8_t fwVer = 0;       // DeviceInfo
    uint32_t time = 0;       // Time
    uint8_t chIdx = 0;       // ChannelInfo
    char chName[33] = "";    // ChannelInfo (the channel secret is deliberately not parsed)
    uint8_t flood = 0;       // Sent
    uint32_t ack = 0;        // Sent, SendConfirmed
    uint32_t timeoutMs = 0;  // Sent
    uint32_t rttMs = 0;      // SendConfirmed
    char nodeName[33] = "";  // SelfInfo (may be empty), Contact
    uint8_t from[PUBKEY_PREFIX] = {0};  // ContactMsg, Contact
    uint8_t advType = 0;     // Contact, 1 = person (others: repeater, room, sensor)
    uint8_t txtType = 0;     // ContactMsg, ChannelMsg: 0 = plain. ChannelMsg uses chIdx, both use time
    char text[48] = "";      // start of the message; commands are short
};
// False for Kind::Invalid. Never reads beyond len, tolerates any input.
bool decode(const uint8_t* data, size_t len, Parsed& out);

// How the sensor calls itself in messages: always contains "OpenFreqSensor", so that the
// project can be found. "FreqSensor-1A2B" -> "OpenFreqSensor-1A2B", "Cellar" -> "OpenFreqSensor Cellar".
constexpr size_t SENDER_LEN = 48;
void senderName(char* out, size_t cap, const char* deviceName);

// ---- texts: English, plain ASCII, <= MAX_MSG bytes, NUL terminated ----
struct TextCtx {
    const char* name = "";   // device name, shown as [senderName()]
    int32_t secOfDay = -1;   // local time of the event, -1 unknown (then omitted)
};
size_t buildAlarmText(char* out, size_t cap, const ofs::AlarmTransition& t, const TextCtx& ctx);
size_t buildTestText(char* out, size_t cap, const TextCtx& ctx);

// Answer to a frequency request.
struct FreqReport {
    struct Range { bool ok = false; float lo = 0, hi = 0; };
    bool valid = false;
    float hz = 0;
    Range m15, h1, h24;
    uint32_t dataS = 0;      // how far the data goes back; mentioned if less than 24 h
};
size_t buildFreqText(char* out, size_t cap, const FreqReport& r, const TextCtx& ctx);

// Requests, any case; in a channel the text starts with "<sender>: ".
enum class Query : uint8_t { None, Frequency, Rocof, Alarm, Limits, Status, Help, COUNT };
Query parseQuery(const char* text, bool channel);

struct RocofReport { bool valid = false; float rocof = 0, hz = 0, limit = 0; };
size_t buildRocofText(char* out, size_t cap, const RocofReport& r, const TextCtx& ctx);

// The running alarm, otherwise the newest one. any = false: none since the start.
struct AlarmReport { bool any = false; ofs::AlarmEvent event; uint32_t nowUp = 0; };
size_t buildAlarmReport(char* out, size_t cap, const AlarmReport& r, const TextCtx& ctx);

size_t buildLimitsText(char* out, size_t cap, const ofs::Limits& l, const TextCtx& ctx);

struct StatusReport {
    bool signal = false, wifi = false, mqttOn = false, mqttUp = false;
    int wifiRssi = 0;
    uint32_t upS = 0, heapFree = 0;
    const char* version = "";
};
size_t buildStatusText(char* out, size_t cap, const StatusReport& r, const TextCtx& ctx);
size_t buildHelpText(char* out, size_t cap, const TextCtx& ctx);

// Compares two names: 2 = equal, 1 = equal apart from ASCII case and outer blanks, 0 = different.
int nameMatch(const char* a, const char* b);

// Number of bytes of s[0..len) that fit into max without cutting a UTF-8 sequence.
size_t utf8Fit(const char* s, size_t len, size_t max);
// Copies src as plain ASCII (umlauts become ae/oe/ue/ss, other multi-byte
// sequences one '?', control characters a blank), at most cap-1 bytes. Returns length.
size_t toAscii(char* out, size_t cap, const char* src);

}  // namespace mcp
