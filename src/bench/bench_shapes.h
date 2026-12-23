// The answers of the controller's API (docs/spec/api.md) in the form of Benchlink's shared conventions
// for chargers, programs and recorders (docs/traits/README.md there, "Jobs"), so its ready-made panels
// and AI agents understand them. What the conventions do not name stays in the answer as it is.
#pragma once

#include <ArduinoJson.h>

#include <optional>

#include "bench_device.h"

namespace rdc::bench {

bool has_shape(Op op);
// Changes `d` in place. `progress`: 0..1 of the running program, where it is known.
void shape(Op op, JsonDocument& d, std::optional<float> progress);

}  // namespace rdc::bench
