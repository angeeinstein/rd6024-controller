// Commands from MQTT: parsing, the commands-off rule, retained messages, strict numbers.
#include <cmath>
#include <cstring>
#include <string>

#include "mqtt_commands.h"
#include "testing.h"

using namespace rdc;
using namespace rdc::mqtt;

namespace {

const char* kRoot = "rd6024/1a2b3c";

CommandResult cmd(const char* topic, const char* payload, bool commands_on = true,
                  bool retained = false) {
  return parse_command(kRoot, topic, std::strlen(topic), payload,
                       payload != nullptr ? std::strlen(payload) : 0, retained, commands_on);
}

}  // namespace

TEST(commands_accepted) {
  CommandResult r = cmd("rd6024/1a2b3c/set/output", "ON");
  REQUIRE(r.ok());
  CHECK_EQ(r.command.kind, CommandKind::output_on);
  CHECK_EQ(r.text(), "");
  CHECK_EQ(cmd("rd6024/1a2b3c/set/output", "OFF").command.kind, CommandKind::output_off);
  r = cmd("rd6024/1a2b3c/set/v_set", "12.5");
  REQUIRE(r.ok());
  CHECK_EQ(r.command.kind, CommandKind::v_set);
  CHECK_NEAR(r.command.value, 12.5, 1e-6);
  r = cmd("rd6024/1a2b3c/set/i_set", "0.125");
  REQUIRE(r.ok());
  CHECK_EQ(r.command.kind, CommandKind::i_set);
  CHECK_NEAR(r.command.value, 0.125, 1e-7);
  CHECK(cmd("rd6024/1a2b3c/set/v_set", "0").ok());
  CHECK(cmd("rd6024/1a2b3c/set/v_set", "1e1").ok());
  r = cmd("rd6024/1a2b3c/set/v_set", "-0");
  REQUIRE(r.ok());
  CHECK(!std::signbit(r.command.value));
  CHECK_EQ(cmd("rd6024/1a2b3c/set/stop", "PRESS").command.kind, CommandKind::stop);
  CHECK_EQ(cmd("rd6024/1a2b3c/set/stop_release", "PRESS").command.kind, CommandKind::stop_release);
}

TEST(stop_always_works) {
  // Any payload, empty or long, commands off, retained: STOP is accepted.
  for (const char* p : {"PRESS", "", "anything at all, even a very long payload of text"}) {
    for (bool on : {false, true}) {
      for (bool retained : {false, true}) {
        const CommandResult r = cmd("rd6024/1a2b3c/set/stop", p, on, retained);
        CHECK(r.ok());
        CHECK_EQ(r.command.kind, CommandKind::stop);
      }
    }
  }
  const CommandResult r = parse_command(kRoot, "rd6024/1a2b3c/set/stop", 22, nullptr, 5, true, false);
  CHECK(r.ok());
}

TEST(commands_off_accepts_only_output_off_and_stop) {
  CHECK(cmd("rd6024/1a2b3c/set/output", "OFF", false).ok());
  const std::string off =
      "MQTT commands are off: only set/output OFF and set/stop are accepted. An admin can turn "
      "them on in the MQTT settings.";
  for (const char* t : {"rd6024/1a2b3c/set/v_set", "rd6024/1a2b3c/set/i_set"}) {
    const CommandResult r = cmd(t, "1", false);
    CHECK_EQ(r.status, CommandStatus::refused);
    CHECK_EQ(r.text(), off.c_str());
  }
  CHECK_EQ(cmd("rd6024/1a2b3c/set/output", "ON", false).text(), off.c_str());
  CHECK_EQ(cmd("rd6024/1a2b3c/set/stop_release", "PRESS", false).text(), off.c_str());
}

TEST(retained_commands_are_refused_unless_safe) {
  CHECK(cmd("rd6024/1a2b3c/set/output", "OFF", true, true).ok());
  CHECK(cmd("rd6024/1a2b3c/set/stop", "PRESS", true, true).ok());
  CommandResult r = cmd("rd6024/1a2b3c/set/output", "ON", true, true);
  CHECK_EQ(r.status, CommandStatus::refused);
  CHECK_EQ(r.text(),
           "Ignored a retained output ON command: a stored command is never run when the "
           "controller connects. Publish commands without the retain flag.");
  CHECK_EQ(cmd("rd6024/1a2b3c/set/v_set", "5", true, true).status, CommandStatus::refused);
  CHECK_EQ(cmd("rd6024/1a2b3c/set/stop_release", "PRESS", true, true).status, CommandStatus::refused);
}

