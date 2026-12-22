#include "program.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <new>
#include <type_traits>

#include "events.h"  // copy_text
#include "text_buf.h"

namespace rdc {

const char* step_kind_key(StepKind k) {
  switch (k) {
    case StepKind::set: return "set";
    case StepKind::ramp: return "ramp";
    case StepKind::hold: return "hold";
    case StepKind::wait_until: return "wait_until";
    case StepKind::repeat: return "repeat";
    case StepKind::measure: return "measure";
  }
  return "?";
}

namespace {

constexpr float kMaxSetpoint = 1000.0f;       // no RD60xx comes near; the supply check does the rest
constexpr int64_t kMaxForMs = 24LL * 3600 * 1000;
constexpr int64_t kMaxSettleMs = 3600LL * 1000;
// A measure step reads at least `samples` status reads, which come 8 to 9 times a second.
constexpr int64_t kSampleMs = 120;
// What a sweep's own time limit allows for: a supply read with the short requests, on a disturbed line.
constexpr int64_t kSampleBudgetMs = 250;

bool finite(float x) { return std::isfinite(x); }

// Problems go into the caller's array; all of them are counted.
struct Sink {
  ProgramProblem* out;
  size_t max;
  size_t n = 0;
  char dummy[160] = {};  // where problems beyond `max` are written (and dropped)
  TextBuf next() {
    char* buf = n < max && out != nullptr ? out[n].text : dummy;
    ++n;
    return TextBuf(buf, sizeof dummy);
  }
};

void step_name(TextBuf& t, size_t k, StepKind kind) {
  t.s("Step ").i(static_cast<long long>(k + 1)).s(" (").s(step_kind_key(kind)).s("): ");
}

void check_condition(const Condition& c, Sink& sink, const char* where) {
  if (c.for_ms < 0 || c.for_ms > kMaxForMs) sink.next().s(where).s("for_s must be 0 to 86400 s (one day).");
  if (c.what == Quantity::mode) return;
  if (!finite(c.value)) {
    sink.next().s(where).s("the value must be a number.");
    return;
  }
  if (is_temperature(c.what)) {
    if (c.value < kProbeMinC || c.value > kProbeMaxC)
      sink.next().s(where).s("a temperature must be from -40 to 125 \xC2\xB0" "C (what the probe can read).");
  } else if (c.value < 0 || c.value > 1e6f) {
    sink.next().s(where).s("the value must be from 0 to 1000000.");
  }
}

void check_conditions(const ConditionList& l, Sink& sink, const char* list) {
  if (l.count > kMaxConditions) {
    sink.next().s(list).s(": at most 8 conditions.");
    return;
  }
  for (size_t k = 0; k < l.count; ++k) {
    char where[48];
    TextBuf(where, sizeof where).s(list).s("[").i(static_cast<long long>(k)).s("]: ");
    check_condition(l.list[k], sink, where);
  }
}

// ---- walking a program -----------------------------------------------------------------------

struct WalkState {
  std::optional<float> v, i;
  bool on = false;
};

// Walks the flat list as it would run: a block twice (the second pass counts times - 1), so that
// the step from the end of a block back to its start is seen, nested blocks the same way.
struct Walker {
  const Program& p;
  const SupplyCaps* caps = nullptr;  // supply checks (else structure only)
  Sink* sink = nullptr;
  ProgramFacts facts;
  double duration_ms = 0;
  double rows = 0;
  std::array<bool, kMaxSteps> reported{};

  explicit Walker(const Program& prog) : p(prog) {}

  bool report(size_t k) {
    if (sink == nullptr || reported[k]) return false;
    reported[k] = true;
    return true;
  }

  void values(size_t k, const WalkState& st) {
    if (st.v) facts.v_max = std::fmax(facts.v_max, *st.v);
    if (st.i) facts.i_max = std::fmax(facts.i_max, *st.i);
    if (st.v && st.i) facts.p_max = std::fmax(facts.p_max, *st.v * *st.i);
    if (caps == nullptr || sink == nullptr || reported[k]) return;
    const Step& s = p.steps[k];
    const StepKind kind = s.kind;
    // V and I: the values this step sets; the power: what V x I becomes at this step.
    const bool sets_v = kind == StepKind::ramp ? !s.ramp_i : s.v.has_value();
    const bool sets_i = kind == StepKind::ramp ? s.ramp_i : s.i.has_value();
    if (sets_v && st.v && *st.v > caps->v_max + 1e-4f && report(k)) {
      TextBuf t = sink->next();
      step_name(t, k, kind);
      t.n(*st.v).s(" V is above the voltage limit of ").n(caps->v_max).s(" V.");
    } else if (sets_i && st.i && *st.i > caps->i_max + 1e-5f && report(k)) {
      TextBuf t = sink->next();
      step_name(t, k, kind);
      t.n(*st.i).s(" A is above the current limit of ").n(caps->i_max).s(" A.");
    } else if (st.v && st.i && caps->p_available && *st.v * *st.i > *caps->p_available + 1e-3f && report(k)) {
      TextBuf t = sink->next();
      step_name(t, k, kind);
      t.n(*st.v).s(" V x ").n(*st.i).s(" A = ").n(*st.v * *st.i).s(" W is above the power limit of ")
          .n(*caps->p_available).s(" W; lower V or I there.");
    }
  }

