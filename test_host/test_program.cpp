// The program format (program.h): parsing, the validation rules, the supply check, the builders,
// writing JSON back, and the example programs in programs/.
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "program.h"
#include "program_builtin.h"
#include "rd_models.h"
#include "testing.h"
#include "text_buf.h"

using namespace rdc;

namespace {

JsonToken g_tokens[4096];

size_t parse(const char* json, Program& p, ProgramProblem* pr = nullptr, size_t max = 0) {
  static ProgramProblem dummy[8];
  if (pr == nullptr) {
    pr = dummy;
    max = 8;
  }
  return parse_program(json, std::strlen(json), g_tokens, 4096, p, pr, max);
}

bool has_problem(const char* json, const char* fragment) {
  Program p;
  ProgramProblem pr[8];
  const size_t n = parse(json, p, pr, 8);
  for (size_t k = 0; k < n && k < 8; ++k)
    if (std::strstr(pr[k].text, fragment) != nullptr) return true;
  std::printf("    no problem with \"%s\" in %zu problems:\n", fragment, n);
  for (size_t k = 0; k < n && k < 8; ++k) std::printf("      %s\n", pr[k].text);
  return false;
}

// A program around some steps.
std::string prog(const char* steps, const char* extra = "") {
  std::string s = R"({"format": 1, "name": "t", "max_duration_s": 3600, )";
  s += extra;
  s += R"("steps": [)";
  s += steps;
  s += "]}";
  return s;
}

SupplyCaps rd6024_caps(std::optional<float> p = std::nullopt) {
  SupplyCaps c;
  c.v_max = 60;
  c.i_max = 24;
  c.p_available = p;
  return c;
}

}  // namespace

// ---- parsing --------------------------------------------------------------------------------------

TEST(every_step_kind_parses) {
  const std::string j = prog(
      R"({"set": {"v": 5, "i": 1.5, "on": true}},
         {"ramp": {"v": 12, "rate": 0.5}},
         {"ramp": {"i": 2, "time_s": 10}},
         {"hold": {"time_s": 60}},
         {"wait_until": {"what": "i", "below": 0.1, "for_s": 5, "timeout_s": 600, "on_timeout": "next"}},
         {"repeat": {"times": 3, "steps": [{"hold": {"time_s": 1}}, {"measure": {"settle_s": 0.2, "samples": 4}}]}},
         {"measure": {}})",
      R"("end": "hold", "abort_if": [{"what": "temp", "above": 60}], "stop_if": [{"what": "mode", "is": "cc", "for_s": 1}], )");
  Program p;
  REQUIRE(parse(j.c_str(), p) == 0);
  CHECK_EQ(p.name, "t");
  CHECK_EQ(p.max_duration_ms, 3600000);
  CHECK_EQ(p.end, EndState::hold);
  REQUIRE(p.step_count == 9);
  CHECK_EQ(p.steps[0].kind, StepKind::set);
  CHECK_NEAR(*p.steps[0].v, 5, 1e-6);
  CHECK_NEAR(*p.steps[0].i, 1.5, 1e-6);
  CHECK(*p.steps[0].on);
  CHECK_EQ(p.steps[1].kind, StepKind::ramp);
  CHECK(!p.steps[1].ramp_i);
  CHECK_NEAR(p.steps[1].rate, 0.5, 1e-6);
  CHECK(p.steps[2].ramp_i);
  CHECK_EQ(p.steps[2].time_ms, 10000);
  CHECK_EQ(p.steps[3].time_ms, 60000);
  CHECK_EQ(p.steps[4].cond.what, Quantity::i);
  CHECK(!p.steps[4].cond.above);
  CHECK_EQ(p.steps[4].cond.for_ms, 5000);
  CHECK_EQ(p.steps[4].time_ms, 600000);
  CHECK_EQ(p.steps[4].on_timeout, OnTimeout::next);
  CHECK_EQ(p.steps[5].kind, StepKind::repeat);
  CHECK_EQ(p.steps[5].times, 3);
  CHECK_EQ(p.steps[5].body, 2);
  CHECK_EQ(p.steps[7].samples, 4);
  CHECK_EQ(p.steps[8].time_ms, 500);  // the defaults: 0.5 s, 3 samples
  CHECK_EQ(p.steps[8].samples, 3);
  CHECK_EQ(p.abort_if.count, 1);
  CHECK_EQ(p.abort_if.list[0].what, Quantity::temp);
  CHECK_EQ(p.stop_if.list[0].what, Quantity::mode);
  CHECK_EQ(p.stop_if.list[0].mode, OutputMode::cc);
}

