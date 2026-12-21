#pragma once

// The event ring for other C++ modules of the firmware (the recorder turns events into markers).

#include <cstddef>
#include <cstdint>

#include "events.h"

// Events with id > after_id, oldest first, at most max. Returns how many were copied. *last (when
// given) gets the newest id in the ring, so a reader that fell behind can skip ahead.
size_t psu_service_events_since(uint32_t after_id, rdc::Event *out, size_t max, uint32_t *last);
