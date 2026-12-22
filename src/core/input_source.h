// The input source (PLAN 4.3, D10, D23): where the supply's own power comes from, and what of it
// can be used at the output. The result is the guard's power budget.
//
// usable at the output = power of the source x usable share. The share covers the losses of the
// step-up converter (about 8 %) and of the supply (about 10 %), and a reserve of 10 %: 75 %.
//
// With a USB-C chip the power of the source follows what was agreed on:
//   less than before: at once, so the setpoints come down before the source switches off
//   more than before: after kRaiseMs, and then the least offered in that time, because sources
//     renegotiate in steps
//   the chip does not answer: the last value for kHoldMs, then kFallbackW (5 V x 3 A at most
//     can be drawn without an agreement), or the last value if that was less
//   nothing attached to the chip: kFallbackW
//   nothing known yet: the budget from before the change (none after a start) for kHoldMs, then
//     kFallbackW
//
// Portable, no clock: time is passed in.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

#include "pd_sink.h"

namespace rdc {

enum class InputKind : uint8_t { none = 0, manual = 1, usb_pd = 2 };
const char* input_kind_name(InputKind k);  // "none", "manual", "usb_pd"
std::optional<InputKind> input_kind_from(const char* name);

struct InputConfig {
  InputKind kind = InputKind::none;
  float source_w = 0;  // manual: the power of the source
  float usable_pct = 75;

  static constexpr float kMinW = 1, kMaxW = 5000;
  static constexpr float kMinPct = 10, kMaxPct = 100;
  // A sentence when a value is not possible, else true.
  bool valid(char* why, size_t len) const;
};

class InputSource {
 public:
  static constexpr int64_t kRaiseMs = 2000;
  static constexpr int64_t kHoldMs = 3000;
  static constexpr float kFallbackW = 15;

  struct State {
    bool active = false;             // a source is set (kind is not none)
    std::optional<float> source_w;   // power of the source; nullopt: not known yet
    std::optional<float> budget_w;   // usable at the output; nullopt: no budget in force
    bool fallback = false;           // the chip has not answered: kFallbackW is assumed
    bool operator==(const State& o) const {
      return active == o.active && source_w == o.source_w && budget_w == o.budget_w && fallback == o.fallback;
    }
  };

  void configure(int64_t now_ms, const InputConfig& c);
  const InputConfig& config() const { return cfg_; }

  // One look at the chip: what it says, or nullopt when it did not answer.
  void on_chip(int64_t now_ms, const PdDevice& dev, const std::optional<PdContract>& c);

  State state(int64_t now_ms) const;
  const PdDevice& device() const { return dev_; }

  // "USB-C PD 20.0 V 3.25 A", why another value is assumed, or "set by hand". Empty without a source.
  void text(int64_t now_ms, char* out, size_t len) const;

 private:
  InputConfig cfg_;
  PdDevice dev_;
  int64_t start_ms_ = 0;
  int64_t last_answer_ms_ = -1;       // -1: none yet
  std::optional<PdContract> in_use_;
  std::optional<PdContract> higher_;  // more than in_use_: the least seen since higher_since_ms_
  std::optional<float> carried_w_;    // the budget before the change to the chip, until it answers
  int64_t higher_since_ms_ = 0;
};

}  // namespace rdc