  // The register grid the sequencer rounds to (nearest step): the supply's, or the RD6024's 10 mV /
  // 10 mA when only the structure is checked.
  float v_grid() const { return caps != nullptr && caps->v_step > 0 ? caps->v_step : 0.01f; }
  float i_grid() const { return caps != nullptr && caps->i_step > 0 ? caps->i_step : 0.01f; }
  static float grid(float x, float step) {
    return static_cast<float>(static_cast<double>(std::llround(static_cast<double>(x) / step)) * step);
  }

  // Walks [b, e); returns whether it takes time (a hold, a wait_until, a measure, or a ramp that
  // moves). A repeat whose block takes no time in any pass is a problem (it would only spin).
  bool block(size_t b, size_t e, WalkState& st, double mult) {
    bool takes_time = false;
    size_t k = b;
    while (k < e && k < p.step_count) {
      const Step& s = p.steps[k];
      switch (s.kind) {
        case StepKind::repeat: {
          const size_t end = k + 1 + s.body;
          bool t = block(k + 1, end, st, mult);
          if (s.times > 1) t = block(k + 1, end, st, mult * (s.times - 1)) || t;
          if (!t && sink != nullptr && caps == nullptr && report(k)) {
            TextBuf m = sink->next();
            step_name(m, k, s.kind);
            m.s("its block needs a step that takes time (hold, wait_until, measure, or a ramp that moves).");
          }
          takes_time = takes_time || t;
          k = end;
          continue;
        }
        case StepKind::set:
          if (s.v) st.v = grid(*s.v, v_grid());
          if (s.i) st.i = grid(*s.i, i_grid());
          if (s.on) st.on = *s.on;
          values(k, st);
          break;
        case StepKind::ramp: {
          std::optional<float>& x = s.ramp_i ? st.i : st.v;
          const float step = s.ramp_i ? i_grid() : v_grid();
          const float to = grid(s.to, step);
          const bool moves = !x || std::llround(static_cast<double>(*x) / step) != std::llround(static_cast<double>(to) / step);
          if (moves) {
            takes_time = true;
            if (x && s.rate > 0) {
              duration_ms += mult * 1000.0 * std::fabs(static_cast<double>(to) - *x) / s.rate;
            } else if (s.rate <= 0) {
              duration_ms += mult * static_cast<double>(s.time_ms);
            }
          }
          x = to;
          values(k, st);
          break;
        }
        case StepKind::hold:
          takes_time = true;
          duration_ms += mult * static_cast<double>(s.time_ms);
          break;
        case StepKind::wait_until:
          takes_time = true;  // at least one tick: it decides on a reading after its start
          break;
        case StepKind::measure:
          takes_time = true;
          duration_ms += mult * static_cast<double>(s.time_ms + static_cast<int64_t>(s.samples) * kSampleMs);
          rows += mult;
          if (!st.on && caps == nullptr && report(k)) {
            TextBuf t = sink->next();
            step_name(t, k, s.kind);
            t.s("the output is off here; a measurement needs it on.");
          }
          break;
      }
      ++k;
    }
    return takes_time;
  }