TEST(strict_payloads) {
  const char* bad_numbers[] = {"12,5", "12V", " 12", "12 ", "+1", ".5", "5.", "01", "1e", "1e+",
                               "nan", "NaN", "inf", "-inf", "0x10", "1..2", "--1", "1-"};
  for (const char* p : bad_numbers) {
    const CommandResult r = cmd("rd6024/1a2b3c/set/v_set", p);
    CHECK_EQ(r.status, CommandStatus::refused);
    CHECK_EQ(r.text(), "set/v_set needs a plain number such as 12.5 (a point for decimals, no unit, no spaces).");
  }
  CHECK_EQ(cmd("rd6024/1a2b3c/set/i_set", "").text(), "set/i_set needs a number; the message was empty.");
  CHECK_EQ(cmd("rd6024/1a2b3c/set/i_set", "1.0000000000000000000000001").text(),
           "set/i_set needs a plain number; the message is too long to be one.");
  CHECK_EQ(cmd("rd6024/1a2b3c/set/v_set", "1e999").text(), "set/v_set needs a number within the supply's range.");
  CHECK_EQ(cmd("rd6024/1a2b3c/set/v_set", "2e6").text(), "set/v_set needs a number within the supply's range.");
  CHECK_EQ(cmd("rd6024/1a2b3c/set/v_set", "-1").text(), "set/v_set cannot be negative.");
  // A number with a NUL inside is not a number (the payload is bytes, not a C string).
  const CommandResult nul = parse_command(kRoot, "rd6024/1a2b3c/set/v_set", 23, "12\0" "5", 4, false, true);
  CHECK_EQ(nul.status, CommandStatus::refused);

  for (const char* p : {"on", "On", "1", "true", "ON ", "", "OFF\n"}) {
    const CommandResult r = cmd("rd6024/1a2b3c/set/output", p);
    CHECK_EQ(r.status, CommandStatus::refused);
    CHECK_EQ(r.text(), "set/output takes ON or OFF (in capitals).");
  }
  CHECK_EQ(cmd("rd6024/1a2b3c/set/stop_release", "press").text(), "set/stop_release takes PRESS.");
  CHECK_EQ(cmd("rd6024/1a2b3c/set/stop_release", "").status, CommandStatus::refused);
}

TEST(topics_not_ours_or_unknown) {
  CHECK_EQ(cmd("rd6024/other/set/output", "OFF").status, CommandStatus::not_ours);
  CHECK_EQ(cmd("rd6024/1a2b3c/state", "x").status, CommandStatus::not_ours);
  CHECK_EQ(cmd("rd6024/1a2b3c/set/", "x").status, CommandStatus::not_ours);
  CHECK_EQ(cmd("rd6024/1a2b3c", "x").status, CommandStatus::not_ours);
  CHECK_EQ(cmd("rd6024/1a2b3cX/set/stop", "x").status, CommandStatus::not_ours);
  const CommandResult r = cmd("rd6024/1a2b3c/set/power", "1");
  CHECK_EQ(r.status, CommandStatus::refused);
  CHECK_EQ(r.text(),
           "Unknown MQTT command topic: the commands are set/output, set/v_set, set/i_set, "
           "set/stop and set/stop_release.");
  CHECK_EQ(cmd("rd6024/1a2b3c/set/stop/x", "1").status, CommandStatus::refused);
  CHECK_EQ(cmd("rd6024/1a2b3c/set/STOP", "1").status, CommandStatus::refused);
  // The topic is length-delimited: what follows it is not read.
  const char t[] = "rd6024/1a2b3c/set/stopXXXX";
  CHECK_EQ(parse_command(kRoot, t, 22, "", 0, false, false).command.kind, CommandKind::stop);
}

TEST(commands_to_guard_requests) {
  Command c;
  c.kind = CommandKind::output_on;
  Setpoints s = to_setpoints(c);
  CHECK(s.on && *s.on);
  CHECK(!s.v_set && !s.i_set);
  c.kind = CommandKind::output_off;
  CHECK(!*to_setpoints(c).on);
  c.kind = CommandKind::v_set;
  c.value = 12.5f;
  s = to_setpoints(c);
  CHECK(s.v_set && *s.v_set == 12.5f);
  CHECK(!s.on);
  c.kind = CommandKind::i_set;
  c.value = 1.5f;
  CHECK(*to_setpoints(c).i_set == 1.5f);
  c.kind = CommandKind::stop;
  s = to_setpoints(c);
  CHECK(!s.on && !s.v_set && !s.i_set);
  CHECK_EQ(command_name(CommandKind::output_on), "output ON");
  CHECK_EQ(command_name(CommandKind::stop_release), "stop_release");
}

