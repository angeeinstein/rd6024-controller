// The guard: every setpoint passes it, whatever its source (PLAN section 3).
//
// It holds the hard limits (V max, I max, P max; by default the model's hardware limits), the
// input power budget (D10), the STOP latch, Local mode and the owner of the output. check()
// answers "may this source set these values now?" with accept, or a refusal of one of two
// kinds and a plain English sentence with the numbers:
//
//   conflict (HTTP 409, "not now"): STOP latched, Local mode, another owner holds the output,
//                                   or the model or a setpoint needed for the check is not
//                                   known yet
//   refused  (HTTP 422, "value refused"): above a limit or the power budget, or not a number
//
// The guard does not send anything. The caller turns an accepted request into writes. STOP
// always succeeds, from any source, with no preconditions.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "rd_models.h"

namespace rdc {

enum class Source : uint8_t { manual, charger, sequence, remote };
const char* source_name(Source s);  // "manual", "charger", "sequence", "remote"

enum class Verdict : uint8_t { accept, conflict, refused };
int http_status(Verdict v);  // 200, 409, 422

struct Limits {
  float v_max = 0;  // V
  float i_max = 0;  // A
  float p_max = 0;  // W
};
// The model's hardware limits (p_max = v_max * i_max, see Model::p_max).
Limits hardware_limits(const Model& model);

// The limits the owner set (kept in NVS by the firmware). A field without a value means "the
// hardware limit". The limits in force are min(user limit, hardware limit) per field.
struct UserLimits {
  std::optional<float> v_max;
  std::optional<float> i_max;
  std::optional<float> p_max;
};

// Setpoints, or a request to change some of them. Fields without a value are "unchanged" in a
// request and "not known" in the current state.
struct Setpoints {
  std::optional<float> v_set;
  std::optional<float> i_set;
  std::optional<bool> on;
};

struct Decision {
  Verdict verdict = Verdict::accept;
  // check(): the request as accepted. set_limits()/set_budget(): the setpoints that must be
  // lowered now (only the fields that change).
  Setpoints setpoints;
  std::array<char, 160> message{};  // empty when accepted

  bool ok() const { return verdict == Verdict::accept; }
  const char* text() const { return message.data(); }
  int http() const { return http_status(verdict); }
};

class Guard {
 public:
  // Before the model is known: every request except "output off" is a conflict (409), because
  // no limit can be checked yet.
  Guard() = default;
  // i_step: the current resolution in A (1 / divisor). Lowered currents are rounded down to it,
  // so that rounding to the register never ends above a limit.
  // v_step: the voltage resolution in V (1 / divisor); 0 = not known (no rounding).
  explicit Guard(const Limits& hardware, float i_step = 0.001f, float v_step = 0.0f);

  // The model was detected (or changed). The user limits stay; the limits in force become
  // min(user limit, new hardware limit).
  // The limits in force are rounded DOWN to these steps: a limit between two register steps
  // (12.006 V on a 10 mV supply) would otherwise let a setpoint encode above it, and the
  // corrective lowering would never reach a value at or below the limit.
  void set_hardware(const Limits& hardware, float i_step, float v_step = 0.0f);
  bool hardware_known() const { return hardware_known_; }
  const Limits& hardware() const { return hardware_; }
  // The limits in force (all 0 while the model is not known).
  const Limits& limits() const { return limits_; }
  const UserLimits& user_limits() const { return user_; }
  // Restores user limits saved earlier (e.g. from NVS at boot, before the model is known).
  // Values that are not numbers above 0 are dropped (= hardware limit).
  void restore_user_limits(const UserLimits& user);
  std::optional<float> budget_w() const { return budget_w_; }
  // The power a setpoint may ask for: min(P max, budget).
  float power_cap() const;

  // May `source` apply `request` now? `current` is the supply's state (setpoints and output) as
  // last read. Order of the checks: valid numbers, Local, STOP, owner, model known, limits,
  // power.
  //  - Each value in the request must be within its limit.
  //  - Switching the output on also needs the resulting V set and I set within the limits.
  //  - V set x I set after the request must be within power_cap(), unless the request does not
  //    raise the power (lowering is never refused for power).
  //  - A request with only "on": false is allowed while STOP is latched (the output is off).
  Decision check(Source source, const Setpoints& request, const Setpoints& current) const;

  // New user limits (each optional: unchanged). Above the hardware limit or not above 0: 422;
  // model not known yet: 409. Accepted: decision.setpoints holds the setpoints that must be
  // lowered to fit.
  Decision set_limits(std::optional<float> v_max, std::optional<float> i_max,
                      std::optional<float> p_max, const Setpoints& current);
  // The input power budget in W (nullopt: none). Same corrections as set_limits().
  Decision set_budget(std::optional<float> budget_w, const Setpoints& current);
  // The setpoints that must change for `current` to fit the limits and the budget: V above
  // V max is lowered to it, I above I max likewise, then I is lowered until V x I fits (the
  // voltage keeps priority, as the supply's own Max Power does). Empty when all fits or the
  // setpoints are not known.
  Setpoints enforce(const Setpoints& current) const;

  // STOP: always accepted, from any source. Latches until release_stop(). Ownership returns to
  // manual, because every engine stops. It also ends Local mode, as in the poll scheduler (the
  // STOP has to reach the supply).
  void stop() {
    stop_latched_ = true;
    owner_ = Source::manual;
    local_ = false;
  }
  void release_stop() { stop_latched_ = false; }  // the output stays off
  bool stop_latched() const { return stop_latched_; }

  // Local mode on is refused (409) while anyone but manual owns the output: the engine would
  // run unsupervised.
  Decision set_local(bool on);
  bool local() const { return local_; }

  Source owner() const { return owner_; }
  // Taking over is explicit. Refused in Local mode, while STOP is latched (for engines), and
  // while another source than manual owns the output.
  Decision take_ownership(Source source);
  // The owner gives the output back to manual. A non-owner changes nothing.
  void release_ownership(Source source) {
    if (source == owner_) owner_ = Source::manual;
  }

 private:
  void update_limits();

  bool hardware_known_ = false;
  Limits hardware_;
  UserLimits user_;
  Limits limits_;  // in force: min(user, hardware)
  float i_step_ = 0.001f;
  float v_step_ = 0.0f;
  std::optional<float> budget_w_;
  bool stop_latched_ = false;
  bool local_ = false;
  Source owner_ = Source::manual;
};

// Formats a number for messages: up to 3 decimals, trailing zeros dropped, at least one
// decimal ("12.0", "12.5", "0.125"). No printf with floats. Returns the characters written
// (without the terminating 0), which is always below size.
size_t format_number(float value, char* buf, size_t size);

}  // namespace rdc
