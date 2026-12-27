// Pushover notifications for up to three accounts. The alarm rules are those of MeshCore,
// see lib/notify. Sending needs TLS and its memory, so the Bluetooth connection of MeshCore
// pauses for these seconds.
#pragma once
#include "ofs_types.h"

namespace push_link {

void begin();
void service();                            // main loop, never blocks
void alarm(const ofs::AlarmTransition& t); // any task, never blocks
bool sendTest(int account);                // 0.., uses the stored settings; false: key or token missing

// How long (ms) a message has been waiting for the memory that Bluetooth uses, 0 = it is not.
uint32_t radioWantedMs();

}  // namespace push_link