// parse_program and the builders start from reset_program(), which builds the defaults in place
// (an assignment from Program() put a 19 KB copy on the stack and crashed the firmware's start-up).
// Nothing of a longer program read before may be left in the same object.
TEST(reset_program_leaves_nothing_of_the_last_program) {
  Program p;
  REQUIRE(parse(prog(R"({"set": {"v": 5, "i": 1.5, "on": true}}, {"ramp": {"v": 12, "rate": 0.5}},
                        {"hold": {"time_s": 60}}, {"measure": {}})",
                     R"("end": "hold", "abort_if": [{"what": "temp", "above": 60}], "stop_if": [{"what": "mode", "is": "cc", "for_s": 1}], )")
                    .c_str(),
                p) == 0);
  REQUIRE(p.step_count == 4);

  reset_program(p);
  CHECK_EQ(p.name[0], '\0');
  CHECK_EQ(p.max_duration_ms, 0);
  CHECK_EQ(p.end, EndState::off);
  CHECK_EQ(p.abort_if.count, 0);
  CHECK_EQ(p.stop_if.count, 0);
  CHECK_EQ(p.step_count, 0);
  CHECK_EQ(p.steps[0].kind, StepKind::hold);
  CHECK(!p.steps[0].v.has_value());
  CHECK(!p.steps[0].on.has_value());
  CHECK_EQ(p.steps[1].rate, 0.0f);

  // A shorter program parsed into the same object: only its own step and no conditions.
  REQUIRE(parse(prog(R"({"set": {"v": 1, "i": 1}})").c_str(), p) == 0);
  CHECK_EQ(p.step_count, 1);
  CHECK_EQ(p.end, EndState::off);
  CHECK_EQ(p.abort_if.count, 0);
  CHECK_EQ(p.stop_if.count, 0);
  CHECK(!p.steps[0].on.has_value());
  CHECK_EQ(p.steps[1].kind, StepKind::hold);
  CHECK_EQ(p.steps[1].rate, 0.0f);
}

TEST(nested_repeats_are_flattened_with_their_block_lengths) {
  const std::string j = prog(
      R"({"set": {"v": 1, "i": 1}},
         {"repeat": {"times": 2, "steps": [
            {"repeat": {"times": 3, "steps": [{"hold": {"time_s": 1}}, {"hold": {"time_s": 2}}]}},
            {"hold": {"time_s": 3}}]}},
         {"hold": {"time_s": 4}})");
  Program p;
  REQUIRE(parse(j.c_str(), p) == 0);
  REQUIRE(p.step_count == 7);
  CHECK_EQ(p.steps[1].body, 4);  // inner repeat + 2 holds + hold
  CHECK_EQ(p.steps[2].body, 2);
  const ProgramFacts f = program_facts(p);
  CHECK_EQ(f.min_duration_ms, 2 * (3 * 3000 + 3000) + 4000);
}

