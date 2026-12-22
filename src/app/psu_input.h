#pragma once

// The input source (PLAN 4.3): the seam between the USB-C reader (expansions/input_power.cpp) and
// the psu service, which turns the reading into the guard's power budget.

#include <optional>

#include "pd_sink.h"

// True while the owner chose the USB-C chip as the input source.
bool psu_service_input_uses_pd();

// One look at the chip: what it says, or nullopt when it did not answer. A lower power counts at once.
void psu_service_input_report(const rdc::PdDevice &dev, const std::optional<rdc::PdContract> &contract);
