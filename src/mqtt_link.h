// MQTT in its own task. Connecting may block here; nobody else is affected.
#pragma once
#include "ofs_types.h"

namespace mqtt_link {

void begin();
// Never block. A full queue drops the oldest telemetry; alarms have their own queue.
void telemetry(const ofs::Estimate& est, uint64_t upMs, const ofs::AlarmEvent* active);
void alarm(const ofs::AlarmTransition& t);

}  // namespace mqtt_link