TEST(parse_problems_name_the_place) {
  CHECK(has_problem(prog(R"({"set": {"v": 1, "i": 1}}, {"ramp": {"v": 2, "rte": 1}})").c_str(), "unknown field \"rte\""));
  CHECK(has_problem(prog(R"({"set": {"v": 1, "i": 1}}, {"ramp": {"v": 2, "rate": 1, "time_s": 2}})").c_str(),
                    "either rate"));
  CHECK(has_problem(prog(R"({"set": {"v": 1, "i": 1}}, {"ramp": {"v": 2, "i": 1, "rate": 1}})").c_str(), "either v or i"));
  CHECK(has_problem(prog(R"({"set": {"v": "5", "i": 1}})").c_str(), "steps[0].set.v: must be a number, not text"));
  CHECK(has_problem(prog(R"({"jump": {}})").c_str(), "unknown step"));
  CHECK(has_problem(prog(R"({"set": {"v": 1}, "hold": {"time_s": 1}})").c_str(), "one field"));
  CHECK(has_problem(prog(R"({"set": {"v": 1, "i": 1}}, {"wait_until": {"what": "x", "above": 1, "timeout_s": 1}})").c_str(),
                    "must be one of v, i"));
  CHECK(has_problem(prog(R"({"set": {"v": 1, "i": 1}}, {"wait_until": {"what": "v", "timeout_s": 1}})").c_str(),
                    "either above or below"));
  CHECK(has_problem(prog(R"({"set": {"v": 1, "i": 1}}, {"wait_until": {"what": "mode", "is": "xx", "timeout_s": 1}})").c_str(),
                    "\"cc\" or \"cv\""));
  CHECK(has_problem(R"({"format": 2, "name": "t", "max_duration_s": 1, "steps": [{"set": {"v": 1, "i": 1}}]})",
                    "must be 1"));
  CHECK(has_problem(R"({"name": "t", "steps": [{"set": {"v": 1, "i": 1}}]})", "max_duration_s: missing"));
  CHECK(has_problem(R"({"format": 1, "max_duration_s": 1, "steps": []})", "name"));
  CHECK(has_problem(R"({"format": 1, "name": "t", "max_duration_s": 1, "steps": [}")", "Not valid JSON"));
  CHECK(has_problem(prog(R"({"set": {"v": 1, "i": 1}})", R"("end": "later", )").c_str(), "\"off\" or \"hold\""));
  CHECK(has_problem(prog(R"({"set": {"v": 1, "i": 1}})", R"("colour": 1, )").c_str(), "unknown field \"colour\""));
}

// ---- the rules ------------------------------------------------------------------------------------

TEST(the_first_step_sets_v_and_i) {
  CHECK(has_problem(prog(R"({"set": {"v": 5, "on": true}}, {"hold": {"time_s": 1}})").c_str(), "Step 1 must be a set"));
  CHECK(has_problem(prog(R"({"hold": {"time_s": 1}})").c_str(), "Step 1 must be a set"));
}

TEST(numbers_out_of_range_are_refused) {
  CHECK(has_problem(prog(R"({"set": {"v": -1, "i": 1}})").c_str(), "from 0 to 1000"));
  CHECK(has_problem(prog(R"({"set": {"v": 1, "i": 1}}, {"hold": {"time_s": 0}})").c_str(), "time_s must be above 0"));
  CHECK(has_problem(prog(R"({"set": {"v": 1, "i": 1}}, {"ramp": {"v": 2, "rate": 0}})").c_str(), "rate must be from 0.000001 to 1000"));
  CHECK(has_problem(prog(R"({"set": {"v": 1, "i": 1}}, {"ramp": {"v": 2, "time_s": -3}})").c_str(), "time_s must be above 0"));
  CHECK(has_problem(prog(R"({"set": {"v": 1, "i": 1}}, {"wait_until": {"what": "v", "above": 1, "timeout_s": 0}})").c_str(),
                    "timeout_s"));
  CHECK(has_problem(prog(R"({"set": {"v": 1, "i": 1}}, {"wait_until": {"what": "temp", "above": 300, "timeout_s": 5}})").c_str(),
                    "-40 to 125"));
  CHECK(has_problem(prog(R"({"set": {"v": 1, "i": 1, "on": true}}, {"measure": {"samples": 51}})").c_str(), "samples"));
  CHECK(has_problem(prog(R"({"set": {"v": 1, "i": 1}}, {"repeat": {"times": 0, "steps": [{"hold": {"time_s": 1}}]}})").c_str(),
                    "times"));
  CHECK(has_problem(prog(R"({"set": {"v": 1, "i": 1}})", R"("abort_if": [{"what": "v", "above": 1, "for_s": 100000}], )").c_str(),
                    "for_s"));
  CHECK(has_problem(R"({"format": 1, "name": "t", "max_duration_s": 0.5, "steps": [{"set": {"v": 1, "i": 1}}]})",
                    "max_duration_s must be"));
}

TEST(a_set_must_give_something_and_a_measure_needs_the_output_on) {
  CHECK(has_problem(prog(R"({"set": {"v": 1, "i": 1}}, {"set": {}})").c_str(), "at least one of v, i and on"));
  CHECK(has_problem(prog(R"({"set": {"v": 1, "i": 1}}, {"measure": {}})").c_str(), "a measurement needs it on"));
}

TEST(repeats_nest_at_most_four_deep_and_need_a_step_that_takes_time) {
  CHECK(has_problem(prog(R"({"set": {"v": 1, "i": 1}},
      {"repeat": {"times": 2, "steps": [{"repeat": {"times": 2, "steps": [{"repeat": {"times": 2, "steps": [
        {"repeat": {"times": 2, "steps": [{"repeat": {"times": 2, "steps": [{"hold": {"time_s": 1}}]}}]}}]}}]}}]}})")
                        .c_str(),
                    "4 deep"));
  CHECK(has_problem(prog(R"({"set": {"v": 1, "i": 1}}, {"repeat": {"times": 5, "steps": [{"set": {"on": true}}]}})").c_str(),
                    "takes time"));
  CHECK(has_problem(prog(R"({"set": {"v": 1, "i": 1}}, {"repeat": {"times": 5, "steps": []}})").c_str(), "at least one step"));
  // Four deep is fine.
  Program p;
  CHECK_EQ(parse(prog(R"({"set": {"v": 1, "i": 1}},
      {"repeat": {"times": 2, "steps": [{"repeat": {"times": 2, "steps": [{"repeat": {"times": 2, "steps": [
        {"repeat": {"times": 2, "steps": [{"hold": {"time_s": 1}}]}}]}}]}}]}})")
                     .c_str(),
                 p),
           0u);
}

TEST(the_result_table_and_the_duration_must_fit) {
  // 300 rows in all passes.
  CHECK(has_problem(prog(R"({"set": {"v": 1, "i": 1, "on": true}},
      {"repeat": {"times": 300, "steps": [{"measure": {"settle_s": 0, "samples": 1}}]}})")
                        .c_str(),
                    "result rows"));
  // A ramp from 0 to 10 V at 0.01 V/s takes 1000 s, more than the 60 s allowed.
  CHECK(has_problem(R"({"format": 1, "name": "t", "max_duration_s": 60,
      "steps": [{"set": {"v": 0, "i": 1}}, {"ramp": {"v": 10, "rate": 0.01}}]})",
                    "take at least"));
}