  void run() {
    WalkState st;
    block(0, p.step_count, st, 1.0);
    facts.min_duration_ms = duration_ms > 9e18 ? INT64_MAX : static_cast<int64_t>(duration_ms);
    facts.rows = rows > 4e9 ? UINT32_MAX : static_cast<uint32_t>(rows);
    auto temps = [&](const Condition& c) {
      if (c.what == Quantity::temp) facts.uses_temp = true;
      if (c.what == Quantity::temp_int) facts.uses_temp_int = true;
    };
    for (size_t k = 0; k < p.abort_if.count && k < kMaxConditions; ++k) temps(p.abort_if.list[k]);
    for (size_t k = 0; k < p.stop_if.count && k < kMaxConditions; ++k) temps(p.stop_if.list[k]);
    for (size_t k = 0; k < p.step_count; ++k)
      if (p.steps[k].kind == StepKind::wait_until) temps(p.steps[k].cond);
  }
};

}  // namespace

// ---- validation -----------------------------------------------------------------------------------

size_t validate_program(const Program& p, ProgramProblem* out, size_t max) {
  Sink sink{out, max};
  if (p.name[0] == '\0') sink.next().s("The program needs a name.");
  if (p.max_duration_ms < kMinProgramMs || p.max_duration_ms > kMaxProgramMs)
    sink.next().s("max_duration_s must be from 1 s to 2595600 s (30 days and 1 hour).");
  check_conditions(p.abort_if, sink, "abort_if");
  check_conditions(p.stop_if, sink, "stop_if");
  if (p.step_count == 0) {
    sink.next().s("The program has no steps.");
    return sink.n;
  }
  if (p.step_count > kMaxSteps) {
    sink.next().s("The program has more than 256 steps (blocks included).");
    return sink.n;
  }
  {
    const Step& s0 = p.steps[0];
    if (s0.kind != StepKind::set || !s0.v || !s0.i)
      sink.next().s("Step 1 must be a set that gives both v and i: a program never starts from whatever the "
                    "supply's knobs were left at.");
  }

  // Blocks: each repeat's block lies inside the block around it; at most kMaxRepeatDepth deep.
  bool structure_ok = true;
  std::array<size_t, kMaxRepeatDepth + 1> ends{};
  size_t depth = 0;
  for (size_t k = 0; k < p.step_count; ++k) {
    while (depth > 0 && k >= ends[depth - 1]) --depth;
    const Step& s = p.steps[k];
    char where[40];
    TextBuf w(where, sizeof where);
    step_name(w, k, s.kind);
    switch (s.kind) {
      case StepKind::set:
        if (!s.v && !s.i && !s.on) sink.next().s(where).s("give at least one of v, i and on.");
        if ((s.v && !(finite(*s.v) && *s.v >= 0 && *s.v <= kMaxSetpoint)) ||
            (s.i && !(finite(*s.i) && *s.i >= 0 && *s.i <= kMaxSetpoint)))
          sink.next().s(where).s("v and i must be numbers from 0 to 1000.");
        break;
      case StepKind::ramp:
        if (!(finite(s.to) && s.to >= 0 && s.to <= kMaxSetpoint)) sink.next().s(where).s("the target must be from 0 to 1000.");
        if (!(finite(s.rate) && (s.rate == 0 || (s.rate >= kMinRampRate && s.rate <= kMaxSetpoint))))
          sink.next().s(where).s("rate must be from 0.000001 to 1000 per second.");
        else if (s.rate == 0 && (s.time_ms <= 0 || s.time_ms > kMaxStepMs))
          sink.next().s(where).s("time_s must be above 0 and at most 30 days.");
        break;
      case StepKind::hold:
        if (s.time_ms <= 0 || s.time_ms > kMaxStepMs) sink.next().s(where).s("time_s must be above 0 and at most 30 days.");
        break;
      case StepKind::wait_until:
        check_condition(s.cond, sink, where);
        if (s.time_ms <= 0 || s.time_ms > kMaxStepMs)
          sink.next().s(where).s("timeout_s must be above 0 and at most 30 days.");
        else if (s.cond.for_ms >= s.time_ms)
          sink.next().s(where).s("for_s must be shorter than timeout_s, or the wait can never end in time.");
        break;
      case StepKind::repeat:
        if (s.times < 1 || s.times > kMaxRepeatTimes) sink.next().s(where).s("times must be from 1 to 10000.");
        if (s.body < 1 || k + 1 + s.body > p.step_count || (depth > 0 && k + 1 + s.body > ends[depth - 1])) {
          sink.next().s(where).s("its block must hold at least one step and lie inside the program.");
          structure_ok = false;
        } else if (depth >= static_cast<size_t>(kMaxRepeatDepth)) {
          sink.next().s(where).s("repeats nest at most 4 deep.");
          structure_ok = false;
        } else {
          ends[depth++] = k + 1 + s.body;  // (whether its block takes time: the walk below)
        }
        break;
      case StepKind::measure:
        if (s.time_ms < 0 || s.time_ms > kMaxSettleMs) sink.next().s(where).s("settle_s must be from 0 to 3600 s.");
        if (s.samples < 1 || s.samples > kMaxSamples) sink.next().s(where).s("samples must be from 1 to 50.");
        break;
    }
  }
  if (!structure_ok) return sink.n;

  Walker w(p);
  w.sink = &sink;
  w.run();
  if (w.facts.rows > kMaxRows) {
    sink.next().s("The program would make ").i(static_cast<long long>(w.facts.rows))
        .s(" result rows; the table holds 256.");
  }
  if (w.facts.min_duration_ms > p.max_duration_ms && p.max_duration_ms >= kMinProgramMs) {
    sink.next().s("The steps alone take at least ").dur_ms(w.facts.min_duration_ms).s(", more than max_duration_s (")
        .dur_ms(p.max_duration_ms).s(").");
  }
  return sink.n;
}

size_t check_program_supply(const Program& p, const SupplyCaps& caps, ProgramProblem* out, size_t max) {
  Sink sink{out, max};
  Walker w(p);
  w.caps = &caps;
  w.sink = &sink;
  w.run();
  return sink.n;
}

ProgramFacts program_facts(const Program& p) {
  Walker w(p);
  w.run();
  return w.facts;
}

// ---- JSON: reading ----------------------------------------------------------------------------------

namespace {

struct Reader {
  const JsonDoc& d;
  Sink sink;
  Program* prog;  // nullptr when only conditions are read (parse_conditions)

  void problem(const char* path, const char* text) { sink.next().s(path).s(": ").s(text); }

  // A member, with null the same as missing (as the spec says).
  int get(int obj, const char* key) const {
    const int v = d.find(obj, key);
    return v >= 0 && d.type(v) == JsonType::null ? -1 : v;
  }

  void wrong_type(const char* path, const char* want, int tok) {
    TextBuf t = sink.next();
    t.s(path).s(": must be ").s(want).s(", not ").s(json_type_name(d.type(tok))).s(".");
  }

  // Unknown fields are refused: they are usually typos.
  bool only(int obj, const char* path, std::initializer_list<const char*> keys) {
    bool ok = true;
    for (int k = d.first(obj); k >= 0; k = d.next_pair(k, obj)) {
      bool known = false;
      for (const char* key : keys) known = known || d.equals(k, key);
      if (!known) {
        char name[40];
        d.string(k, name, sizeof name);
        TextBuf t = sink.next();
        t.s(path).s(": unknown field \"").s(name).s("\".");
        ok = false;
      }
    }
    return ok;
  }

