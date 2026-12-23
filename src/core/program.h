// Automation programs (docs/spec/automation.md): the format, its validation, the builders the UI
// uses for the short ones (soft start, timed output, sweeps) and the result table.
//
// A program is a list of steps, run by the sequencer (sequencer.h):
//
//   set         V set, I set and/or the output, at once
//   ramp        V or I to a target, at a rate (V/s, A/s) or over a time, in register steps,
//               2 writes per second, about 4 on a fast bus (automation.h)
//   hold        wait a time
//   wait_until  wait until a condition holds (v, i, p, temp, temp_int, ah, wh, mode), with a
//               timeout and what happens then (abort, or go on)
//   repeat      run a block of steps n times (blocks nest up to kMaxRepeatDepth = 4)
//   measure     settle, then average N readings into a row of the result table
//
// plus program-wide abort_if conditions (the program aborts, output off), stop_if conditions (the
// program ends as done, e.g. a sweep's compliance), a maximum duration (required), and the end
// state ("off" by default, or "hold": the output is left as the program left it).
//
// The program is stored as one flat list: a repeat step is followed by its block, `body` steps
// long (nested blocks included). Parsing JSON (parse_program()) and the C++ builders give the same
// struct, and validate_program() is the one authoritative check. check_program_supply() adds the
// supply's limits (V max, I max, power) for a start.
//
// Pure: no heap (the caller gives the JSON tokens), no clock, no I/O. Not thread-safe.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "automation.h"
#include "charger.h"  // SupplyCaps
#include "json_reader.h"