TEST(the_supply_check_finds_values_above_the_limits_and_the_power_cap) {
  Program p;
  REQUIRE(parse(prog(R"({"set": {"v": 5, "i": 1}}, {"ramp": {"v": 50, "rate": 10}}, {"set": {"i": 10}}, {"hold": {"time_s": 1}})")
                    .c_str(),
                p) == 0);
  ProgramProblem pr[4];
  CHECK_EQ(check_program_supply(p, rd6024_caps(), pr, 4), 0u);
  SupplyCaps low = rd6024_caps(100.0f);  // 50 V x 1 A = 50 W ok; 50 V x 10 A = 500 W not
  REQUIRE(check_program_supply(p, low, pr, 4) == 1);
  CHECK(std::strstr(pr[0].text, "Step 3 (set): 50.0 V x 10.0 A = 500.0 W is above the power limit of 100.0 W") != nullptr);
  SupplyCaps lowv = rd6024_caps();
  lowv.v_max = 30;
  REQUIRE(check_program_supply(p, lowv, pr, 4) >= 1);
  CHECK(std::strstr(pr[0].text, "Step 2 (ramp): 50.0 V is above the voltage limit of 30.0 V") != nullptr);
  // The power across a repeat's end back to its start is seen too.
  Program q;
  REQUIRE(parse(prog(R"({"set": {"v": 1, "i": 1}},
      {"repeat": {"times": 2, "steps": [{"set": {"i": 8}}, {"hold": {"time_s": 1}}, {"set": {"v": 20}}, {"hold": {"time_s": 1}}]}})")
                    .c_str(),
                q) == 0);
  // Pass 1: 1 V x 8 A, then 20 V x 8 A = 160 W at step 5; pass 2 starts at 20 V, so step 3 gives
  // 160 W as well.
  REQUIRE(check_program_supply(q, rd6024_caps(100.0f), pr, 4) == 2u);
  CHECK(std::strstr(pr[0].text, "Step 5 (set): 20.0 V x 8.0 A = 160.0 W") != nullptr);
  CHECK(std::strstr(pr[1].text, "Step 3 (set): 20.0 V x 8.0 A = 160.0 W") != nullptr);
  const ProgramFacts f = program_facts(q);
  CHECK_NEAR(f.p_max, 160, 1e-3);
  CHECK_NEAR(f.v_max, 20, 1e-6);
}

// ---- builders --------------------------------------------------------------------------------------

TEST(a_long_sweep_has_time_enough_with_short_reads) {
  // Found in review: 128 points of 50 samples need 1280 s at the 5 Hz of the short reads.
  SweepSpec s;
  s.of_i = false;
  s.from = 0.5f;
  s.to = 13.2f;
  s.step = 0.1f;
  s.limit = 1.0f;
  s.samples = 50;
  s.settle_ms = 0;
  Program p;
  char why[200];
  REQUIRE(build_sweep(s, p, why, sizeof why));
  CHECK(p.max_duration_ms > int64_t{128} * 50 * 200);
}