  bool object(int tok, const char* path) {
    if (tok >= 0 && d.type(tok) == JsonType::object) return true;
    if (tok < 0) {
      problem(path, "missing.");
    } else {
      wrong_type(path, "an object", tok);
    }
    return false;
  }

  // A number field; nullopt when absent (or wrong, with a problem).
  std::optional<double> number(int obj, const char* key, const char* path, bool required) {
    const int v = get(obj, key);
    char p[96];
    TextBuf(p, sizeof p).s(path).s(".").s(key);
    if (v < 0 || d.type(v) == JsonType::null) {
      if (required) problem(p, "missing.");
      return std::nullopt;
    }
    double x = 0;
    if (d.type(v) == JsonType::number && !d.number(v, x)) {
      problem(p, "a number with too many digits (at most 39 characters).");
      return std::nullopt;
    }
    if (!d.number(v, x)) {
      wrong_type(p, "a number", v);
      return std::nullopt;
    }
    return x;
  }

  // Seconds to milliseconds; out-of-range values become -1 (validation refuses them).
  static int64_t ms(double s) {
    if (!(std::fabs(s) < 1e12)) return -1;
    return static_cast<int64_t>(std::llround(s * 1000.0));
  }
  static float f(double x) { return std::fabs(x) < 3e38 ? static_cast<float>(x) : NAN; }

  bool condition(int obj, const char* path, Condition& c, bool step_fields) {
    if (!object(obj, path)) return false;
    if (step_fields) {
      only(obj, path, {"what", "above", "below", "is", "for_s", "timeout_s", "on_timeout"});
    } else {
      only(obj, path, {"what", "above", "below", "is", "for_s"});
    }
    const int w = get(obj, "what");
    char key[16] = "";
    char p[96];
    TextBuf(p, sizeof p).s(path).s(".what");
    if (w < 0 || d.type(w) != JsonType::string || !d.string(w, key, sizeof key) || !quantity_from_key(key)) {
      problem(p, "must be one of v, i, p, temp, temp_int, ah, wh, mode.");
      return false;
    }
    c.what = *quantity_from_key(key);
    const int above = get(obj, "above"), below = get(obj, "below"), is = get(obj, "is");
    if (c.what == Quantity::mode) {
      char m[8] = "";
      if (above >= 0 || below >= 0) problem(path, "a mode condition takes \"is\", not above or below.");
      if (is < 0 || !d.string(is, m, sizeof m) || (std::strcmp(m, "cc") != 0 && std::strcmp(m, "cv") != 0)) {
        problem(path, "\"is\" must be \"cc\" or \"cv\".");
        return false;
      }
      c.mode = std::strcmp(m, "cc") == 0 ? OutputMode::cc : OutputMode::cv;
    } else {
      if (is >= 0) problem(path, "\"is\" is only for a mode condition.");
      if ((above >= 0) == (below >= 0)) {
        problem(path, "give either above or below.");
        return false;
      }
      c.above = above >= 0;
      const std::optional<double> v = number(obj, c.above ? "above" : "below", path, true);
      if (!v) return false;
      c.value = f(*v);
    }
    if (const std::optional<double> t = number(obj, "for_s", path, false)) c.for_ms = ms(*t);
    return true;
  }

  void conditions(int arr, const char* path, ConditionList& out) {
    if (arr < 0 || d.type(arr) == JsonType::null) return;
    if (d.type(arr) != JsonType::array) {
      wrong_type(path, "a list", arr);
      return;
    }
    size_t k = 0;
    for (int c = d.first(arr); c >= 0; c = d.next(c, arr), ++k) {
      char p[64];
      TextBuf(p, sizeof p).s(path).s("[").i(static_cast<long long>(k)).s("]");
      if (out.count >= kMaxConditions) {
        problem(path, "at most 8 conditions.");
        return;
      }
      Condition cond;
      if (condition(c, p, cond, false)) out.list[out.count++] = cond;
    }
  }

  // Appends the steps of the list `arr` (and their blocks) to prog.steps.
  void steps(int arr, const char* path, int depth) {
    if (arr < 0) {
      problem(path, "missing.");
      return;
    }
    if (d.type(arr) != JsonType::array) {
      wrong_type(path, "a list", arr);
      return;
    }
    size_t k = 0;
    for (int e = d.first(arr); e >= 0; e = d.next(e, arr), ++k) {
      char p[96];
      TextBuf(p, sizeof p).s(path).s("[").i(static_cast<long long>(k)).s("]");
      step(e, p, depth);
    }
  }

