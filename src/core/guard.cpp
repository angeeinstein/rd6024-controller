#include "guard.h"

#include <cmath>
#include <cstring>

namespace rdc {

namespace {

// Products within this margin of the cap count as equal (float rounding of e.g. 12.0 x 5.0).
constexpr float kPowerEpsilonW = 1e-3f;

// Appends text and numbers to a Decision's message, cutting off at the end of the buffer.
class Msg {
 public:
  explicit Msg(std::array<char, 160>& buf) : buf_(buf) { buf_[0] = '\0'; }
  Msg& s(const char* text) {
    while (*text && len_ + 1 < buf_.size()) buf_[len_++] = *text++;
    buf_[len_] = '\0';
    return *this;
  }
  Msg& n(float value) {
    len_ += format_number(value, buf_.data() + len_, buf_.size() - len_);
    return *this;
  }

 private:
  std::array<char, 160>& buf_;
  size_t len_ = 0;
};

// "the charger", for "The output is controlled by ..."
const char* owner_phrase(Source s) {
  switch (s) {
    case Source::manual: return "manual control";
    case Source::charger: return "the charger";
    case Source::sequence: return "a sequence";
    case Source::remote: return "remote control (benchlink)";
  }
  return "another source";
}

bool valid(float x) { return std::isfinite(x) && x >= 0.0f; }

Decision conflict() {
  Decision d;
  d.verdict = Verdict::conflict;
  return d;
}

Decision refused() {
  Decision d;
  d.verdict = Verdict::refused;
  return d;
}

}  // namespace

const char* source_name(Source s) {
  switch (s) {
    case Source::manual: return "manual";
    case Source::charger: return "charger";
    case Source::sequence: return "sequence";
    case Source::remote: return "remote";
  }
  return "manual";
}

int http_status(Verdict v) {
  switch (v) {
    case Verdict::accept: return 200;
    case Verdict::conflict: return 409;
    case Verdict::refused: return 422;
  }
  return 500;
}

Limits hardware_limits(const Model& model) {
  Limits l;
  l.v_max = model.v_max;
  l.i_max = model.i_max;
  l.p_max = model.p_max();
  return l;
}

size_t format_number(float value, char* buf, size_t size) {
  if (buf == nullptr || size == 0) return 0;
  char tmp[32];
  size_t n = 0;
  if (!std::isfinite(value)) {
    const char* text = std::isnan(value) ? "nan" : (value > 0 ? "inf" : "-inf");
    while (*text) tmp[n++] = *text++;
  } else if (std::fabs(value) >= 1e15f) {
    // Too large for the milli count below (it would overflow a long long): "1.235e+20".
    double m = std::fabs(static_cast<double>(value));
    int e = static_cast<int>(std::floor(std::log10(m)));
    m /= std::pow(10.0, e);
    long long mm = std::llround(m * 1000.0);  // 1000 .. 10000
    if (mm >= 10000) {
      mm /= 10;
      ++e;
    }
    if (value < 0) tmp[n++] = '-';
    tmp[n++] = static_cast<char>('0' + mm / 1000);
    tmp[n++] = '.';
    tmp[n++] = static_cast<char>('0' + (mm / 100) % 10);
    tmp[n++] = static_cast<char>('0' + (mm / 10) % 10);
    tmp[n++] = static_cast<char>('0' + mm % 10);
    tmp[n++] = 'e';
    tmp[n++] = '+';
    if (e >= 10) tmp[n++] = static_cast<char>('0' + e / 10);
    tmp[n++] = static_cast<char>('0' + e % 10);
  } else {
    long long milli = std::llround(static_cast<double>(value) * 1000.0);
    if (milli < 0) {
      tmp[n++] = '-';
      milli = -milli;
    }
    const long long whole = milli / 1000;
    int frac = static_cast<int>(milli % 1000);
    char digits[24];
    size_t d = 0;
    long long w = whole;
    do {
      digits[d++] = static_cast<char>('0' + w % 10);
      w /= 10;
    } while (w > 0 && d < sizeof(digits));
    while (d > 0) tmp[n++] = digits[--d];
    tmp[n++] = '.';
    // Three decimals, then drop trailing zeros but keep one.
    char f[3] = {static_cast<char>('0' + frac / 100), static_cast<char>('0' + (frac / 10) % 10),
                 static_cast<char>('0' + frac % 10)};
    size_t keep = 3;
    while (keep > 1 && f[keep - 1] == '0') --keep;
    for (size_t k = 0; k < keep; ++k) tmp[n++] = f[k];
  }
  const size_t out = n < size - 1 ? n : size - 1;
  std::memcpy(buf, tmp, out);
  buf[out] = '\0';
  return out;
}

Guard::Guard(const Limits& hardware, float i_step, float v_step) { set_hardware(hardware, i_step, v_step); }

void Guard::set_hardware(const Limits& hardware, float i_step, float v_step) {
  hardware_ = hardware;
  hardware_known_ = true;
  if (i_step > 0) i_step_ = i_step;
  if (v_step > 0) v_step_ = v_step;
  update_limits();
}

namespace {
// Rounds down to a whole number of steps (step 0: unchanged). The allowance of 1/1000 step keeps
// a limit that is already on a step from dropping a whole step through float error (a float step
// of 0.001f is slightly more than 0.001, so 6.0 / step is 5999.9997). At most it lets a limit
// stand 1/1000 step (10 µV on a 10 mV supply) above the exact value, far below the resolution.
float floor_to_step(float value, float step) {
  if (!(step > 0)) return value;
  return static_cast<float>(std::floor(static_cast<double>(value) / step + 1e-3) * step);
}
}  // namespace

void Guard::update_limits() {
  if (!hardware_known_) {
    limits_ = Limits();
    return;
  }
  auto pick = [](const std::optional<float>& user, float hw) {
    return (user && *user < hw) ? *user : hw;
  };
  limits_.v_max = floor_to_step(pick(user_.v_max, hardware_.v_max), v_step_);
  limits_.i_max = floor_to_step(pick(user_.i_max, hardware_.i_max), i_step_);
  limits_.p_max = pick(user_.p_max, hardware_.p_max);
}

void Guard::restore_user_limits(const UserLimits& user) {
  auto keep = [](const std::optional<float>& v) {
    return (v && std::isfinite(*v) && *v > 0) ? v : std::nullopt;
  };
  user_.v_max = keep(user.v_max);
  user_.i_max = keep(user.i_max);
  user_.p_max = keep(user.p_max);
  update_limits();
}

float Guard::power_cap() const {
  if (budget_w_ && *budget_w_ < limits_.p_max) return *budget_w_;
  return limits_.p_max;
}

Decision Guard::check(Source source, const Setpoints& request, const Setpoints& current) const {
  // 1. Valid numbers.
  if (request.v_set && !valid(*request.v_set)) {
    Decision d = refused();
    Msg(d.message).s("The voltage setpoint must be a number of 0 V or more.");
    return d;
  }
  if (request.i_set && !valid(*request.i_set)) {
    Decision d = refused();
    Msg(d.message).s("The current setpoint must be a number of 0 A or more.");
    return d;
  }

  // 2. Local mode: nothing goes to the supply.
  if (local_) {
    Decision d = conflict();
    Msg(d.message).s("Local mode is on: the front panel is in use. Switch to Remote first.");
    return d;
  }

  // 3. STOP latched: only "output off" (which it already is) passes.
  const bool off_only = !request.v_set && !request.i_set && request.on && !*request.on;
  if (stop_latched_ && !off_only) {
    Decision d = conflict();
    Msg(d.message).s("STOP is active. Release STOP before changing the output.");
    return d;
  }

  // 4. Owner.
  if (source != owner_) {
    Decision d = conflict();
    if (owner_ == Source::manual)
      Msg(d.message).s("The output is under manual control. Take over first.");
    else
      Msg(d.message).s("The output is controlled by ").s(owner_phrase(owner_)).s(". Stop it first.");
    return d;
  }

  // 5. The model, and so every limit, must be known; only "output off" needs none.
  if (!hardware_known_ && !off_only) {
    Decision d = conflict();
    Msg(d.message).s("The supply's model is not known yet. Wait for the supply to answer, then try again.");
    return d;
  }

  // 6. Each requested value within its limit.
  if (request.v_set && *request.v_set > limits_.v_max) {
    Decision d = refused();
    Msg(d.message).n(*request.v_set).s(" V is above the limit of ").n(limits_.v_max).s(" V.");
    return d;
  }
  if (request.i_set && *request.i_set > limits_.i_max) {
    Decision d = refused();
    Msg(d.message).n(*request.i_set).s(" A is above the limit of ").n(limits_.i_max).s(" A.");
    return d;
  }

  const bool turning_on = request.on && *request.on;
  const bool touches_power = request.v_set || request.i_set || turning_on;
  if (touches_power) {
    const std::optional<float> v = request.v_set ? request.v_set : current.v_set;
    const std::optional<float> i = request.i_set ? request.i_set : current.i_set;
    if (!v || !i) {
      Decision d = conflict();
      Msg(d.message).s("The supply's setpoints are not known yet. Wait for the supply to answer, then try again.");
      return d;
    }
    // 7. Switching on: the setpoints that will apply must be within the limits too (they may
    // come from the front panel or from before the limits were lowered).
    if (turning_on && *v > limits_.v_max) {
      Decision d = refused();
      Msg(d.message).s("The voltage setpoint of ").n(*v).s(" V is above the limit of ").n(limits_.v_max)
          .s(" V. Lower it before switching the output on.");
      return d;
    }
    if (turning_on && *i > limits_.i_max) {
      Decision d = refused();
      Msg(d.message).s("The current setpoint of ").n(*i).s(" A is above the limit of ").n(limits_.i_max)
          .s(" A. Lower it before switching the output on.");
      return d;
    }
    // 8. Power: V set x I set within min(P max, budget), unless the request lowers it.
    const float p_new = *v * *i;
    const float cap = power_cap();
    const bool raises = turning_on || !current.v_set || !current.i_set ||
                        p_new > *current.v_set * *current.i_set + kPowerEpsilonW;
    if (p_new > cap + kPowerEpsilonW && raises) {
      Decision d = refused();
      Msg m(d.message);
      m.n(*v).s(" V \xC3\x97 ").n(*i).s(" A = ").n(p_new).s(" W is above ");  // U+00D7 ×
      if (budget_w_ && *budget_w_ < limits_.p_max)
        m.s("the input power budget of ");
      else
        m.s("the power limit of ");
      m.n(cap).s(" W.");
      return d;
    }
  }

  Decision d;
  d.setpoints = request;
  return d;
}

Setpoints Guard::enforce(const Setpoints& current) const {
  Setpoints fix;
  if (!current.v_set || !current.i_set) return fix;
  float v = *current.v_set;
  float i = *current.i_set;
  if (v > limits_.v_max) {
    v = limits_.v_max;
    fix.v_set = v;
  }
  if (i > limits_.i_max) {
    i = limits_.i_max;
    fix.i_set = i;
  }
  const float cap = power_cap();
  if (v > 0 && v * i > cap + kPowerEpsilonW) {
    // Round down to the current resolution (a small margin keeps 5.00 from becoming 4.99).
    const float steps = std::floor(cap / v / i_step_ + 1e-3f);
    i = steps * i_step_;
    if (v * i > cap + kPowerEpsilonW) i -= i_step_;
    if (i < 0) i = 0;
    fix.i_set = i;
  }
  return fix;
}

Decision Guard::set_limits(std::optional<float> v_max, std::optional<float> i_max,
                           std::optional<float> p_max, const Setpoints& current) {
  struct Item {
    std::optional<float> value;
    float hw;
    const char* what;
    const char* unit;
  };
  if (!hardware_known_) {
    Decision d = conflict();
    Msg(d.message).s("The supply's model is not known yet, so neither are its ratings. Wait for the supply to answer, then try again.");
    return d;
  }
  const Item items[] = {{v_max, hardware_.v_max, "voltage", " V"},
                        {i_max, hardware_.i_max, "current", " A"},
                        {p_max, hardware_.p_max, "power", " W"}};
  for (const Item& it : items) {
    if (!it.value) continue;
    if (!std::isfinite(*it.value) || *it.value <= 0) {
      Decision d = refused();
      Msg(d.message).s("The ").s(it.what).s(" limit must be a number above 0").s(it.unit).s(".");
      return d;
    }
    if (*it.value > it.hw) {
      Decision d = refused();
      Msg(d.message).n(*it.value).s(it.unit).s(" is above the supply's rating of ").n(it.hw).s(it.unit).s(".");
      return d;
    }
  }
  if (v_max) user_.v_max = *v_max;
  if (i_max) user_.i_max = *i_max;
  if (p_max) user_.p_max = *p_max;
  update_limits();
  Decision d;
  d.setpoints = enforce(current);
  return d;
}

Decision Guard::set_budget(std::optional<float> budget_w, const Setpoints& current) {
  if (budget_w && (!std::isfinite(*budget_w) || *budget_w <= 0)) {
    Decision d = refused();
    Msg(d.message).s("The input power budget must be a number above 0 W.");
    return d;
  }
  budget_w_ = budget_w;
  Decision d;
  d.setpoints = enforce(current);
  return d;
}

Decision Guard::set_local(bool on) {
  if (on && owner_ != Source::manual) {
    Decision d = conflict();
    Msg(d.message).s("The output is controlled by ").s(owner_phrase(owner_))
        .s(". Stop it before switching to Local mode: it would run unsupervised.");
    return d;
  }
  local_ = on;
  return Decision();
}

Decision Guard::take_ownership(Source source) {
  if (source == owner_) return Decision();
  if (local_) {
    Decision d = conflict();
    Msg(d.message).s("Local mode is on: the front panel is in use. Switch to Remote first.");
    return d;
  }
  if (stop_latched_ && source != Source::manual) {
    Decision d = conflict();
    Msg(d.message).s("STOP is active. Release STOP first.");
    return d;
  }
  if (owner_ != Source::manual) {
    Decision d = conflict();
    Msg(d.message).s("The output is controlled by ").s(owner_phrase(owner_)).s(". Stop it first.");
    return d;
  }
  owner_ = source;
  return Decision();
}

}  // namespace rdc