TEST(the_builders_make_valid_programs) {
  Program p;
  char why[160];
  REQUIRE(build_soft_start(12, 2, 5000, p, why, sizeof why));
  CHECK_EQ(p.end, EndState::hold);
  CHECK_EQ(p.step_count, 2);
  CHECK_NEAR(*p.steps[0].v, 0, 1e-6);
  CHECK_EQ(p.steps[1].time_ms, 5000);
  CHECK_EQ(p.name, "Soft start to 12.0 V");
  REQUIRE(build_timed_output(5, 1, 600000, p, why, sizeof why));
  CHECK_EQ(p.end, EndState::off);
  CHECK_EQ(p.steps[1].time_ms, 600000);
  CHECK_EQ(p.name, "On for 10 min");
  CHECK(!build_timed_output(5, 0, 600000, p, why, sizeof why));
  CHECK(!build_soft_start(12, 2, 0, p, why, sizeof why));

  SweepSpec s;
  s.from = 0;
  s.to = 3;
  s.step = 0.1f;
  s.limit = 0.05f;
  REQUIRE(build_sweep(s, p, why, sizeof why));
  CHECK_EQ(p.step_count, 62);  // 31 points
  CHECK_NEAR(*p.steps[60].v, 3.0, 1e-6);
  CHECK_NEAR(*p.steps[2].v, 0.1, 1e-6);
  CHECK_EQ(p.stop_if.count, 1);
  CHECK_EQ(p.stop_if.list[0].mode, OutputMode::cc);
  // A step that does not land on `to`: `to` is the last point.
  s.to = 1.05f;
  s.step = 0.5f;
  REQUIRE(build_sweep(s, p, why, sizeof why));
  CHECK_EQ(p.step_count, 8);  // 0, 0.5, 1.0, 1.05
  CHECK_NEAR(*p.steps[6].v, 1.05, 1e-5);
  // Downwards, a current sweep.
  SweepSpec c;
  c.of_i = true;
  c.from = 1;
  c.to = 0.2f;
  c.step = 0.2f;
  c.limit = 5;
  c.stop_p_above = 4.0f;
  REQUIRE(build_sweep(c, p, why, sizeof why));
  CHECK_EQ(p.step_count, 10);
  CHECK_NEAR(*p.steps[0].i, 1.0, 1e-6);
  CHECK_NEAR(*p.steps[0].v, 5.0, 1e-6);
  CHECK_NEAR(*p.steps[8].i, 0.2, 1e-5);
  CHECK_EQ(p.stop_if.list[0].mode, OutputMode::cv);
  CHECK_EQ(p.stop_if.list[1].what, Quantity::p);
  // Too many points.
  s.from = 0;
  s.to = 60;
  s.step = 0.1f;
  CHECK(!build_sweep(s, p, why, sizeof why));
  CHECK(std::strstr(why, "at most 128") != nullptr);
}

// ---- writing JSON ---------------------------------------------------------------------------------

TEST(a_program_written_as_json_reads_back_the_same) {
  const std::string j = prog(
      R"({"set": {"v": 5.123, "i": 0.0105, "on": true}},
         {"ramp": {"v": 12, "rate": 0.25}},
         {"ramp": {"i": 2, "time_s": 10.5}},
         {"wait_until": {"what": "mode", "is": "cv", "for_s": 2, "timeout_s": 60}},
         {"repeat": {"times": 3, "steps": [{"hold": {"time_s": 1}}, {"repeat": {"times": 2, "steps": [{"measure": {"settle_s": 0.2, "samples": 4}}]}}]}},
         {"wait_until": {"what": "ah", "above": 0.5, "timeout_s": 60, "on_timeout": "next"}})",
      R"("end": "hold", "abort_if": [{"what": "temp_int", "above": 60}, {"what": "p", "below": 1, "for_s": 3}], "stop_if": [{"what": "i", "above": 1.5}], )");
  Program a;
  REQUIRE(parse(j.c_str(), a) == 0);
  static char buf[8192];
  const size_t n = write_program_json(a, buf, sizeof buf);
  REQUIRE(n > 0);
  Program b;
  ProgramProblem pr[4];
  REQUIRE(parse_program(buf, n, g_tokens, 4096, b, pr, 4) == 0);
  CHECK_EQ(b.name, a.name);
  CHECK_EQ(b.end, a.end);
  CHECK_EQ(b.max_duration_ms, a.max_duration_ms);
  CHECK_EQ(b.abort_if.count, a.abort_if.count);
  CHECK_EQ(b.stop_if.count, a.stop_if.count);
  REQUIRE(b.step_count == a.step_count);
  for (size_t k = 0; k < a.step_count; ++k) {
    const Step &x = a.steps[k], &y = b.steps[k];
    CHECK_EQ(x.kind, y.kind);
    CHECK_EQ(x.v.has_value(), y.v.has_value());
    if (x.v && y.v) CHECK_NEAR(*x.v, *y.v, 1e-6);
    if (x.i && y.i) CHECK_NEAR(*x.i, *y.i, 1e-6);
    CHECK_EQ(x.on.has_value(), y.on.has_value());
    CHECK_EQ(x.ramp_i, y.ramp_i);
    CHECK_NEAR(x.to, y.to, 1e-6);
    CHECK_NEAR(x.rate, y.rate, 1e-6);
    CHECK_EQ(x.time_ms, y.time_ms);
    CHECK_EQ(x.cond.what, y.cond.what);
    CHECK_EQ(x.cond.for_ms, y.cond.for_ms);
    CHECK_EQ(x.on_timeout, y.on_timeout);
    CHECK_EQ(x.times, y.times);
    CHECK_EQ(x.body, y.body);
    CHECK_EQ(x.samples, y.samples);
  }
  // Too small a buffer: 0, nothing half-written.
  char small[64];
  CHECK_EQ(write_program_json(a, small, sizeof small), 0u);
  // A name with quotes and a newline is escaped.
  copy_text(a.name, sizeof a.name, "say \"hi\"\n");
  REQUIRE(write_program_json(a, buf, sizeof buf) > 0);
  REQUIRE(parse(buf, b) == 0);
  CHECK_EQ(b.name, "say \"hi\"\n");
}