  void step(int obj, const char* path, int depth) {
    if (!object(obj, path)) return;
    if (d.tok(obj).size != 1) {
      problem(path, "a step is an object with one field, its kind: set, ramp, hold, wait_until, repeat or measure.");
      return;
    }
    const int key = d.first(obj), body = key + 1;
    char kind[16] = "";
    d.string(key, kind, sizeof kind);
    char p[128];
    TextBuf(p, sizeof p).s(path).s(".").s(kind);
    if (prog->step_count >= kMaxSteps) {
      problem(path, "more than 256 steps (blocks included).");
      return;
    }
    Step s;
    if (std::strcmp(kind, "set") == 0) {
      s.kind = StepKind::set;
      if (!object(body, p)) return;
      only(body, p, {"v", "i", "on"});
      if (const auto v = number(body, "v", p, false)) s.v = f(*v);
      if (const auto i = number(body, "i", p, false)) s.i = f(*i);
      const int on = get(body, "on");
      if (on >= 0) {
        bool b = false;
        if (d.boolean(on, b)) {
          s.on = b;
        } else {
          char q[140];
          TextBuf(q, sizeof q).s(p).s(".on");
          wrong_type(q, "true or false", on);
        }
      }
    } else if (std::strcmp(kind, "ramp") == 0) {
      s.kind = StepKind::ramp;
      if (!object(body, p)) return;
      only(body, p, {"v", "i", "rate", "time_s"});
      const bool hv = get(body, "v") >= 0, hi = get(body, "i") >= 0;
      if (hv == hi) {
        problem(p, "give either v or i: the target of the ramp.");
        return;
      }
      s.ramp_i = hi;
      if (const auto t = number(body, hi ? "i" : "v", p, true)) s.to = f(*t);
      const bool hr = get(body, "rate") >= 0, ht = get(body, "time_s") >= 0;
      if (hr == ht) {
        problem(p, "give either rate (per second) or time_s, not both.");
        return;
      }
      if (hr) {
        const auto r = number(body, "rate", p, true);
        // Below the slowest rate (also one too small for a float, 1e-46): -1, which validation
        // refuses with its sentence (0 would mean "by time").
        s.rate = r ? (*r >= kMinRampRate && *r <= 1e6 ? f(*r) : -1.0f) : -1.0f;
      } else if (const auto t = number(body, "time_s", p, true)) {
        s.time_ms = ms(*t);
      }
    } else if (std::strcmp(kind, "hold") == 0) {
      s.kind = StepKind::hold;
      if (!object(body, p)) return;
      only(body, p, {"time_s"});
      if (const auto t = number(body, "time_s", p, true)) s.time_ms = ms(*t);
    } else if (std::strcmp(kind, "wait_until") == 0) {
      s.kind = StepKind::wait_until;
      if (!condition(body, p, s.cond, true)) return;
      if (const auto t = number(body, "timeout_s", p, true)) s.time_ms = ms(*t);
      const int ot = get(body, "on_timeout");
      if (ot >= 0) {
        char v[8] = "";
        if (d.string(ot, v, sizeof v) && std::strcmp(v, "abort") == 0) {
          s.on_timeout = OnTimeout::abort;
        } else if (d.string(ot, v, sizeof v) && std::strcmp(v, "next") == 0) {
          s.on_timeout = OnTimeout::next;
        } else {
          problem(p, "on_timeout must be \"abort\" or \"next\".");
        }
      }
    } else if (std::strcmp(kind, "repeat") == 0) {
      s.kind = StepKind::repeat;
      if (!object(body, p)) return;
      only(body, p, {"times", "steps"});
      if (const auto t = number(body, "times", p, true)) {
        if (*t >= 1 && *t <= kMaxRepeatTimes && std::floor(*t) == *t) {
          s.times = static_cast<uint16_t>(*t);
        } else {
          problem(p, "times must be a whole number from 1 to 10000.");
        }
      }
      if (depth >= kMaxRepeatDepth) {
        problem(p, "repeats nest at most 4 deep.");
        return;
      }
      const size_t at = prog->step_count;
      prog->steps[prog->step_count++] = s;
      char q[140];
      TextBuf(q, sizeof q).s(p).s(".steps");
      steps(get(body, "steps"), q, depth + 1);
      prog->steps[at].body = static_cast<uint16_t>(prog->step_count - at - 1);
      return;
    } else if (std::strcmp(kind, "measure") == 0) {
      s.kind = StepKind::measure;
      if (!object(body, p)) return;
      only(body, p, {"settle_s", "samples"});
      s.time_ms = 500;
      s.samples = 3;
      if (const auto t = number(body, "settle_s", p, false)) s.time_ms = ms(*t);
      if (const auto n = number(body, "samples", p, false)) {
        if (*n >= 1 && *n <= kMaxSamples && std::floor(*n) == *n) {
          s.samples = static_cast<uint8_t>(*n);
        } else {
          problem(p, "samples must be a whole number from 1 to 50.");
        }
      }
    } else {
      problem(path, "unknown step; the kinds are set, ramp, hold, wait_until, repeat and measure.");
      return;
    }
    prog->steps[prog->step_count++] = s;
  }