TEST(an_accepted_set_passes_the_guard_as_the_web_ui_does) {
  // The firmware's path: parse, then Guard::check(Source::manual, ...), as for POST /api/output.
  const Model* m = model_by_name("rd6024");
  REQUIRE(m != nullptr);
  Guard g(hardware_limits(*m), 0.01f, 0.01f);
  Setpoints current;
  current.v_set = 5.0f;
  current.i_set = 1.0f;
  current.on = false;
  CommandResult r = cmd("rd6024/1a2b3c/set/v_set", "70");
  REQUIRE(r.ok());  // the parser does not know the limits ...
  CHECK_EQ(g.check(Source::manual, to_setpoints(r.command), current).verdict, Verdict::refused);  // ... the guard does
  r = cmd("rd6024/1a2b3c/set/v_set", "12");
  CHECK(g.check(Source::manual, to_setpoints(r.command), current).ok());
}

TEST(late_commands_are_refused_except_off_and_stop) {
  const char* root = "rd6024/1a2b3c";
  auto parse = [&](const char* t, const char* p) {
    return parse_command(root, t, std::strlen(t), p, std::strlen(p), false, true);
  };
  const CommandResult on = parse("rd6024/1a2b3c/set/output", "ON");
  REQUIRE(on.ok());
  CHECK(check_age(on, 0).ok());
  CHECK(check_age(on, kCommandMaxAgeMs).ok());
  const CommandResult late = check_age(on, kCommandMaxAgeMs + 1);
  CHECK(late.status == CommandStatus::refused);
  CHECK_EQ(std::string(late.text()),
           std::string("Ignored a late output ON command: it waited more than 2 s to run, so it may "
                       "no longer be meant. Send it again."));
  CHECK(check_age(parse("rd6024/1a2b3c/set/v_set", "12"), 5000).status == CommandStatus::refused);
  CHECK(check_age(parse("rd6024/1a2b3c/set/i_set", "1"), 5000).status == CommandStatus::refused);
  CHECK(check_age(parse("rd6024/1a2b3c/set/stop_release", "PRESS"), 5000).status ==
        CommandStatus::refused);
  // the safe ones run however late
  CHECK(check_age(parse("rd6024/1a2b3c/set/output", "OFF"), 60000).ok());
  CHECK(check_age(parse("rd6024/1a2b3c/set/stop", ""), 60000).ok());
  // a refusal or not-ours stays as it is
  const CommandResult bad = parse("rd6024/1a2b3c/set/v_set", "x");
  CHECK_EQ(std::string(check_age(bad, 60000).text()), std::string(bad.text()));
  CHECK(check_age(parse("other/x", "1"), 60000).status == CommandStatus::not_ours);
}

// Codex review: a STOP runs at once in the handler; a release or an output ON queued before it
// must not run after it and undo it.
TEST(commands_queued_before_a_stop_do_not_run_after_it) {
  const char* root = "rd6024/1a2b3c";
  auto parse = [&](const char* t, const char* p) {
    return parse_command(root, t, std::strlen(t), p, std::strlen(p), false, true);
  };
  const CommandResult rel = parse("rd6024/1a2b3c/set/stop_release", "PRESS");
  REQUIRE(rel.ok());
  CHECK(check_stop_order(rel, false).ok());
  const CommandResult r = check_stop_order(rel, true);
  CHECK(r.status == CommandStatus::refused);
  CHECK_EQ(std::string(r.text()),
           std::string("Ignored a stop_release command that arrived before a STOP: STOP always wins. "
                       "Send it again if it is still meant."));
  CHECK(check_stop_order(parse("rd6024/1a2b3c/set/output", "ON"), true).status == CommandStatus::refused);
  CHECK(check_stop_order(parse("rd6024/1a2b3c/set/v_set", "12"), true).status == CommandStatus::refused);
  CHECK(check_stop_order(parse("rd6024/1a2b3c/set/i_set", "1"), true).status == CommandStatus::refused);
  // the safe ones still run
  CHECK(check_stop_order(parse("rd6024/1a2b3c/set/output", "OFF"), true).ok());
  CHECK(check_stop_order(parse("rd6024/1a2b3c/set/stop", ""), true).ok());
  // a refusal or not-ours stays as it is
  const CommandResult bad = parse("rd6024/1a2b3c/set/v_set", "x");
  CHECK_EQ(std::string(check_stop_order(bad, true).text()), std::string(bad.text()));
  CHECK(check_stop_order(parse("other/x", "1"), true).status == CommandStatus::not_ours);
}