// ---- the example programs ------------------------------------------------------------------------

TEST(the_example_programs_are_valid_and_fit_an_rd6024) {
  namespace fs = std::filesystem;
  std::error_code ec;
  int count = 0;
  for (const fs::directory_entry& e : fs::directory_iterator(RDC_PROGRAMS_DIR, ec)) {
    if (e.path().extension() != ".json") continue;
    std::ifstream in(e.path());
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();
    Program p;
    ProgramProblem pr[4];
    const size_t n = parse_program(text.data(), text.size(), g_tokens, 4096, p, pr, 4);
    if (n > 0) std::printf("    %s: %s\n", e.path().filename().string().c_str(), pr[0].text);
    CHECK_EQ(n, 0u);
    // RD6024 with a 100 W input budget (a USB-C PD source, D10).
    CHECK_EQ(check_program_supply(p, rd6024_caps(100.0f), pr, 4), 0u);
    ++count;
  }
  CHECK(!ec);
  CHECK(count >= 4);
  CHECK(count <= 6);
}

// ---- review fixes -----------------------------------------------------------------------------------

TEST(the_supply_check_uses_the_values_as_rounded_to_the_register_grid) {
  // 20.006 V x 4.997 A = 99.97 W, but the supply gets 20.01 V x 5.00 A = 100.05 W.
  Program p;
  REQUIRE(parse(prog(R"({"set": {"v": 20.006, "i": 4.997, "on": true}}, {"hold": {"time_s": 5}})").c_str(), p) == 0);
  ProgramProblem pr[2];
  REQUIRE(check_program_supply(p, rd6024_caps(100.0f), pr, 2) == 1);
  CHECK(std::strstr(pr[0].text, "20.01 V x 5.0 A = 100.05 W") != nullptr);
}

TEST(a_ramp_that_does_not_move_is_no_step_that_takes_time) {
  CHECK(has_problem(prog(R"({"set": {"v": 5, "i": 1}}, {"repeat": {"times": 3, "steps": [{"ramp": {"v": 5, "rate": 1}}]}})").c_str(),
                    "takes time"));
  CHECK(has_problem(prog(R"({"set": {"v": 5, "i": 1}}, {"repeat": {"times": 3, "steps": [{"ramp": {"v": 5.001, "time_s": 2}}]}})").c_str(),
                    "takes time"));
  // A ramp that moves in one of the passes is fine.
  Program p;
  CHECK_EQ(parse(prog(R"({"set": {"v": 5, "i": 1}}, {"repeat": {"times": 3, "steps": [{"ramp": {"v": 6, "rate": 1}}, {"set": {"v": 5}}]}})").c_str(), p), 0u);
}

TEST(wait_until_for_s_must_be_shorter_than_its_timeout) {
  CHECK(has_problem(prog(R"({"set": {"v": 1, "i": 1}}, {"wait_until": {"what": "v", "above": 1, "for_s": 10, "timeout_s": 10}})").c_str(),
                    "for_s must be shorter than timeout_s"));
}