  void top() {
    if (!object(0, "The program")) return;
    only(0, "The program", {"format", "name", "notes", "max_duration_s", "end", "abort_if", "stop_if", "steps"});
    const auto fmt = number(0, "format", "The program", true);
    if (fmt && *fmt != kProgramFormat) problem("format", "must be 1 (this firmware reads format 1).");
    const int name = get(0, "name");
    if (name < 0 || d.type(name) != JsonType::string) {
      problem("name", "missing (text, at most 63 bytes).");
    } else if (!d.string(name, prog->name, sizeof prog->name)) {
      problem("name", "longer than 63 bytes.");
    }
    const int notes = get(0, "notes");
    if (notes >= 0 && d.type(notes) != JsonType::string && d.type(notes) != JsonType::null)
      wrong_type("notes", "text", notes);
    if (const auto m = number(0, "max_duration_s", "The program", true)) prog->max_duration_ms = ms(*m);
    const int end = get(0, "end");
    if (end >= 0) {
      if (d.equals(end, "off")) {
        prog->end = EndState::off;
      } else if (d.equals(end, "hold")) {
        prog->end = EndState::hold;
      } else {
        problem("end", "must be \"off\" or \"hold\".");
      }
    }
    conditions(get(0, "abort_if"), "abort_if", prog->abort_if);
    conditions(get(0, "stop_if"), "stop_if", prog->stop_if);
    steps(get(0, "steps"), "steps", 0);
  }
};

}  // namespace

// Built in place: `p = Program()` would first build a whole second Program (about 19 KB) on the
// stack, more than the 8 KB stack of the task that loads the built-in programs at start-up.
static_assert(std::is_trivially_destructible<Program>::value, "reset_program() builds over the old one");
void reset_program(Program& p) { ::new (static_cast<void*>(&p)) Program(); }

size_t parse_program(const char* json, size_t len, JsonToken* tokens, size_t max_tokens, Program& out,
                     ProgramProblem* problems, size_t max_problems) {
  reset_program(out);
  JsonDoc doc;
  if (!doc.parse(json, len, tokens, max_tokens)) {
    if (problems != nullptr && max_problems > 0)
      TextBuf(problems[0].text, sizeof problems[0].text).s("Not valid JSON: ").s(doc.error()).s(".");
    return 1;
  }
  Reader r{doc, Sink{problems, max_problems}, &out};
  r.top();
  if (r.sink.n > 0) return r.sink.n;
  return validate_program(out, problems, max_problems);
}

size_t parse_conditions(const char* json, size_t len, JsonToken* tokens, size_t max_tokens, const char* path,
                        ConditionList& out, ProgramProblem* problems, size_t max_problems) {
  out = ConditionList();
  JsonDoc doc;
  if (!doc.parse(json, len, tokens, max_tokens)) {
    if (problems != nullptr && max_problems > 0)
      TextBuf(problems[0].text, sizeof problems[0].text).s(path).s(": not valid JSON: ").s(doc.error()).s(".");
    return 1;
  }
  Reader r{doc, Sink{problems, max_problems}, nullptr};
  r.conditions(0, path, out);
  return r.sink.n;
}

// ---- JSON: writing ----------------------------------------------------------------------------------

namespace {

struct Out {
  char* buf;
  size_t size;
  size_t len = 0;
  bool overflow = false;

