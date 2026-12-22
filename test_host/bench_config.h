// How the benches read the simulated supply: the short reads, or with RDC_WIDE=1 as the firmware does
// on the real one (wide reads, about 105 ms for every answer). CTest runs the engines' tests both ways.
#pragma once

#include <cstdlib>

#include "poll_scheduler.h"

namespace rdtest {

inline bool wide_bench() {
  static const bool on = std::getenv("RDC_WIDE") != nullptr;
  return on;
}

inline rdc::SchedulerConfig bench_config() {
  rdc::SchedulerConfig c;
  if (wide_bench()) {
    c.wide = true;
    c.status_hz = 10.0f;
  }
  return c;
}

}  // namespace rdtest