namespace rdc {

constexpr size_t kMaxSteps = 256;          // flat steps, blocks included
constexpr size_t kMaxRows = 256;           // rows of the result table
constexpr size_t kProgramNameSize = 64;    // up to 63 bytes
constexpr uint16_t kMaxRepeatTimes = 10000;
constexpr uint8_t kMaxSamples = 50;
// A step's own time (hold, ramp time, wait timeout) is at most 30 days; the program's maximum
// duration up to 30 days and 1 hour, so that a 30-day timed output (+ 60 s) fits.
constexpr int64_t kMaxStepMs = 30LL * 24 * 3600 * 1000;
constexpr int64_t kMaxProgramMs = kMaxStepMs + 3600LL * 1000;
constexpr int64_t kMinProgramMs = 1000;
// The slowest ramp: 0.000001 per second (0.0864 V or A a day, more than one register step of any
// model). Slower ones are typos, and they would not fit the duration.
constexpr float kMinRampRate = 1e-6f;
constexpr int kProgramFormat = 1;

enum class StepKind : uint8_t { set, ramp, hold, wait_until, repeat, measure };
const char* step_kind_key(StepKind k);  // "set", "ramp", "hold", "wait_until", "repeat", "measure"

enum class OnTimeout : uint8_t { abort, next };
enum class EndState : uint8_t { off, hold };

struct Step {
  StepKind kind = StepKind::hold;
  // set: the fields given
  std::optional<float> v;
  std::optional<float> i;
  std::optional<bool> on;
  // ramp: of V (or I when ramp_i), to `to`, at `rate` per second, or over time_ms (rate 0)
  bool ramp_i = false;
  float to = 0;
  float rate = 0;
  // hold: the time; ramp: the time (when no rate); wait_until: the timeout; measure: the settle time
  int64_t time_ms = 0;
  // wait_until
  Condition cond;
  OnTimeout on_timeout = OnTimeout::abort;
  // repeat: `times` passes over the next `body` steps
  uint16_t times = 0;
  uint16_t body = 0;
  // measure: readings averaged into one row
  uint8_t samples = 0;
};

struct Program {
  char name[kProgramNameSize] = {};
  int64_t max_duration_ms = 0;
  EndState end = EndState::off;
  ConditionList abort_if;
  ConditionList stop_if;
  std::array<Step, kMaxSteps> steps{};
  uint16_t step_count = 0;
};

// ---- the result table ---------------------------------------------------------------------------

struct ResultRow {
  int64_t t_ms = 0;   // since the program started
  uint16_t step = 0;  // the measure step (flat index); the stop step for a row at_stop
  float v_set = 0, i_set = 0;  // commanded when the row was taken
  float v = 0, i = 0, p = 0;   // averages (p: of v x i per reading)
  uint8_t samples = 0;
  bool cc = false;       // a reading was in constant current (a voltage sweep at its current limit)
  bool at_stop = false;  // taken when a stop_if condition ended the program (one reading)
};

// kMaxRows measure rows (validate_program counts them), plus one place for the row of the reading
// that ended the program (at_stop), so that row is never dropped.
struct ResultTable {
  std::array<ResultRow, kMaxRows + 1> rows{};
  uint16_t count = 0;
  bool add(const ResultRow& r) {
    if (count >= (r.at_stop ? kMaxRows + 1 : kMaxRows)) return false;
    rows[count++] = r;
    return true;
  }
  void clear() { count = 0; }
};

// ---- problems -----------------------------------------------------------------------------------

struct ProgramProblem {
  char text[160] = {};  // "steps[3].ramp: give either rate or time_s, not both."
};

// Writes up to `max` problems and returns how many there are (0 = valid).
// The rules (docs/spec/automation.md "Rules"): numbers in range; the first step is a set that
// gives both V and I (a program never starts from whatever the knobs say); a set gives at least
// one field; a ramp gives exactly one of v/i and one of rate/time_s; a measure comes with the
// output on;
// repeats nest at most 4 deep, with 1..10000 passes over a block of at least one step; at most 256
// result rows in all passes; the steps' own time (holds, ramps, settling) fits in max_duration_s.
size_t validate_program(const Program& p, ProgramProblem* out, size_t max);

// Sets a program back to its defaults, in place. Use this, not `p = Program()`: the assignment
// builds a second Program (about 19 KB) on the stack first, which overflows a task's stack.
void reset_program(Program& p);

// The supply's side, for a start: every V set within caps.v_max, every I set within caps.i_max,
// and V set x I set within caps.p_available (the guard's power cap) at every point of the program
// (the guard refuses a request above it, whatever the output does).
size_t check_program_supply(const Program& p, const SupplyCaps& caps, ProgramProblem* out, size_t max);

// What a valid program does, walked once (repeats counted).
struct ProgramFacts {
  float v_max = 0, i_max = 0, p_max = 0;  // the highest V set, I set, V set x I set
  int64_t min_duration_ms = 0;            // holds, ramps at their rate, settling (waits not counted)
  uint32_t rows = 0;                      // result rows if it runs to the end
  bool uses_temp = false;                 // a condition on the probe temperature
  bool uses_temp_int = false;             // a condition on the internal temperature
};
ProgramFacts program_facts(const Program& p);

// ---- JSON -----------------------------------------------------------------------------------------

// Parses and validates (validate_program). `tokens`: memory for the JSON reader (a program of n
// steps needs about 12 x n tokens). Returns the number of problems (0 = `out` is a valid program).
size_t parse_program(const char* json, size_t len, JsonToken* tokens, size_t max_tokens, Program& out,
                     ProgramProblem* problems, size_t max_problems);

// A list of conditions alone, as in a program's abort_if (the abort_if of constant power,
// RegulatorConfig): the same fields and sentences. `path` names the list in the problems
// ("power.abort_if"). Only reads: validate_regulator() checks the ranges. Returns the number of
// problems (0 = `out` holds the list).
size_t parse_conditions(const char* json, size_t len, JsonToken* tokens, size_t max_tokens, const char* path,
                        ConditionList& out, ProgramProblem* problems, size_t max_problems);

// The program as JSON (the format parse_program() reads; numbers with up to 6 decimals). Returns
// the length, or 0 when it did not fit into `size` bytes.
size_t write_program_json(const Program& p, char* buf, size_t size);

// ---- builders: the short programs the UI makes from a few fields -----------------------------------

// Each fills `out` with a valid program, or returns false with the reason in `why`.

// Soft start: output on at 0 V with the current limit `i`, the voltage up to `v` over ramp_ms, then
// the output is left on at v/i ("end": "hold"; the output is back in manual control).
bool build_soft_start(float v, float i, int64_t ramp_ms, Program& out, char* why, size_t len);

// Timed output: on at v/i for on_ms, then off.
bool build_timed_output(float v, float i, int64_t on_ms, Program& out, char* why, size_t len);

// A sweep: V (or I) from `from` to `to` in `step`, with the other setpoint fixed at `limit` (the
// compliance); at each point the setpoint is written, then a measure step (settle, samples) makes a
// row. It stops as done at compliance (a voltage sweep reaching its current limit, CC; a current
// sweep reaching its voltage limit, CV) when stop_at_compliance, and at the optional limits.
struct SweepSpec {
  bool of_i = false;  // false: sweep V (limit = I set); true: sweep I (limit = V set)
  float from = 0, to = 0, step = 0;
  float limit = 0;
  int64_t settle_ms = 500;
  uint8_t samples = 3;
  bool stop_at_compliance = true;
  // The compliance must hold this long (a capacitive load can show CC for a moment after a step).
  int64_t compliance_for_ms = 500;
  std::optional<float> stop_i_above, stop_v_above, stop_p_above;
  char name[kProgramNameSize] = {};  // "" = "Voltage sweep" / "Current sweep"
};
// At most kMaxSteps / 2 = 128 points (a set and a measure step each).
bool build_sweep(const SweepSpec& s, Program& out, char* why, size_t len);

}  // namespace rdc