  void c(char ch) {
    if (len + 1 < size) {
      buf[len++] = ch;
    } else {
      overflow = true;
    }
  }
  void s(const char* t) {
    while (*t) c(*t++);
  }
  void str(const char* t) {
    c('"');
    for (; *t; ++t) {
      const unsigned char ch = static_cast<unsigned char>(*t);
      if (ch == '"' || ch == '\\') {
        c('\\');
        c(static_cast<char>(ch));
      } else if (ch < 0x20) {
        static const char hex[] = "0123456789abcdef";
        s("\\u00");
        c(hex[ch >> 4]);
        c(hex[ch & 15]);
      } else {
        c(static_cast<char>(ch));
      }
    }
    c('"');
  }
  // The shortest text that reads back as exactly the same value (%.Ng, N from 6 up): nothing is
  // lost (a rate of 0.0000002 stays), and 0.1f is written "0.1", not "0.100000001".
  void num(double x) {
    if (!std::isfinite(x)) {
      s("null");
      return;
    }
    char tmp[40];
    for (int digits = 6; digits <= 17; ++digits) {
      std::snprintf(tmp, sizeof tmp, "%.*g", digits, x);
      if (std::strtod(tmp, nullptr) == x) break;
    }
    s(tmp);
  }
  void num(float x) {
    if (!std::isfinite(x)) {
      s("null");
      return;
    }
    char tmp[40];
    for (int digits = 6; digits <= 9; ++digits) {
      std::snprintf(tmp, sizeof tmp, "%.*g", digits, static_cast<double>(x));
      if (std::strtof(tmp, nullptr) == x) break;
    }
    s(tmp);
  }
  void num(int x) { num(static_cast<double>(x)); }
  void key(const char* k) {
    str(k);
    s(": ");
  }
};

void write_condition(Out& o, const Condition& c, bool open_only) {
  if (!open_only) o.c('{');
  o.key("what");
  o.str(quantity_key(c.what));
  if (c.what == Quantity::mode) {
    o.s(", ");
    o.key("is");
    o.str(c.mode == OutputMode::cc ? "cc" : "cv");
  } else {
    o.s(", ");
    o.key(c.above ? "above" : "below");
    o.num(c.value);
  }
  if (c.for_ms > 0) {
    o.s(", ");
    o.key("for_s");
    o.num(static_cast<double>(c.for_ms) / 1000.0);
  }
  if (!open_only) o.c('}');
}

void write_conditions(Out& o, const char* name, const ConditionList& l) {
  if (l.count == 0) return;
  o.s(",\n  ");
  o.key(name);
  o.c('[');
  for (size_t k = 0; k < l.count; ++k) {
    if (k > 0) o.s(", ");
    write_condition(o, l.list[k], false);
  }
  o.c(']');
}

void indent(Out& o, int n) {
  for (int k = 0; k < n; ++k) o.s("  ");
}

void write_steps(Out& o, const Program& p, size_t b, size_t e, int level) {
  o.c('[');
  bool first = true;
  size_t k = b;
  while (k < e && k < p.step_count) {
    const Step& s = p.steps[k];
    if (!first) o.c(',');
    first = false;
    o.c('\n');
    indent(o, level + 1);
    o.s("{");
    o.key(step_kind_key(s.kind));
    o.c('{');
    switch (s.kind) {
      case StepKind::set: {
        bool any = false;
        if (s.v) {
          o.key("v");
          o.num(*s.v);
          any = true;
        }
        if (s.i) {
          if (any) o.s(", ");
          o.key("i");
          o.num(*s.i);
          any = true;
        }
        if (s.on) {
          if (any) o.s(", ");
          o.key("on");
          o.s(*s.on ? "true" : "false");
        }
        break;
      }
      case StepKind::ramp:
        o.key(s.ramp_i ? "i" : "v");
        o.num(s.to);
        o.s(", ");
        if (s.rate > 0) {
          o.key("rate");
          o.num(s.rate);
        } else {
          o.key("time_s");
          o.num(static_cast<double>(s.time_ms) / 1000.0);
        }
        break;
      case StepKind::hold:
        o.key("time_s");
        o.num(static_cast<double>(s.time_ms) / 1000.0);
        break;
      case StepKind::wait_until:
        write_condition(o, s.cond, true);
        o.s(", ");
        o.key("timeout_s");
        o.num(static_cast<double>(s.time_ms) / 1000.0);
        o.s(", ");
        o.key("on_timeout");
        o.str(s.on_timeout == OnTimeout::next ? "next" : "abort");
        break;
      case StepKind::repeat:
        o.key("times");
        o.num(s.times);
        o.s(", ");
        o.key("steps");
        write_steps(o, p, k + 1, k + 1 + s.body, level + 1);
        break;
      case StepKind::measure:
        o.key("settle_s");
        o.num(static_cast<double>(s.time_ms) / 1000.0);
        o.s(", ");
        o.key("samples");
        o.num(s.samples);
        break;
    }
    o.s("}}");
    k += s.kind == StepKind::repeat ? 1 + s.body : 1;
  }
  o.c('\n');
  indent(o, level);
  o.c(']');
}

}  // namespace

size_t write_program_json(const Program& p, char* buf, size_t size) {
  if (buf == nullptr || size == 0) return 0;
  Out o{buf, size};
  o.s("{\n  ");
  o.key("format");
  o.num(kProgramFormat);
  o.s(",\n  ");
  o.key("name");
  o.str(p.name);
  o.s(",\n  ");
  o.key("max_duration_s");
  o.num(static_cast<double>(p.max_duration_ms) / 1000.0);
  o.s(",\n  ");
  o.key("end");
  o.str(p.end == EndState::hold ? "hold" : "off");
  write_conditions(o, "abort_if", p.abort_if);
  write_conditions(o, "stop_if", p.stop_if);
  o.s(",\n  ");
  o.key("steps");
  write_steps(o, p, 0, p.step_count, 1);
  o.s("\n}\n");
  if (o.overflow) {
    buf[0] = '\0';
    return 0;
  }
  buf[o.len] = '\0';
  return o.len;
}

// ---- builders -------------------------------------------------------------------------------------

namespace {

bool refuse(char* why, size_t len, const char* text) {
  copy_text(why, len, text);
  return false;
}

Step set_step(std::optional<float> v, std::optional<float> i, std::optional<bool> on) {
  Step s;
  s.kind = StepKind::set;
  s.v = v;
  s.i = i;
  s.on = on;
  return s;
}

bool positive(float x) { return std::isfinite(x) && x > 0; }

// The builders' programs pass validate_program(); a problem here is a bug or a value out of range.
bool finish(Program& out, char* why, size_t len) {
  ProgramProblem pr[1];
  if (validate_program(out, pr, 1) == 0) return true;
  copy_text(why, len, pr[0].text);
  return false;
}

}  // namespace

bool build_soft_start(float v, float i, int64_t ramp_ms, Program& out, char* why, size_t len) {
  reset_program(out);
  if (!positive(v) || !positive(i)) return refuse(why, len, "The voltage and the current limit must be above 0.");
  if (ramp_ms < 100 || ramp_ms > 3600 * 1000) return refuse(why, len, "The ramp time must be from 0.1 s to 1 hour.");
  TextBuf(out.name, sizeof out.name).s("Soft start to ").n(v).s(" V");
  out.end = EndState::hold;
  out.max_duration_ms = ramp_ms + 60 * 1000;
  out.steps[0] = set_step(0.0f, i, true);
  Step r;
  r.kind = StepKind::ramp;
  r.to = v;
  r.time_ms = ramp_ms;
  out.steps[1] = r;
  out.step_count = 2;
  return finish(out, why, len);
}

bool build_timed_output(float v, float i, int64_t on_ms, Program& out, char* why, size_t len) {
  reset_program(out);
  if (!std::isfinite(v) || v < 0 || !positive(i)) return refuse(why, len, "The voltage must be 0 or more and the current limit above 0.");
  if (on_ms < 1000 || on_ms > kMaxStepMs) return refuse(why, len, "The time must be from 1 s to 30 days.");
  TextBuf t(out.name, sizeof out.name);
  t.s("On for ").dur_ms(on_ms);
  out.end = EndState::off;
  out.max_duration_ms = on_ms + 60 * 1000;
  out.steps[0] = set_step(v, i, true);
  Step h;
  h.kind = StepKind::hold;
  h.time_ms = on_ms;
  out.steps[1] = h;
  out.step_count = 2;
  return finish(out, why, len);
}

bool build_sweep(const SweepSpec& s, Program& out, char* why, size_t len) {
  reset_program(out);
  // Bounded before any arithmetic: from, to and the step within what a setpoint can be, and the
  // number of points counted in double (a huge span over a tiny step would overflow an integer).
  if (!std::isfinite(s.from) || !std::isfinite(s.to) || s.from < 0 || s.to < 0 || s.from > kMaxSetpoint ||
      s.to > kMaxSetpoint)
    return refuse(why, len, "From and to must be numbers from 0 to 1000.");
  if (!positive(s.step) || s.step > kMaxSetpoint) return refuse(why, len, "The step must be above 0 and at most 1000.");
  if (static_cast<double>(std::fabs(s.to - s.from)) / s.step > static_cast<double>(kMaxSteps / 2)) {
    char text[160];
    TextBuf(text, sizeof text).s("That is more than 128 points; a sweep has at most 128. Use a larger step.");
    return refuse(why, len, text);
  }
  if (!positive(s.limit))
    return refuse(why, len, s.of_i ? "The voltage limit must be above 0." : "The current limit must be above 0.");
  if (s.samples < 1 || s.samples > kMaxSamples) return refuse(why, len, "Samples must be from 1 to 50.");
  if (s.settle_ms < 0 || s.settle_ms > kMaxSettleMs) return refuse(why, len, "The settle time must be from 0 to 3600 s.");
  const float span = std::fabs(s.to - s.from);
  const double n_exact = static_cast<double>(span) / s.step;
  size_t points = static_cast<size_t>(std::floor(n_exact + 1e-6)) + 1;
  const bool tail = n_exact - std::floor(n_exact + 1e-6) > 1e-3;  // `to` is not on the grid: add it
  if (tail) ++points;
  if (points > kMaxSteps / 2) {
    char text[160];
    TextBuf(text, sizeof text).s("That is ").i(static_cast<long long>(points))
        .s(" points; a sweep has at most 128. Use a larger step.");
    return refuse(why, len, text);
  }
  if (s.name[0] != '\0') {
    copy_text(out.name, sizeof out.name, s.name);
  } else {
    TextBuf(out.name, sizeof out.name).s(s.of_i ? "Current sweep " : "Voltage sweep ").n(s.from).s(" to ").n(s.to)
        .s(s.of_i ? " A" : " V");
  }
  const float dir = s.to >= s.from ? 1.0f : -1.0f;
  int64_t per_point = s.settle_ms + static_cast<int64_t>(s.samples) * kSampleBudgetMs;
  out.max_duration_ms = static_cast<int64_t>(points) * (per_point + 2000) + 60 * 1000;
  if (out.max_duration_ms > kMaxProgramMs) out.max_duration_ms = kMaxProgramMs;
  out.end = EndState::off;
  size_t k = 0;
  for (size_t n = 0; n < points; ++n) {
    float x = (tail && n == points - 1) ? s.to : s.from + dir * s.step * static_cast<float>(n);
    // Rounded to 0.1 mV / 0.1 mA, so that float steps do not leave 1.2999999.
    x = static_cast<float>(std::round(static_cast<double>(x) * 1e4) / 1e4);
    if (n == 0) {
      out.steps[k++] = s.of_i ? set_step(s.limit, x, true) : set_step(x, s.limit, true);
    } else {
      out.steps[k++] = s.of_i ? set_step(std::nullopt, x, std::nullopt) : set_step(x, std::nullopt, std::nullopt);
    }
    Step m;
    m.kind = StepKind::measure;
    m.time_ms = s.settle_ms;
    m.samples = s.samples;
    out.steps[k++] = m;
  }
  out.step_count = static_cast<uint16_t>(k);
  auto stop = [&](Condition c) {
    if (out.stop_if.count < kMaxConditions) out.stop_if.list[out.stop_if.count++] = c;
  };
  if (s.stop_at_compliance) {
    Condition c;
    c.what = Quantity::mode;
    c.mode = s.of_i ? OutputMode::cv : OutputMode::cc;
    c.for_ms = s.compliance_for_ms;
    stop(c);
  }
  auto above = [&](Quantity q, const std::optional<float>& v) {
    if (!v) return;
    Condition c;
    c.what = q;
    c.above = true;
    c.value = *v;
    stop(c);
  };
  above(Quantity::i, s.stop_i_above);
  above(Quantity::v, s.stop_v_above);
  above(Quantity::p, s.stop_p_above);
  return finish(out, why, len);
}

}  // namespace rdc