TEST(null_is_the_same_as_missing) {
  Program p;
  CHECK_EQ(parse(prog(R"({"set": {"v": 5, "i": 1, "on": null}}, {"ramp": {"v": 6, "rate": null, "time_s": 2}},
      {"measure": {"settle_s": null}})", R"("end": null, "notes": null, "abort_if": null, )").c_str(), p), 1u);  // the measure has the output off
  REQUIRE(p.step_count == 3);
  CHECK(!p.steps[0].on);
  CHECK_EQ(p.steps[1].time_ms, 2000);
  CHECK_EQ(p.steps[2].time_ms, 500);
  CHECK_EQ(p.end, EndState::off);
}

TEST(too_long_numbers_and_too_small_rates_get_plain_sentences) {
  CHECK(has_problem(prog(R"({"set": {"v": 5.0000000000000000000000000000000000000001, "i": 1}})").c_str(), "too many digits"));
  CHECK(has_problem(prog(R"({"set": {"v": 0, "i": 1}}, {"ramp": {"v": 6, "rate": 1e-46}})").c_str(),
                    "rate must be from 0.000001 to 1000 per second"));
  CHECK(has_problem(prog(R"({"set": {"v": 0, "i": 1}}, {"ramp": {"v": 6, "rate": 1e-7}})").c_str(), "rate must be from"));
}

TEST(small_values_survive_writing_and_reading_back) {
  Program a;
  REQUIRE(parse(R"({"format": 1, "name": "t", "max_duration_s": 2595600, "steps": [
      {"set": {"v": 0, "i": 0.1, "on": true}}, {"ramp": {"v": 0.2, "rate": 0.0000015}}, {"hold": {"time_s": 1234567.891}}]})", a) == 0);
  static char buf[4096];
  const size_t n = write_program_json(a, buf, sizeof buf);
  REQUIRE(n > 0);
  CHECK(std::strstr(buf, "\"rate\": 1.5e-06") != nullptr);
  CHECK(std::strstr(buf, "\"i\": 0.1,") != nullptr);  // the shortest text, not 0.100000001
  Program b;
  REQUIRE(parse(buf, b) == 0);
  CHECK_EQ(b.steps[1].rate, a.steps[1].rate);
  CHECK_EQ(b.steps[2].time_ms, 1234567891);
}

TEST(builders_and_number_texts_stay_in_range) {
  Program p;
  char why[160];
  CHECK(build_timed_output(5, 1, kMaxStepMs, p, why, sizeof why));  // exactly 30 days
  CHECK(!build_timed_output(5, 1, kMaxStepMs + 1, p, why, sizeof why));
  SweepSpec s;
  s.from = 0;
  s.to = 1e30f;
  s.step = 1e-30f;
  s.limit = 0.1f;
  CHECK(!build_sweep(s, p, why, sizeof why));
  s.to = 1000;
  s.step = 1e-30f;
  CHECK(!build_sweep(s, p, why, sizeof why));
  CHECK(std::strstr(why, "at most 128") != nullptr);
  // Huge numbers and durations in sentences: no overflow.
  char t[64];
  TextBuf(t, sizeof t).n(3e38f);
  CHECK_EQ(t, "3.000e+38");
  TextBuf(t, sizeof t).n(-1e20f);
  CHECK_EQ(t, "-1.000e+20");
  TextBuf(t, sizeof t).dur_ms(INT64_MAX);
  CHECK(std::strlen(t) > 0);
  // Short holds with tenths: a sweep's 0.5 s compliance once read "for 1 s" on the real supply.
  TextBuf(t, sizeof t).dur_ms(500);
  CHECK_EQ(t, "0.5 s");
  TextBuf(t, sizeof t).dur_ms(1000);
  CHECK_EQ(t, "1 s");
  TextBuf(t, sizeof t).dur_ms(2250);
  CHECK_EQ(t, "2.3 s");
  TextBuf(t, sizeof t).dur_ms(9960);
  CHECK_EQ(t, "10 s");
  TextBuf(t, sizeof t).dur_ms(45000);
  CHECK_EQ(t, "45 s");
}

// ---- conditions alone (constant power's abort_if) -------------------------------------------------

TEST(a_list_of_conditions_reads_alone_with_the_program_rules) {
  ConditionList l;
  ProgramProblem pr[4];
  const char* ok = R"([{"what": "temp", "above": 60}, {"what": "i", "below": 0.2, "for_s": 5}, {"what": "mode", "is": "cc"}])";
  REQUIRE(parse_conditions(ok, std::strlen(ok), g_tokens, 4096, "power.abort_if", l, pr, 4) == 0);
  CHECK_EQ(l.count, 3);
  CHECK(l.list[0].what == Quantity::temp && l.list[0].above && l.list[0].value == 60.0f);
  CHECK(l.list[1].what == Quantity::i && !l.list[1].above && l.list[1].for_ms == 5000);
  CHECK(l.list[2].what == Quantity::mode && l.list[2].mode == OutputMode::cc);
  const char* bad = R"([{"what": "x", "above": 1}, {"what": "v", "above": 1, "below": 2}, {"what": "v", "above": 1, "typo": 1}])";
  const size_t n = parse_conditions(bad, std::strlen(bad), g_tokens, 4096, "power.abort_if", l, pr, 4);
  CHECK_EQ(n, 3u);
  CHECK_EQ(pr[0].text, "power.abort_if[0].what: must be one of v, i, p, temp, temp_int, ah, wh, mode.");
  CHECK_EQ(pr[1].text, "power.abort_if[1]: give either above or below.");
  CHECK_EQ(pr[2].text, "power.abort_if[2]: unknown field \"typo\".");
  const char* not_list = R"({"what": "v"})";
  CHECK_EQ(parse_conditions(not_list, std::strlen(not_list), g_tokens, 4096, "power.abort_if", l, pr, 4), 1u);
  CHECK(std::strstr(pr[0].text, "must be a list") != nullptr);
  CHECK_EQ(parse_conditions("[1,", 3, g_tokens, 4096, "power.abort_if", l, pr, 4), 1u);
  CHECK(std::strstr(pr[0].text, "power.abort_if: not valid JSON") != nullptr);
}

// ---- the built-in examples (programs_builtin.inc, tools/gen_programs.py) ---------------------------

TEST(every_built_in_program_parses_validates_and_fits_an_rd6024) {
  namespace fs = std::filesystem;
  const size_t n = builtin_program_count();
  CHECK(n >= 4);
  size_t files = 0;
  std::error_code ec;
  for (const fs::directory_entry& e : fs::directory_iterator(RDC_PROGRAMS_DIR, ec))
    if (e.path().extension() == ".json") ++files;
  CHECK_EQ(n, files);  // every file is built in (gen_programs.py --check: the text is current)
  for (size_t k = 0; k < n; ++k) {
    size_t len = 0;
    const char* text = builtin_program_json(k, &len);
    REQUIRE(text != nullptr);
    CHECK_EQ(len, std::strlen(text));
    if (k > 0) CHECK(std::strcmp(builtin_program_id(k - 1), builtin_program_id(k)) < 0);  // sorted
    CHECK_EQ(find_builtin_program(builtin_program_id(k)), static_cast<int>(k));
    // The same text as the file.
    std::ifstream in(std::string(RDC_PROGRAMS_DIR) + "/" + builtin_program_id(k) + ".json");
    std::stringstream ss;
    ss << in.rdbuf();
    std::string file = ss.str();
    for (size_t at; (at = file.find("\r\n")) != std::string::npos;) file.erase(at, 1);
    CHECK(file == text);
    Program p;
    ProgramProblem pr[4];
    const size_t problems = parse_program(text, len, g_tokens, 4096, p, pr, 4);
    if (problems > 0) std::printf("    %s: %s\n", builtin_program_id(k), pr[0].text);
    CHECK_EQ(problems, 0u);
    CHECK_EQ(check_program_supply(p, rd6024_caps(100.0f), pr, 4), 0u);
  }
  CHECK_EQ(find_builtin_program("no-such-program"), -1);
  CHECK(builtin_program_json(n, nullptr) == nullptr);
}

// ---- a saved program's revision (crc32.h) -----------------------------------------------------------

#include "crc32.h"

TEST(the_revision_is_the_standard_crc32_as_8_hex_digits) {
  CHECK_EQ(crc32("123456789", 9), 0xCBF43926u);  // the check value of CRC-32/IEEE
  CHECK_EQ(crc32("", 0), 0u);
  // In pieces, the same as at once.
  CHECK_EQ(crc32("6789", 4, crc32("12345", 5)), 0xCBF43926u);
  char hex[9];
  crc32_hex(0xCBF43926u, hex, sizeof hex);
  CHECK_EQ(hex, "cbf43926");
  crc32_hex(0x0000001Au, hex, sizeof hex);
  CHECK_EQ(hex, "0000001a");
  // One changed byte changes it (a program edited between check and start).
  size_t len = 0;
  const char* text = builtin_program_json(0, &len);
  std::string edited(text, len);
  edited[edited.size() / 2] ^= 1;
  CHECK(crc32(text, len) != crc32(edited.data(), edited.size()));
}
