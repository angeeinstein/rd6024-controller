// SCPI (docs/spec/instruments.md "SCPI"): parser, command table, error queue, status registers,
// modes, and that every write is one of the typed requests (never a register write).
#include <cstdio>
#include <optional>
#include <string>

#include "fake_remote.h"
#include "rx_spill.h"
#include "scpi.h"
#include "testing.h"

using namespace rdc;
using rdc::scpi::Session;

namespace {

struct Bench {
  FakeRemote supply;
  Session s{supply};
  int64_t now = 1000;

  Bench() {
    supply.live();
    s.set_mode(RemoteMode::control);
  }

  // Sends one line, returns what the session answered (all of it, '\n' included).
  std::string cmd(const std::string& line) {
    const std::string l = line + "\n";
    CHECK_EQ(s.feed(l.data(), l.size()), l.size());
    s.process(now);
    std::string out(s.output(), s.output_len());
    s.consume(s.output_len());
    return out;
  }
  // Sends one line and leaves its answers in the output (a line may answer in parts: its answers
  // go out as they are made, also before a *OPC? on it ends).
  void send(const std::string& line) {
    const std::string l = line + "\n";
    CHECK_EQ(s.feed(l.data(), l.size()), l.size());
    s.process(now);
  }
  std::string next_error() { return cmd("SYST:ERR?"); }
  int error_code() {
    const std::string e = next_error();
    return std::atoi(e.c_str());
  }
};

}  // namespace

TEST(idn_names_the_supply_and_both_firmwares) {
  Bench b;
  CHECK_EQ(b.cmd("*IDN?"), std::string("RIDEN,RD6024,12345,1.36/0.1.0\n"));
}

TEST(idn_before_the_supply_answered_says_unknown_not_zero) {
  FakeRemote supply;
  Session s(supply);
  s.set_mode(RemoteMode::read);
  const char* l = "*idn?\n";
  s.feed(l, std::strlen(l));
  s.process(0);
  CHECK_EQ(std::string(s.output(), s.output_len()), std::string("RIDEN,unknown,unknown,unknown/0.1.0\n"));
}

TEST(keywords_short_long_any_case_and_optional_nodes) {
  Bench b;
  CHECK_EQ(b.cmd("VOLT?"), std::string("12.000\n"));
  CHECK_EQ(b.cmd("voltage?"), std::string("12.000\n"));
  CHECK_EQ(b.cmd("SOUR:VOLT:LEV:IMM:AMPL?"), std::string("12.000\n"));
  CHECK_EQ(b.cmd(":source:Volt:level?"), std::string("12.000\n"));
  CHECK_EQ(b.cmd("CURR?"), std::string("1.5000\n"));
  CHECK_EQ(b.cmd("MEAS:VOLT?"), std::string("11.980\n"));
  CHECK_EQ(b.cmd("MEASure:SCALar:CURRent:DC?"), std::string("0.7500\n"));
  CHECK_EQ(b.cmd("MEAS:POW?"), std::string("8.980\n"));
  CHECK_EQ(b.cmd("MEAS:VOLT:INP?"), std::string("65.00\n"));
  CHECK_EQ(b.cmd("OUTP?"), std::string("1\n"));
  CHECK_EQ(b.cmd("OUTP:STAT?"), std::string("1\n"));
  CHECK_EQ(b.cmd("OUTP1?"), std::string("1\n"));  // numeric suffix 1
  CHECK_EQ(b.cmd("OUTP:MODE?"), std::string("CV\n"));
  CHECK_EQ(b.cmd("SYST:VERS?"), std::string("1999.0\n"));
  CHECK_EQ(b.cmd("VOLT:PROT?"), std::string("13.000\n"));
  CHECK_EQ(b.cmd("CURR:PROT:LEV?"), std::string("2.0000\n"));
  CHECK_EQ(b.cmd("MEAS:CHAR?"), std::string("0.125\n"));
  CHECK_EQ(b.cmd("MEAS:ENER?"), std::string("1.500\n"));
  CHECK_EQ(b.cmd("SYST:BEEP?"), std::string("1\n"));
  CHECK_EQ(b.cmd("DISP:BRIG?"), std::string("4\n"));
  CHECK_EQ(b.cmd("SYST:DATE?"), std::string("2026,12,21\n"));
  CHECK_EQ(b.cmd("SYST:TIME?"), std::string("10,30,5\n"));
  CHECK_EQ(b.cmd("SYST:STOP:STAT?"), std::string("0\n"));
  CHECK_EQ(b.cmd("*TST?"), std::string("0\n"));
  CHECK_EQ(b.cmd("SYST:ERR?"), std::string("0,\"No error\"\n"));
}

TEST(missing_and_stale_readings_answer_not_a_number_never_zero) {
  Bench b;
  b.supply.rd.st.v_out.reset();
  b.supply.rd.st.i_set.reset();
  b.supply.rd.st.output.reset();
  b.supply.rd.st.ah.reset();
  CHECK_EQ(b.cmd("MEAS:VOLT?"), std::string("9.91E+37\n"));
  CHECK_EQ(b.cmd("CURR?"), std::string("9.91E+37\n"));
  CHECK_EQ(b.cmd("OUTP?"), std::string("9.91E+37\n"));
  CHECK_EQ(b.cmd("MEAS:CHAR?"), std::string("9.91E+37\n"));
  // No probe: outside -40..125 °C is "not connected".
  CHECK_EQ(b.cmd("MEAS:TEMP? PROB"), std::string("9.91E+37\n"));
  CHECK_EQ(b.cmd("MEAS:TEMP?"), std::string("31.0\n"));
  CHECK_EQ(b.cmd("MEAS:TEMP:THER:DC? SYST"), std::string("31.0\n"));
}

TEST(a_query_whose_answer_is_not_a_number_fails_without_an_answer) {
  Bench b;
  b.supply.rd.st.mode.reset();
  b.supply.rd.st.clock.reset();
  CHECK_EQ(b.cmd("OUTP:MODE?"), std::string(""));  // raw socket: nothing
  CHECK_EQ(b.error_code(), -240);
  b.s.set_empty_answers(true);  // VXI-11: the empty answer's mark, in order
  CHECK_EQ(b.cmd("OUTP:MODE?;OUTP:MODE?"), std::string(1, scpi::kEmptyAnswer));
  CHECK_EQ(b.cmd("OUTP:MODE?\nCURR?"), std::string(1, scpi::kEmptyAnswer) + "1.5000\n");
  CHECK_EQ(b.cmd("CURR?;OUTP:MODE?"), std::string("1.5000\n"));  // one answered: the line answers
  b.s.reset();
  b.s.set_empty_answers(false);
  CHECK_EQ(b.cmd("SYST:DATE?"), std::string(""));
  CHECK_EQ(b.error_code(), -240);
}

TEST(several_commands_on_a_line_answer_together) {
  Bench b;
  CHECK_EQ(b.cmd("MEAS:VOLT?;CURR?"), std::string("11.980;0.7500\n"));  // CURR under MEAS: (the path)
  CHECK_EQ(b.cmd("VOLT?;:MEAS:CURR?;*TST?"), std::string("12.000;0.7500;0\n"));
  CHECK_EQ(b.cmd(";;VOLT?;"), std::string("12.000\n"));
}

TEST(path_rule_and_the_lenient_fallback) {
  Bench b;
  b.cmd("SOUR:VOLT 5;CURR 1");
  REQUIRE(b.supply.calls.size() == 2u);
  CHECK(b.supply.calls[1].sp.i_set && *b.supply.calls[1].sp.i_set == 1.0f);
  b.supply.calls.clear();
  b.cmd("VOLT:PROT 50;CURR 2");  // VOLT:CURR does not exist: from the root
  REQUIRE(b.supply.calls.size() == 2u);
  CHECK(b.supply.calls[0].kind == FakeRemote::Kind::protection_set);
  CHECK(b.supply.calls[1].kind == FakeRemote::Kind::set_output);
  CHECK(b.supply.calls[1].sp.i_set && *b.supply.calls[1].sp.i_set == 2.0f);
  CHECK_EQ(b.error_code(), 0);
}

namespace {

// The command the last command of `line` names, as resolve_header reads it, walking the line's
// headers from the root: -1 for none. The table below has no ';' inside quotes.
int resolved_last(const std::string& line) {
  scpi::Path path{};
  int id = -1;
  size_t pos = 0;
  for (;;) {
    size_t end = line.find(';', pos);
    if (end == std::string::npos) end = line.size();
    std::string unit = line.substr(pos, end - pos);
    const size_t a = unit.find_first_not_of(' ');
    unit = a == std::string::npos ? "" : unit.substr(a);
    const std::string header = unit.substr(0, unit.find(' '));
    scpi::CommandId c{};
    if (!header.empty()) id = scpi::resolve_header(header.data(), header.size(), path, c) ? static_cast<int>(c) : -1;
    if (end == line.size()) return id;
    pos = end + 1;
  }
}

}  // namespace

TEST(resolve_header_names_the_command_the_parser_executes) {
  using C = scpi::CommandId;
  struct Case {
    const char* line;
    int id;  // -1: no command
  };
  const Case cases[] = {
      {"OUTP:STAT ON;*WAI;STAT OFF", static_cast<int>(C::outp)},  // *WAI keeps the path
      {"OUTP:STAT ON;*WAI;STAT 0", static_cast<int>(C::outp)},
      {"outp:stat on;stat off", static_cast<int>(C::outp)},
      {":OUTPUT:STATE 0", static_cast<int>(C::outp)},
      {"OUTP1 OFF", static_cast<int>(C::outp)},
      {"OUTP:MODE?;STAT OFF", static_cast<int>(C::outp)},
      {"SYST:ERR?;OUTP OFF", static_cast<int>(C::outp)},  // from the root
      {"OUTP ON;STAT OFF", -1},                            // OUTP leaves the root as the path
      {"OUTP:STAT ON;VOLT 1;STAT OFF", -1},                // VOLT from the root: the path is the root
      {"OUTP:PROT:CLE;STAT OFF", -1},
      {"STAT OFF", -1},
      {"SYST:ERR?;STOP", static_cast<int>(C::stop)},
      {"SYST:ERR?;*CLS;STOP", static_cast<int>(C::stop)},  // a common command keeps the path
      {"SYST:ERR?;FOO;STOP", static_cast<int>(C::stop)},   // so does an undefined header
      {"SYST:ERR?;:SYST:STOP", static_cast<int>(C::stop)},
      {"SYST:STOP:STAT?;REL", static_cast<int>(C::stop_release)},
      {"SYST:STOP:STAT?", static_cast<int>(C::stop_state)},
      {"SYST:STOP?", -1},  // no query form
      {"STOP", -1},
      {"*RST", static_cast<int>(C::rst)},
      {"*rst", static_cast<int>(C::rst)},
      {"*RST?", -1},
      {"SOUR:VOLT 5;CURR 1", static_cast<int>(C::curr)},
      {"VOLT:PROT 50;CURR 2", static_cast<int>(C::curr)},  // the lenient fallback
      {"VOLT:PROT:LEV 50;TRIP?", static_cast<int>(C::volt_trip)},
      {"VOLT:PROT 50;TRIP?", -1},  // the path is VOLT: VOLT:TRIP does not exist
      {"MEAS:VOLT?;CURR?", static_cast<int>(C::meas_curr)},
      {"OUTP#", -1},
      {"OUTP::STAT OFF", -1},
  };
  for (const Case& c : cases) {
    Bench b;
    b.cmd(c.line);
    const std::optional<scpi::CommandId> ran = b.s.last_command();
    const int executed = ran ? static_cast<int>(*ran) : -1;
    const bool ok = CHECK_EQ(executed, c.id) & CHECK_EQ(resolved_last(c.line), executed);
    if (!ok) std::printf("        in \"%s\"\n", c.line);
  }
}

TEST(setpoints_with_units_and_min_max_def) {
  Bench b;
  b.cmd("VOLT 12.5");
  b.cmd("VOLT 500 mV");
  b.cmd("VOLT 1.5V");
  b.cmd("CURR 250MA");
  b.cmd("CURR 2.5e-1 A");
  b.cmd("VOLT MAX");
  b.cmd("CURR MIN");
  b.cmd("VOLT DEF");
  b.cmd("VOLT:LIM 7");
  b.cmd("CURR:LIM 0.5");
  REQUIRE(b.supply.calls.size() == 10u);
  CHECK_NEAR(*b.supply.calls[0].sp.v_set, 12.5, 1e-6);
  CHECK_NEAR(*b.supply.calls[1].sp.v_set, 0.5, 1e-6);
  CHECK_NEAR(*b.supply.calls[2].sp.v_set, 1.5, 1e-6);
  CHECK_NEAR(*b.supply.calls[3].sp.i_set, 0.25, 1e-6);
  CHECK_NEAR(*b.supply.calls[4].sp.i_set, 0.25, 1e-6);
  CHECK_NEAR(*b.supply.calls[5].sp.v_set, 60.0, 1e-6);
  CHECK_NEAR(*b.supply.calls[6].sp.i_set, 0.0, 1e-6);
  CHECK_NEAR(*b.supply.calls[7].sp.v_set, 0.0, 1e-6);
  CHECK_NEAR(*b.supply.calls[8].sp.v_set, 7.0, 1e-6);
  CHECK_NEAR(*b.supply.calls[9].sp.i_set, 0.5, 1e-6);
  for (const auto& c : b.supply.calls) {
    CHECK(!c.sp.on);  // a setpoint never switches the output
  }
  CHECK_EQ(b.cmd("VOLT? MAX"), std::string("60.000\n"));
  CHECK_EQ(b.cmd("CURR? MAX"), std::string("24.0000\n"));
  CHECK_EQ(b.cmd("VOLT? MIN"), std::string("0.000\n"));
  CHECK_EQ(b.error_code(), 0);
}

TEST(parse_errors_go_to_the_queue_with_their_codes) {
  Bench b;
  b.cmd("VOLT 5 A");
  CHECK_EQ(b.error_code(), -131);
  b.cmd("VOLT 5 KV");
  CHECK_EQ(b.error_code(), -131);
  b.cmd("VOLT abc");
  CHECK_EQ(b.error_code(), -104);
  b.cmd("VOLT");
  CHECK_EQ(b.error_code(), -109);
  b.cmd("VOLT 1,2");
  CHECK_EQ(b.error_code(), -108);
  b.cmd("FOO:BAR 1");
  CHECK_EQ(b.error_code(), -113);
  b.cmd("MEAS:VOLT 5");  // query only
  CHECK_EQ(b.error_code(), -113);
  b.cmd("*RST?");
  CHECK_EQ(b.error_code(), -113);
  b.cmd("VOLT -1");
  CHECK_EQ(b.error_code(), -222);
  b.cmd("VO#LT 1");
  CHECK_EQ(b.error_code(), -102);
  b.cmd("VOLT::LEV 1");
  CHECK_EQ(b.error_code(), -102);
  b.cmd("DISP:BRIG 6");
  CHECK_EQ(b.error_code(), -222);
  b.cmd("*RCL 0");
  CHECK_EQ(b.error_code(), -222);
  b.cmd("MEAS:TEMP? FOO");
  CHECK_EQ(b.error_code(), -224);
  b.cmd("OUTP MAYBE");
  CHECK_EQ(b.error_code(), -104);
  b.cmd("SYST:DATE 2026,2,30");
  CHECK_EQ(b.error_code(), -222);
  CHECK(b.supply.calls.empty());
  CHECK_EQ(b.error_code(), 0);
}

TEST(error_text_carries_the_controllers_sentence) {
  Bench b;
  b.supply.outcome = RemoteOutcome::refused;
  b.supply.sentence = "70.0 V is above the limit of 60.0 V.";
  b.cmd("VOLT 70");
  CHECK_EQ(b.next_error(), std::string("-222,\"Data out of range; 70.0 V is above the limit of 60.0 V.\"\n"));
  b.supply.outcome = RemoteOutcome::conflict;
  b.supply.sentence = "A charge controls the output.";
  b.cmd("VOLT 5");
  CHECK_EQ(b.error_code(), -221);
  b.supply.outcome = RemoteOutcome::link;
  b.supply.sentence = "The supply is not answering right now.";
  b.cmd("OUTP ON");
  CHECK_EQ(b.error_code(), -240);
  b.supply.outcome = RemoteOutcome::busy;
  b.cmd("CURR 1");
  CHECK_EQ(b.error_code(), -221);
}

TEST(error_queue_holds_16_and_ends_with_overflow) {
  Bench b;
  for (int k = 0; k < 20; ++k) b.cmd("NOPE");
  CHECK_EQ(b.cmd("SYST:ERR:COUN?"), std::string("16\n"));
  for (int k = 0; k < 15; ++k) CHECK_EQ(b.error_code(), -113);
  CHECK_EQ(b.next_error(), std::string("-350,\"Queue overflow\"\n"));
  CHECK_EQ(b.next_error(), std::string("0,\"No error\"\n"));
}

TEST(read_mode_refuses_writes_but_not_output_off_and_stop) {
  Bench b;
  b.s.set_mode(RemoteMode::read);
  b.cmd("VOLT 5");
  CHECK_EQ(b.error_code(), -203);
  b.cmd("OUTP ON");
  CHECK_EQ(b.error_code(), -203);
  b.cmd("*RCL 1");
  CHECK_EQ(b.error_code(), -203);
  b.cmd("SYST:STOP:REL");
  CHECK_EQ(b.error_code(), -203);
  b.cmd("SYST:BEEP OFF");
  CHECK_EQ(b.error_code(), -203);
  CHECK(b.supply.calls.empty());
  b.cmd("OUTP OFF");
  b.cmd("OUTP 0");
  b.cmd("SYST:STOP");
  b.cmd("*RST");
  CHECK_EQ(b.error_code(), 0);
  REQUIRE(b.supply.calls.size() == 4u);
  CHECK(b.supply.calls[0].sp.on && !*b.supply.calls[0].sp.on);
  CHECK(b.supply.calls[1].sp.on && !*b.supply.calls[1].sp.on);
  CHECK(b.supply.calls[2].kind == FakeRemote::Kind::stop);
  CHECK(b.supply.calls[3].sp.on && !*b.supply.calls[3].sp.on && !b.supply.calls[3].sp.v_set);
  // Reading works.
  CHECK_EQ(b.cmd("VOLT?"), std::string("12.000\n"));
}

TEST(rst_only_switches_the_output_off) {
  Bench b;
  b.cmd("*RST");
  REQUIRE(b.supply.calls.size() == 1u);
  const auto& c = b.supply.calls[0];
  CHECK(c.kind == FakeRemote::Kind::set_output);
  CHECK(c.sp.on && !*c.sp.on);
  CHECK(!c.sp.v_set && !c.sp.i_set);
}

TEST(other_writes_map_to_their_requests) {
  Bench b;
  b.cmd("OUTP ON");
  b.cmd("VOLT:PROT 20");
  b.cmd("CURR:PROT 3 A");
  b.cmd("OUTP:PROT:CLE");
  b.cmd("*RCL 3");
  b.cmd("SYST:BEEP OFF");
  b.cmd("DISP:BRIG 2");
  b.cmd("SYST:DATE 2027,1,2");
  b.cmd("SYST:TIME 23,59,58");
  b.cmd("SYST:STOP");
  b.cmd("SYST:STOP:REL");
  REQUIRE(b.supply.calls.size() == 11u);
  CHECK(*b.supply.calls[0].sp.on);
  CHECK_NEAR(*b.supply.calls[1].ovp, 20.0, 1e-6);
  CHECK(!b.supply.calls[1].ocp);
  CHECK_NEAR(*b.supply.calls[2].ocp, 3.0, 1e-6);
  CHECK(b.supply.calls[3].kind == FakeRemote::Kind::protection_clear);
  CHECK_EQ(b.supply.calls[4].n, 3);
  CHECK(b.supply.calls[5].settings.value[3] && *b.supply.calls[5].settings.value[3] == 0);
  CHECK(b.supply.calls[6].settings.value[6] && *b.supply.calls[6].settings.value[6] == 2);
  // The clock is written as a whole: the date with the time as read, the time with the date just
  // written (the readings do not show it yet).
  CHECK_EQ(b.supply.calls[7].clock.year, 2027);
  CHECK_EQ(b.supply.calls[7].clock.day, 2);
  CHECK_EQ(b.supply.calls[7].clock.hour, 10);
  CHECK_EQ(b.supply.calls[8].clock.year, 2027);
  CHECK_EQ(b.supply.calls[8].clock.second, 58);
  CHECK(b.supply.calls[9].kind == FakeRemote::Kind::stop);
  CHECK(b.supply.calls[10].kind == FakeRemote::Kind::stop_release);
  CHECK_EQ(b.error_code(), 0);
}

TEST(protection_min_is_the_setpoint_and_max_the_ceiling) {
  Bench b;
  b.cmd("VOLT:PROT MIN");
  b.cmd("CURR:PROT MAX");
  REQUIRE(b.supply.calls.size() == 2u);
  CHECK_NEAR(*b.supply.calls[0].ovp, 12.0, 1e-6);
  CHECK_NEAR(*b.supply.calls[1].ocp, 25.2, 1e-5);
  CHECK_EQ(b.cmd("VOLT:PROT? MAX"), std::string("62.000\n"));
}

TEST(tripped_queries) {
  Bench b;
  CHECK_EQ(b.cmd("VOLT:PROT:TRIP?;CURR:PROT:TRIP?"), std::string("0;0\n"));
  b.supply.rd.st.protection = Protection::ocp;
  CHECK_EQ(b.cmd("VOLT:PROT:TRIP?;CURR:PROT:TRIP?"), std::string("0;1\n"));
  b.supply.rd.st.protection.reset();
  CHECK_EQ(b.cmd("SOUR:VOLT:PROT:TRIP?"), std::string("9.91E+37\n"));
}

TEST(status_registers_follow_ieee_488_2) {
  Bench b;
  CHECK_EQ(b.cmd("*ESR?"), std::string("128\n"));  // power on
  CHECK_EQ(b.cmd("*ESR?"), std::string("0\n"));    // read clears it
  b.cmd("*ESE 60");
  CHECK_EQ(b.cmd("*ESE?"), std::string("60\n"));
  b.cmd("NOPE");  // command error -> CME (32)
  CHECK_EQ(b.s.status_byte() & (scpi::kStbEav | scpi::kStbEsb), scpi::kStbEav | scpi::kStbEsb);
  b.cmd("*SRE 32");
  CHECK((b.s.status_byte() & scpi::kStbRqs) != 0);
  CHECK_EQ(b.cmd("*ESR?"), std::string("32\n"));
  b.cmd("*CLS");
  CHECK_EQ(b.cmd("SYST:ERR:COUN?"), std::string("0\n"));
  CHECK_EQ(b.cmd("*STB?"), std::string("0\n"));
  b.cmd("VOLT 70 A");  // -131: CME
  b.supply.outcome = RemoteOutcome::refused;
  b.cmd("VOLT 70");  // -222: EXE
  CHECK_EQ(b.cmd("*ESR?"), std::string("48\n"));
}

TEST(opc_query_waits_for_the_writes) {
  Bench b;
  b.supply.settled = false;
  CHECK_EQ(b.cmd("VOLT 5;*OPC?;VOLT?"), std::string(""));
  CHECK(b.s.busy());
  // Lines sent meanwhile wait behind it.
  const char* more = "CURR?\n";
  b.s.feed(more, std::strlen(more));
  b.now += 500;
  b.s.process(b.now);
  CHECK_EQ(b.s.output_len(), 0u);
  b.supply.settled = true;
  b.s.process(b.now);
  CHECK(!b.s.busy());
  CHECK_EQ(std::string(b.s.output(), b.s.output_len()), std::string("1;12.000\n1.5000\n"));
}

// A program's ramp: its next write is queued in the step that confirms the last one, so the writes
// are never settled when a session looks. What was written before the question counts.
TEST(opc_ends_while_a_ramp_keeps_writing) {
  Bench b;
  b.cmd("*ESR?");
  b.supply.settled = false;
  b.supply.moments = 7;
  b.cmd("VOLT 5;*OPC");
  CHECK_EQ(b.cmd("*ESR?"), std::string("0\n"));
  CHECK_EQ(b.cmd("*OPC?"), std::string(""));  // a moment before the question does not count
  CHECK(b.s.busy());
  b.supply.moments = 8;
  b.s.process(b.now);
  CHECK(!b.s.busy());
  CHECK_EQ(std::string(b.s.output(), b.s.output_len()), std::string("1\n"));
  b.s.consume(b.s.output_len());
  CHECK_EQ(b.cmd("*ESR?"), std::string("1\n"));
  CHECK_EQ(b.cmd("*WAI;*OPC?"), std::string(""));
  b.supply.moments = 9;  // ends the *WAI; the *OPC? after it asks again
  b.s.process(b.now);
  CHECK(b.s.busy());
  b.supply.moments = 10;
  b.s.process(b.now);
  CHECK_EQ(std::string(b.s.output(), b.s.output_len()), std::string("1\n"));
  b.s.consume(b.s.output_len());
  // Its own write was confirmed: a failure after that is somebody else's.
  b.supply.failures = 1;
  b.s.process(b.now);
  CHECK_EQ(b.s.errors().size(), 0u);
}

TEST(opc_query_gives_up_after_10_s_with_an_error) {
  Bench b;
  b.supply.settled = false;
  b.cmd("*OPC?");
  b.now += scpi::kOpcTimeoutMs;
  b.s.process(b.now);
  CHECK_EQ(std::string(b.s.output(), b.s.output_len()), std::string("1\n"));
  b.s.consume(b.s.output_len());
  CHECK_EQ(b.error_code(), -240);
}

TEST(opc_sets_the_esr_bit_once_settled) {
  Bench b;
  b.cmd("*ESR?");
  b.supply.settled = false;
  b.cmd("*OPC");
  CHECK_EQ(b.cmd("*ESR?"), std::string("0\n"));
  b.supply.settled = true;
  b.s.process(b.now);
  CHECK_EQ(b.cmd("*ESR?"), std::string("1\n"));
}

TEST(a_later_write_failure_is_reported_to_the_session_that_wrote) {
  Bench b;
  b.supply.settled = false;
  b.cmd("VOLT 5");
  b.supply.failures = 1;
  b.s.process(b.now);
  CHECK_EQ(b.error_code(), -240);
  // Another session that did not write is not blamed.
  Session other(b.supply);
  other.set_mode(RemoteMode::control);
  b.supply.failures = 2;
  other.process(b.now);
  CHECK_EQ(other.errors().size(), 0u);
}

TEST(lines_split_over_feeds_and_crlf) {
  Bench b;
  const char* a = "MEAS:VO";
  const char* c = "LT?\r\nCURR?\r\n";
  b.s.feed(a, std::strlen(a));
  b.s.process(b.now);
  CHECK_EQ(b.s.output_len(), 0u);
  b.s.feed(c, std::strlen(c));
  b.s.process(b.now);
  CHECK_EQ(std::string(b.s.output(), b.s.output_len()), std::string("11.980\n1.5000\n"));
}

TEST(an_overlong_line_is_dropped_with_363) {
  Bench b;
  std::string longline(300, 'A');
  b.s.feed(longline.data(), longline.size());
  b.s.process(b.now);
  const std::string rest = "AAAA\nVOLT?\n";
  b.s.feed(rest.data(), rest.size());
  b.s.process(b.now);
  CHECK_EQ(std::string(b.s.output(), b.s.output_len()), std::string("12.000\n"));
  b.s.consume(b.s.output_len());
  CHECK_EQ(b.error_code(), -363);
  CHECK_EQ(b.error_code(), 0);
  CHECK(b.supply.calls.empty());
}

TEST(vxi_end_of_message_ends_a_line) {
  Bench b;
  const char* m = "VOLT?";
  b.s.feed(m, std::strlen(m));
  b.s.end_of_message();
  b.s.process(b.now);
  CHECK_EQ(std::string(b.s.output(), b.s.output_len()), std::string("12.000\n"));
}

namespace {

// Exactly kInputMax bytes: `first` as its own line, "*CLS" lines (8 bytes each, the first one
// padded to fit), and `last` without a '\n', as a VXI-11 device_write of 512 bytes with END.
std::string full_input(const std::string& last, const std::string& first = "") {
  std::string head = first.empty() ? "" : first + "\n";
  const size_t rest = scpi::kInputMax - head.size() - last.size();
  CHECK(rest >= 8);
  std::string s = head + "*CLS" + std::string(3 + rest % 8, ' ') + "\n";
  for (size_t k = 1; k < rest / 8; ++k) s += "*CLS   \n";
  s += last;
  CHECK_EQ(s.size(), scpi::kInputMax);
  return s;
}

}  // namespace

TEST(end_on_a_full_input_runs_its_lines_and_then_the_last_one) {
  // The review's case: 63 lines of "*CLS   " and "OUTP OFF", 512 bytes, with END. The input has
  // no room for the '\n': the lines stay, and OUTP OFF runs once they have made room.
  Bench b;
  b.cmd("BOGUS");  // an error in the queue, for *CLS to clear
  std::string m;
  for (int k = 0; k < 63; ++k) m += "*CLS   \n";
  m += "OUTP OFF";
  REQUIRE(m.size() == scpi::kInputMax);
  CHECK_EQ(b.s.feed(m.data(), m.size()), scpi::kInputMax);
  b.s.end_of_message();
  b.s.process(b.now);
  CHECK_EQ(b.s.input_len(), 0u);
  REQUIRE(b.supply.calls.size() == 1u);
  CHECK(b.supply.calls[0].kind == FakeRemote::Kind::set_output);
  CHECK(b.supply.calls[0].sp.on && !*b.supply.calls[0].sp.on);
  CHECK_EQ(b.s.errors().size(), 0u);  // *CLS ran; no -363
  CHECK_EQ(b.cmd("*ESR?"), std::string("0\n"));
}

TEST(end_owed_while_opc_waits_runs_stop_and_output_off_of_the_last_line_at_once) {
  Bench b;
  b.supply.settled = false;
  b.cmd("*OPC?");
  REQUIRE(b.s.busy());
  const std::string m = full_input("OUTP OFF;SYST:STOP");
  CHECK_EQ(b.s.feed(m.data(), m.size()), scpi::kInputMax);
  b.s.end_of_message();
  b.s.process(b.now);
  REQUIRE(b.s.busy());
  // The last line counts as complete: its OUTP OFF and STOP ran at once.
  REQUIRE(b.supply.calls.size() == 2u);
  CHECK(b.supply.calls[0].kind == FakeRemote::Kind::set_output && !*b.supply.calls[0].sp.on);
  CHECK(b.supply.calls[1].kind == FakeRemote::Kind::stop);
  b.now += 100;
  b.s.process(b.now);
  CHECK_EQ(b.supply.calls.size(), 2u);  // scanned once
  b.supply.settled = true;
  b.s.process(b.now);
  CHECK(!b.s.busy());
  CHECK_EQ(b.s.input_len(), 0u);
  // In its place: output off again, STOP not (marked as run).
  REQUIRE(b.supply.calls.size() == 3u);
  CHECK(b.supply.calls[2].kind == FakeRemote::Kind::set_output && !*b.supply.calls[2].sp.on);
  CHECK_EQ(std::string(b.s.output(), b.s.output_len()), std::string("1\n"));
  b.s.consume(b.s.output_len());
  CHECK_EQ(b.error_code(), 0);
}

TEST(end_on_a_full_input_that_is_one_line_drops_it_with_363) {
  Bench b;
  const std::string a(scpi::kInputMax, 'A');
  CHECK_EQ(b.s.feed(a.data(), a.size()), scpi::kInputMax);
  b.s.end_of_message();
  b.s.process(b.now);
  CHECK_EQ(b.s.input_len(), 0u);
  CHECK_EQ(b.error_code(), -363);
  CHECK_EQ(b.error_code(), 0);
  // The rest of a line already being dropped: dropped too, and reported once.
  const std::string start(300, 'A');
  b.s.feed(start.data(), start.size());
  b.s.process(b.now);
  CHECK_EQ(b.s.feed(a.data(), a.size()), scpi::kInputMax);
  b.s.end_of_message();
  b.s.process(b.now);
  CHECK_EQ(b.cmd("VOLT?"), std::string("12.000\n"));
  CHECK_EQ(b.error_code(), -363);
  CHECK_EQ(b.error_code(), 0);
  CHECK(b.supply.calls.empty());
}

TEST(end_owed_to_a_last_line_over_256_bytes_drops_it_with_363_and_runs_nothing_of_it) {
  Bench b;
  b.supply.settled = false;
  b.cmd("*OPC?");
  const std::string last = "OUTP OFF;SYST:STOP" + std::string(300 - 18, ' ');
  const std::string m = full_input(last, "VOLT?");
  CHECK_EQ(b.s.feed(m.data(), m.size()), scpi::kInputMax);
  b.s.end_of_message();
  b.s.process(b.now);
  CHECK(b.supply.calls.empty());  // nothing of it early
  b.supply.settled = true;
  b.s.process(b.now);
  CHECK_EQ(b.s.input_len(), 0u);
  CHECK(b.supply.calls.empty());  // nor in its turn
  CHECK_EQ(std::string(b.s.output(), b.s.output_len()), std::string("1\n12.000\n"));
  b.s.consume(b.s.output_len());
  CHECK_EQ(b.error_code(), -363);
  CHECK_EQ(b.error_code(), 0);
}

TEST(bytes_fed_while_end_is_owed_do_not_join_the_last_line) {
  // The input ends with "OUTP" and END: " OFF" sent after it is a line of its own, so no OUTP OFF
  // (neither early, as the kept bytes are scanned, nor in its turn).
  Bench b;
  b.supply.settled = false;
  b.cmd("*OPC?");
  const std::string m = full_input("OUTP");
  CHECK_EQ(b.s.feed(m.data(), m.size()), scpi::kInputMax);
  b.s.end_of_message();
  b.s.process(b.now);
  std::string kept = " OFF\n";
  CHECK_EQ(b.s.feed(kept.data(), kept.size()), 0u);
  b.s.run_urgent_in(&kept[0], kept.size(), b.now);
  CHECK(b.supply.calls.empty());
  b.supply.settled = true;
  b.s.process(b.now);
  CHECK_EQ(b.s.feed(kept.data(), kept.size()), kept.size());
  b.s.process(b.now);
  CHECK_EQ(b.s.input_len(), 0u);
  CHECK(b.supply.calls.empty());
  CHECK_EQ(std::string(b.s.output(), b.s.output_len()), std::string("1\n"));
  b.s.consume(b.s.output_len());
  CHECK_EQ(b.error_code(), -109);  // "OUTP": missing parameter
  CHECK_EQ(b.error_code(), -113);  // " OFF": undefined header
}

TEST(device_clear_and_reset_forget_an_owed_end) {
  // The owed line ("VOLT 1") is dropped with the input; what comes next is a line of its own.
  for (int how = 0; how < 2; ++how) {
    Bench b;
    b.supply.settled = false;
    b.cmd("*OPC?");
    const std::string m = full_input("VOLT 1");
    b.s.feed(m.data(), m.size());
    b.s.end_of_message();
    b.s.process(b.now);
    if (how == 0) {
      b.s.device_clear();
    } else {
      b.s.reset();
    }
    CHECK(!b.s.input_open_line());
    b.supply.settled = true;
    const std::string v = "VOLT 2";
    CHECK_EQ(b.s.feed(v.data(), v.size()), v.size());
    CHECK(b.s.input_open_line());
    b.s.end_of_message();
    b.s.process(b.now);
    REQUIRE(b.supply.calls.size() == 1u);
    CHECK_NEAR(*b.supply.calls[0].sp.v_set, 2.0, 1e-6);
    CHECK_EQ(b.error_code(), 0);
  }
}

TEST(device_clear_drops_input_output_and_waits) {
  Bench b;
  b.supply.settled = false;
  b.cmd("*OPC?");
  CHECK(b.s.busy());
  b.s.device_clear();
  CHECK(!b.s.busy());
  CHECK_EQ(b.cmd("VOLT?"), std::string("12.000\n"));
}

TEST(random_lines_never_reach_a_never_write_register) {
  // A fuzz of command-like lines (keywords, parameters, separators) in control mode.
  static const char* kParts[] = {"VOLT",  "CURR", "OUTP", "PROT", "SOUR", "MEAS",  "SYST", "STOP", "*RCL", "*RST",
                                 ":",     ";",    " ",    "?",    "1",    "MAX",   "ON",   "55",   "256",  "-3",
                                 "DATE",  "TIME", ",",    "LEV",  "CLE",  "BEEP",  "DISP", "BRIG", "MV",   "E3",
                                 "*OPC?", "TRIP", "LIM",  "MODE", "ERR",  "STAT",  "REL",  "62",   "\"",   "'"};
  Bench b;
  uint32_t seed = 12345;
  for (int line = 0; line < 20000; ++line) {
    std::string l;
    const int n = 1 + static_cast<int>(seed % 9);
    for (int k = 0; k < n; ++k) {
      seed = seed * 1103515245u + 12345u;
      l += kParts[(seed >> 16) % (sizeof(kParts) / sizeof(kParts[0]))];
    }
    b.cmd(l);
    if (b.s.busy()) b.s.device_clear();
  }
  CHECK(!b.supply.wrote_never_write());
  CHECK(!b.supply.calls.empty());
}

TEST(stop_never_waits_behind_opc) {
  Bench b;
  b.supply.settled = false;  // another source keeps writing: *OPC? would wait 10 s
  b.cmd("VOLT 5;*OPC?;SYST:STOP;VOLT?");
  REQUIRE(b.s.busy());
  // STOP of the waiting line ran at once.
  REQUIRE(b.supply.calls.size() == 2u);
  CHECK(b.supply.calls[1].kind == FakeRemote::Kind::stop);
  // And STOP in a line that came after the wait, too.
  const std::string later = "SYST:STOP\n";
  b.s.feed(later.data(), later.size());
  b.now += 100;
  b.s.process(b.now);
  REQUIRE(b.supply.calls.size() == 3u);
  CHECK(b.supply.calls[2].kind == FakeRemote::Kind::stop);
  b.now += 100;
  b.s.process(b.now);
  CHECK_EQ(b.supply.calls.size(), 3u);  // each only once
  b.supply.settled = true;
  b.s.process(b.now);
  CHECK(!b.s.busy());
  CHECK_EQ(b.supply.calls.size(), 3u);  // not again in their place
  CHECK_EQ(std::string(b.s.output(), b.s.output_len()), std::string("1;12.000\n"));
}

TEST(output_off_and_rst_never_wait_and_keep_their_order) {
  Bench b;
  b.supply.settled = false;
  b.cmd("*WAI");
  REQUIRE(b.s.busy());
  const std::string later = "OUTP ON\nOUTP OFF\n*RST\n";
  b.s.feed(later.data(), later.size());
  b.s.process(b.now);
  // Off and *RST ran at once; ON waits.
  REQUIRE(b.supply.calls.size() == 2u);
  CHECK(b.supply.calls[0].sp.on && !*b.supply.calls[0].sp.on);
  CHECK(b.supply.calls[1].sp.on && !*b.supply.calls[1].sp.on);
  b.s.process(b.now + 100);
  CHECK_EQ(b.supply.calls.size(), 2u);  // scanned once
  b.supply.settled = true;
  b.s.process(b.now + 200);
  // In order once the wait ends: ON, OFF, *RST (the output ends off, as the commands say).
  REQUIRE(b.supply.calls.size() == 5u);
  CHECK(*b.supply.calls[2].sp.on);
  CHECK(!*b.supply.calls[3].sp.on);
  CHECK(!*b.supply.calls[4].sp.on);
}

TEST(rst_does_not_end_a_charge_or_run) {
  Bench b;
  b.supply.rd.engine_owns = true;
  b.cmd("*RST");
  CHECK(b.supply.calls.empty());
  CHECK_EQ(b.error_code(), -221);
  b.cmd("OUTP OFF");  // the deliberate way
  CHECK_EQ(b.supply.calls.size(), 1u);
}

TEST(stop_with_a_parameter_stops_then_reports) {
  Bench b;
  b.cmd("SYST:STOP 1");
  REQUIRE(b.supply.calls.size() == 1u);
  CHECK(b.supply.calls[0].kind == FakeRemote::Kind::stop);
  CHECK_EQ(b.error_code(), -108);
  b.s.set_mode(RemoteMode::read);
  b.cmd("SYST:STOP ON");
  CHECK_EQ(b.supply.calls.size(), 2u);
}

TEST(date_alone_keeps_the_time_as_it_stands_now) {
  Bench b;
  b.supply.rd.clock_age_ms = 4600;  // the copy is 4.6 s old: 10:30:05 is 10:30:10 now
  b.cmd("SYST:DATE 2027,1,2");
  REQUIRE(b.supply.calls.size() == 1u);
  CHECK_EQ(b.supply.calls[0].clock.year, 2027);
  CHECK_EQ(b.supply.calls[0].clock.hour, 10);
  CHECK_EQ(b.supply.calls[0].clock.minute, 30);
  CHECK_EQ(b.supply.calls[0].clock.second, 10);
}

namespace {
ClockValue clock_of(int y, int mo, int d, int h, int mi, int sec) {
  ClockValue c;
  c.year = static_cast<uint16_t>(y);
  c.month = static_cast<uint16_t>(mo);
  c.day = static_cast<uint16_t>(d);
  c.hour = static_cast<uint16_t>(h);
  c.minute = static_cast<uint16_t>(mi);
  c.second = static_cast<uint16_t>(sec);
  return c;
}
bool same_clock(const ClockValue& a, const ClockValue& b) {
  return a.year == b.year && a.month == b.month && a.day == b.day && a.hour == b.hour && a.minute == b.minute &&
         a.second == b.second;
}
}  // namespace

TEST(date_then_time_on_one_line_sets_both) {
  // The service only queues a write and the readings still show the old clock: the TIME must
  // build on the DATE just written, not on the readings (which would set the old date back).
  Bench b;
  b.supply.rd.clock_age_ms = 0;
  CHECK_EQ(b.cmd("SYST:DATE 2027,1,2;:SYST:TIME 23,59,58"), std::string(""));
  CHECK_EQ(b.error_code(), 0);
  REQUIRE(b.supply.calls.size() == 2u);
  CHECK(same_clock(b.supply.calls[0].clock, clock_of(2027, 1, 2, 10, 30, 5)));
  CHECK(same_clock(b.supply.calls[1].clock, clock_of(2027, 1, 2, 23, 59, 58)));
  // The scheduler coalesces the two into the second: the date must still be in it.
  REQUIRE(b.supply.queued_clock.has_value());
  CHECK(same_clock(*b.supply.queued_clock, clock_of(2027, 1, 2, 23, 59, 58)));
}

TEST(time_then_date_later_keeps_the_written_time_advanced) {
  Bench b;
  b.supply.rd.clock_age_ms = 0;
  b.cmd("SYST:TIME 23,59,58");
  b.now += 3000;                       // 3 s later; the readings still show 10:30:05, 3 s old
  b.supply.rd.clock_age_ms = 3000;
  b.cmd("SYST:DATE 2027,1,2");
  REQUIRE(b.supply.calls.size() == 2u);
  // 23:59:58 + 3 s, with the date as given.
  CHECK(same_clock(b.supply.calls[1].clock, clock_of(2027, 1, 2, 0, 0, 1)));
  CHECK_EQ(b.error_code(), 0);
}

TEST(the_readings_count_again_once_they_show_the_write) {
  Bench b;
  b.supply.rd.st.clock = clock_of(2026, 12, 21, 23, 59, 58);
  b.supply.rd.clock_age_ms = 0;
  b.cmd("SYST:DATE 2027,1,2");  // at 1000: 2027-01-02 23:59:58
  // A read sent at 1500 (after the write) shows it, within 2 s: the supply went over midnight
  // 1 s earlier than the controller counts. From then on the readings count: their date.
  b.now = 2000;
  b.supply.rd.st.clock = clock_of(2027, 1, 3, 0, 0, 0);
  b.supply.rd.clock_age_ms = 500;
  b.cmd("SYST:TIME 1,2,3");
  REQUIRE(b.supply.calls.size() == 2u);
  CHECK(same_clock(b.supply.calls[1].clock, clock_of(2027, 1, 3, 1, 2, 3)));
}

TEST(a_read_sent_after_the_write_with_the_old_clock_does_not_count) {
  // The read went out after the client's pass began but before the write was on the wire.
  Bench b;
  b.supply.rd.clock_age_ms = 0;
  b.cmd("SYST:DATE 2027,1,2");
  b.now += 400;
  b.supply.rd.clock_age_ms = 100;  // read 300 ms after the write, still 2026-12-21
  b.cmd("SYST:TIME 1,2,3");
  REQUIRE(b.supply.calls.size() == 2u);
  CHECK(same_clock(b.supply.calls[1].clock, clock_of(2027, 1, 2, 1, 2, 3)));
}

TEST(the_written_clock_counts_at_most_10_s) {
  // The write failed later, or someone else set the clock: after 10 s the readings count again.
  Bench b;
  b.supply.rd.clock_age_ms = 0;
  b.cmd("SYST:DATE 2027,1,2");
  b.now += ClockMemo::kMaxAgeMs + 1;
  b.supply.rd.clock_age_ms = 0;
  b.cmd("SYST:TIME 1,2,3");
  REQUIRE(b.supply.calls.size() == 2u);
  CHECK(same_clock(b.supply.calls[1].clock, clock_of(2026, 12, 21, 1, 2, 3)));
}

TEST(a_refused_clock_write_is_not_kept) {
  Bench b;
  b.supply.rd.clock_age_ms = 0;
  b.supply.outcome = RemoteOutcome::busy;
  b.cmd("SYST:DATE 2027,1,2");
  CHECK_EQ(b.error_code(), -221);
  b.supply.outcome = RemoteOutcome::ok;
  b.cmd("SYST:TIME 1,2,3");
  REQUIRE(b.supply.calls.size() == 2u);
  CHECK(same_clock(b.supply.calls[1].clock, clock_of(2026, 12, 21, 1, 2, 3)));
}

TEST(a_written_clock_fills_in_while_the_clock_is_not_read) {
  Bench b;
  b.supply.rd.clock_age_ms = 0;
  b.cmd("SYST:DATE 2027,1,2");
  b.supply.rd.st.clock.reset();  // the clock group is stale now
  b.supply.rd.clock_age_ms = -1;
  b.now += 1000;
  b.cmd("SYST:TIME 1,2,3");
  CHECK_EQ(b.error_code(), 0);
  REQUIRE(b.supply.calls.size() == 2u);
  CHECK(same_clock(b.supply.calls[1].clock, clock_of(2027, 1, 2, 1, 2, 3)));
}

// --- urgent commands kept beyond the input (the firmware's RxSpill) -----------------------------

namespace {

// The raw socket as the firmware feeds it (instruments.cpp, service()): received bytes go through
// an RxSpill into the session, and while it waits the kept ones are scanned too.
struct RawConn : ByteSink {
  Bench b;
  RxSpill spill;
  size_t take(const uint8_t* data, size_t len) override {
    return b.s.feed_checked(reinterpret_cast<const char*>(data), len);
  }
  bool run() override {
    b.s.process(b.now);
    return true;
  }
  void urgent() {
    if (b.s.busy() && spill.size() > 0) {
      b.s.run_urgent_in(reinterpret_cast<char*>(spill.data()), spill.size(), b.now);
    }
  }
  // The service loop's step: run, feed what was kept, scan what is still kept.
  void step() {
    spill.drain(*this);
    b.s.process(b.now);
    spill.drain(*this);
    urgent();
  }
  // A segment arrives (and the loop goes round once more, as it does).
  bool receive(const std::string& received) {
    std::string text = received;
    scpi::refuse_control_bytes(&text[0], text.size());  // where it arrives, as the firmware does
    const bool ok = spill.receive(reinterpret_cast<const uint8_t*>(text.data()), text.size(), *this);
    urgent();
    step();
    return ok;
  }
  // The task wakes every 100 ms or so.
  void tick() {
    b.now += 100;
    step();
  }
  std::string take_output() {
    std::string out(b.s.output(), b.s.output_len());
    b.s.consume(b.s.output_len());
    return out;
  }
  // The client starts a wait that lasts until settle().
  void wait() {
    b.supply.settled = false;
    REQUIRE(receive("*OPC?\n"));
    REQUIRE(b.s.busy());
  }
  void settle() {
    b.supply.settled = true;
    tick();
    tick();
    REQUIRE(!b.s.busy());
    REQUIRE(spill.size() == 0u);
  }
  size_t offs() const {
    size_t n = 0;
    for (const auto& c : b.supply.calls) {
      if (c.kind == FakeRemote::Kind::set_output && c.sp.on && !*c.sp.on) ++n;
    }
    return n;
  }
  size_t stops() const {
    size_t n = 0;
    for (const auto& c : b.supply.calls) n += c.kind == FakeRemote::Kind::stop ? 1 : 0;
    return n;
  }
};

std::string queries(size_t n) {
  std::string q;
  for (size_t k = 0; k < n; ++k) q += "VOLT?  \n";  // 8 bytes each
  return q;
}

std::string answers(size_t n) {
  std::string a = "1\n";
  for (size_t k = 0; k < n; ++k) a += "12.000\n";
  return a;
}

}  // namespace

TEST(output_off_beyond_the_input_runs_at_once) {
  // 64 queries fill the 512-byte input while *OPC? waits; OUTP OFF behind them is kept outside it.
  RawConn c;
  c.wait();
  REQUIRE(c.receive(queries(64) + "OUTP OFF\n"));
  REQUIRE(c.b.s.input_len() == scpi::kInputMax);
  REQUIRE(c.spill.size() == 9u);
  CHECK_EQ(c.offs(), 1u);  // at once, not after the wait
  c.tick();
  c.tick();
  CHECK_EQ(c.offs(), 1u);  // scanned once
  c.settle();
  CHECK_EQ(c.take_output(), answers(64));
  CHECK_EQ(c.offs(), 2u);  // and once more in its place
  CHECK_EQ(c.b.error_code(), 0);
}

TEST(stop_beyond_the_input_runs_at_once_and_only_once) {
  RawConn c;
  c.wait();
  REQUIRE(c.receive(queries(64) + "SYST:STOP\n"));
  REQUIRE(c.spill.size() == 10u);
  CHECK_EQ(c.stops(), 1u);
  c.tick();
  CHECK_EQ(c.stops(), 1u);
  c.settle();
  CHECK_EQ(c.take_output(), answers(64));
  CHECK_EQ(c.stops(), 1u);  // marked as run: not again in its place
  CHECK_EQ(c.b.error_code(), 0);
  CHECK(c.b.supply.calls.size() == 1u);
}

TEST(stop_split_between_the_input_and_the_kept_bytes_runs_at_once) {
  // 505 bytes of lines, then SYST:STOP: the input ends with "SYST:ST", "OP\n" is kept.
  RawConn c;
  c.wait();
  REQUIRE(c.receive("VOLT?   \n" + queries(62) + "SYST:STOP\n"));
  REQUIRE(c.b.s.input_len() == scpi::kInputMax);
  REQUIRE(c.spill.size() == 3u);
  CHECK_EQ(c.stops(), 1u);
  c.tick();
  CHECK_EQ(c.stops(), 1u);
  c.settle();
  CHECK_EQ(c.take_output(), answers(63));
  CHECK_EQ(c.stops(), 1u);  // marked where its first character is
  CHECK_EQ(c.b.error_code(), 0);
}

TEST(stop_split_over_two_segments_runs_once_its_line_is_complete) {
  RawConn c;
  c.wait();
  REQUIRE(c.receive(queries(64) + "SYST:"));
  CHECK_EQ(c.stops(), 0u);
  c.tick();
  REQUIRE(c.receive("STOP\n"));
  CHECK_EQ(c.stops(), 1u);
  c.settle();
  CHECK_EQ(c.stops(), 1u);
}

TEST(a_kept_line_continues_the_inputs_last_line) {
  // The input ends with "SOUR:", the kept bytes start with "SYST:STOP": one line, SOUR:SYST:STOP,
  // which is no STOP (an undefined header when its turn comes).
  RawConn c;
  c.wait();
  REQUIRE(c.receive("VOLT?     \n" + queries(62) + "SOUR:SYST:STOP\n"));
  REQUIRE(c.spill.size() == 10u);
  CHECK_EQ(c.stops(), 0u);
  c.settle();
  CHECK_EQ(c.stops(), 0u);
  CHECK_EQ(c.take_output(), answers(63));
  CHECK_EQ(c.b.error_code(), -113);
}

TEST(output_off_and_rst_beyond_the_input_keep_their_order) {
  RawConn c;
  c.wait();
  REQUIRE(c.receive(queries(64) + "OUTP OFF\nOUTP ON\n*RST\nOUTP ON\n"));
  // Off and *RST at once; the ONs wait.
  REQUIRE(c.b.supply.calls.size() == 2u);
  CHECK(!*c.b.supply.calls[0].sp.on);
  CHECK(!*c.b.supply.calls[1].sp.on);
  c.tick();
  CHECK_EQ(c.b.supply.calls.size(), 2u);
  c.settle();
  // Then all in order: off, on, off, on. The output ends as the commands say.
  REQUIRE(c.b.supply.calls.size() == 6u);
  CHECK(!*c.b.supply.calls[2].sp.on);
  CHECK(*c.b.supply.calls[3].sp.on);
  CHECK(!*c.b.supply.calls[4].sp.on);
  CHECK(*c.b.supply.calls[5].sp.on);
  CHECK_EQ(c.take_output(), answers(64));
  CHECK_EQ(c.b.error_code(), 0);
}

TEST(nothing_ordinary_beyond_the_input_runs_early) {
  RawConn c;
  c.wait();
  std::string overlong = "SYST:STOP;";
  while (overlong.size() < 300) overlong += "*CLS;";
  REQUIRE(c.receive(queries(64) + "VOLT 7\nOUTP ON\nSYST:STOP:REL\nOUTP:STAT OFF?\n" + overlong + "\n"));
  c.tick();
  CHECK(c.b.supply.calls.empty());  // the overlong line is dropped in its turn: nothing of it early
  c.settle();
  REQUIRE(c.b.supply.calls.size() == 3u);
  CHECK_NEAR(*c.b.supply.calls[0].sp.v_set, 7.0, 1e-6);
  CHECK(*c.b.supply.calls[1].sp.on);
  CHECK(c.b.supply.calls[2].kind == FakeRemote::Kind::stop_release);
}

TEST(a_new_wait_scans_the_kept_bytes_again) {
  // OUTP OFF ran early for the first wait; the OUTP ON before the second wait switched the output
  // on again, so the kept OUTP OFF must not wait behind the second wait either.
  RawConn c;
  c.wait();
  REQUIRE(c.receive("OUTP ON;*OPC?\n" + queries(64) + "OUTP OFF\n"));
  REQUIRE(c.spill.size() == 23u);
  REQUIRE(c.b.supply.calls.size() == 1u);
  CHECK_EQ(c.offs(), 1u);
  // The first wait gives up after 10 s: ON runs, the second *OPC? waits, the input takes 14 bytes.
  c.b.now += scpi::kOpcTimeoutMs;
  c.tick();
  REQUIRE(c.b.s.busy());
  REQUIRE(c.spill.size() == 9u);
  REQUIRE(c.b.supply.calls.size() == 3u);
  CHECK(*c.b.supply.calls[1].sp.on);
  CHECK(!*c.b.supply.calls[2].sp.on);  // at once again
  c.tick();
  CHECK_EQ(c.b.supply.calls.size(), 3u);
  c.settle();
  REQUIRE(c.b.supply.calls.size() == 4u);
  CHECK(!*c.b.supply.calls[3].sp.on);  // in its place
  CHECK_EQ(c.take_output(), "1\n" + answers(64));
  CHECK_EQ(c.b.error_code(), -240);
  CHECK_EQ(c.b.error_code(), 0);
}

TEST(a_second_wait_on_the_same_line_scans_the_kept_bytes_again) {
  // The waiting line goes on after its first *OPC? with OUTP ON and a second *OPC?: the input and
  // the kept bytes stay as they are, and the kept OUTP OFF runs at once again for the second wait.
  RawConn c;
  c.b.supply.settled = false;
  REQUIRE(c.receive("*OPC?;OUTP ON;*OPC?\n" + queries(64) + "OUTP OFF\n"));
  REQUIRE(c.b.s.busy());
  REQUIRE(c.b.supply.calls.size() == 1u);
  CHECK_EQ(c.offs(), 1u);
  c.b.now += scpi::kOpcTimeoutMs;
  c.tick();
  REQUIRE(c.b.s.busy());
  REQUIRE(c.b.supply.calls.size() == 3u);
  CHECK(*c.b.supply.calls[1].sp.on);
  CHECK(!*c.b.supply.calls[2].sp.on);  // at once again
  c.settle();
  REQUIRE(c.b.supply.calls.size() == 4u);
  CHECK(!*c.b.supply.calls[3].sp.on);  // in its place
  CHECK_EQ(c.take_output(), "1;" + answers(64));
}

// --- the urgent scans follow the path rule, as the parser does ----------------------------------

namespace {

size_t stops_in(const FakeRemote& f) {
  size_t n = 0;
  for (const auto& c : f.calls) n += c.kind == FakeRemote::Kind::stop ? 1u : 0u;
  return n;
}

}  // namespace

TEST(a_relative_output_off_after_the_wait_runs_at_once) {
  // The path OUTP stays across *WAI (a common command): STAT OFF is OUTP:STAT OFF.
  for (const char* off : {"STAT OFF", "STAT 0", "stat off", "STATe 0", ":OUTP OFF", ":OUTPUT:STATE 0", "OUTP1:STAT OFF"}) {
    Bench b;
    b.supply.settled = false;
    b.cmd(std::string("OUTP:STAT ON;*WAI;") + off);
    REQUIRE(b.s.busy());
    REQUIRE(b.supply.calls.size() == 2u);
    CHECK(*b.supply.calls[0].sp.on);
    CHECK(!*b.supply.calls[1].sp.on);  // at once, not after the wait
    b.now += 100;
    b.s.process(b.now);
    CHECK_EQ(b.supply.calls.size(), 2u);  // scanned once
    b.supply.settled = true;
    b.s.process(b.now);
    REQUIRE(!b.s.busy());
    REQUIRE(b.supply.calls.size() == 3u);
    CHECK(!*b.supply.calls[2].sp.on);  // and again in its place: the output ends off
    CHECK_EQ(b.error_code(), 0);
  }
}

TEST(only_a_clear_output_off_runs_early) {
  // ON, 1, a bad parameter, two parameters, none: none of them is an off, none runs early; the
  // off at the end does.
  Bench b;
  b.supply.settled = false;
  b.cmd("OUTP:STAT ON;*WAI;STAT ON;STAT 1;STAT FOO;STAT OFF,1;STAT;STAT? OFF;STAT OFF");
  REQUIRE(b.s.busy());
  REQUIRE(b.supply.calls.size() == 2u);
  CHECK(*b.supply.calls[0].sp.on);
  CHECK(!*b.supply.calls[1].sp.on);
  b.supply.settled = true;
  b.s.process(b.now);
  REQUIRE(!b.s.busy());
  // In order: ON, ON (1), the four errors, OFF.
  REQUIRE(b.supply.calls.size() == 5u);
  CHECK(*b.supply.calls[2].sp.on);
  CHECK(*b.supply.calls[3].sp.on);
  CHECK(!*b.supply.calls[4].sp.on);
  CHECK_EQ(b.error_code(), -104);  // FOO
  CHECK_EQ(b.error_code(), -108);  // OFF,1
  CHECK_EQ(b.error_code(), -109);  // no parameter
  CHECK_EQ(b.error_code(), -108);  // a query with a parameter
  CHECK_EQ(b.error_code(), 0);
}

TEST(a_relative_stop_runs_at_once_in_the_waiting_line_and_in_later_lines) {
  Bench b;
  b.supply.settled = false;
  // The waiting line: the path SYST, from SYST:ERR? before the wait, makes STOP SYST:STOP.
  b.send("SYST:ERR?;*OPC?;STOP");
  CHECK_EQ(std::string(b.s.output(), b.s.output_len()), std::string("0,\"No error\""));  // so far
  REQUIRE(b.s.busy());
  REQUIRE(b.supply.calls.size() == 1u);
  CHECK(b.supply.calls[0].kind == FakeRemote::Kind::stop);
  // A later line: the path is followed from its start.
  const std::string later = "SYST:ERR?;STOP\n";
  b.s.feed(later.data(), later.size());
  b.now += 100;
  b.s.process(b.now);
  REQUIRE(b.supply.calls.size() == 2u);
  CHECK(b.supply.calls[1].kind == FakeRemote::Kind::stop);
  b.supply.settled = true;
  b.s.process(b.now);
  REQUIRE(!b.s.busy());
  CHECK_EQ(stops_in(b.supply), 2u);  // each once: marked as run
  CHECK_EQ(std::string(b.s.output(), b.s.output_len()), std::string("0,\"No error\";1\n0,\"No error\"\n"));
  b.s.consume(b.s.output_len());
  CHECK_EQ(b.error_code(), 0);
}

TEST(a_new_line_beyond_the_input_starts_at_the_root) {
  // In the kept bytes: "STAT OFF" on a line of its own is no output off (a new line starts at the
  // root; -113 in its turn), even after a line that ended in the OUTP path. Within a line the
  // path is followed: the STAT OFF after OUTP:STAT ON runs at once.
  RawConn c;
  c.wait();
  REQUIRE(c.receive(queries(64) + "OUTP:STAT ON\nSTAT OFF\nOUTP:STAT ON;STAT OFF\n"));
  REQUIRE(c.spill.size() == 44u);
  REQUIRE(c.b.supply.calls.size() == 1u);
  CHECK_EQ(c.offs(), 1u);
  c.tick();
  CHECK_EQ(c.b.supply.calls.size(), 1u);
  c.settle();
  CHECK_EQ(c.take_output(), answers(64));
  // In order: ON, (STAT OFF: undefined), ON, OFF.
  REQUIRE(c.b.supply.calls.size() == 4u);
  CHECK(*c.b.supply.calls[1].sp.on);
  CHECK(*c.b.supply.calls[2].sp.on);
  CHECK(!*c.b.supply.calls[3].sp.on);
  CHECK_EQ(c.b.error_code(), -113);
  CHECK_EQ(c.b.error_code(), 0);
}

TEST(a_relative_off_in_a_line_that_spans_the_input_and_the_kept_bytes_runs_at_once) {
  // The input ends with "OUTP:ST", the kept bytes hold "AT ON;STAT OFF\n": one line.
  RawConn c;
  c.wait();
  REQUIRE(c.receive("VOLT?   \n" + queries(62) + "OUTP:STAT ON;STAT OFF\n"));
  REQUIRE(c.b.s.input_len() == scpi::kInputMax);
  REQUIRE(c.spill.size() == 15u);
  REQUIRE(c.b.supply.calls.size() == 1u);
  CHECK_EQ(c.offs(), 1u);
  c.settle();
  CHECK_EQ(c.take_output(), answers(63));
  REQUIRE(c.b.supply.calls.size() == 3u);
  CHECK(*c.b.supply.calls[1].sp.on);
  CHECK(!*c.b.supply.calls[2].sp.on);
  CHECK_EQ(c.b.error_code(), 0);
}

// --- a STOP that ran early keeps its place in the path; the mark cannot be forged --------------

TEST(a_stop_that_ran_early_leaves_the_path_for_the_commands_after_it) {
  // SYST:STOP runs at once and is marked; in its turn it is not run again but sets the path SYST,
  // so ERR? is SYST:ERR? and STOP:STAT? is SYST:STOP:STAT?, as without the wait.
  struct Case {
    const char* line;
    const char* out;
  };
  for (const Case& t : {Case{"*OPC?;SYST:STOP;ERR?", "1;0,\"No error\"\n"},
                        Case{"*OPC?;SYST:STOP;STOP:STAT?", "1;0\n"},
                        Case{"*OPC?;:SYSTEM:STOP 1;ERR?", "1;-108,\"Parameter not allowed; SYSTem:STOP takes no parameter (STOP was given).\"\n"},
                        Case{"SYST:ERR?;*OPC?;STOP;STOP:STAT?", "0,\"No error\";1;0\n"}}) {
    Bench b;
    b.supply.settled = false;
    b.send(t.line);
    REQUIRE(b.s.busy());
    CHECK_EQ(stops_in(b.supply), 1u);
    b.supply.settled = true;
    b.s.process(b.now);
    REQUIRE(!b.s.busy());
    CHECK_EQ(stops_in(b.supply), 1u);  // once
    CHECK_EQ(std::string(b.s.output(), b.s.output_len()), std::string(t.out));
    b.s.consume(b.s.output_len());
    CHECK_EQ(b.error_code(), 0);
  }
}

TEST(a_stop_that_ran_early_beyond_the_input_leaves_the_path_too) {
  {
    RawConn c;
    c.wait();
    REQUIRE(c.receive(queries(64) + "SYST:STOP;ERR?\n"));
    CHECK_EQ(c.stops(), 1u);
    c.settle();
    CHECK_EQ(c.stops(), 1u);
    CHECK_EQ(c.take_output(), answers(64) + "0,\"No error\"\n");
    CHECK_EQ(c.b.error_code(), 0);
  }
  {
    // Split: the input ends with "SYST:ST" (the mark goes there), the kept bytes hold the rest.
    RawConn c;
    c.wait();
    REQUIRE(c.receive("VOLT?   \n" + queries(62) + "SYST:STOP;STOP:STAT?\n"));
    REQUIRE(c.spill.size() == 14u);
    CHECK_EQ(c.stops(), 1u);
    c.settle();
    CHECK_EQ(c.stops(), 1u);
    CHECK_EQ(c.take_output(), answers(63) + "0\n");
    CHECK_EQ(c.b.error_code(), 0);
  }
}

TEST(control_bytes_from_a_client_are_refused_and_never_count_as_the_mark) {
  // A client's 0x01 is no mark of a STOP that ran: the command holding it fails with -102 and
  // sets no path (ERR? after it is undefined). So does every byte below 0x20 but \t, \r and \n.
  Bench b;
  CHECK_EQ(b.cmd("\x01YST:ERR?;ERR?"), std::string());
  CHECK_EQ(b.error_code(), -102);
  CHECK_EQ(b.error_code(), -113);
  CHECK_EQ(b.error_code(), 0);
  CHECK_EQ(b.cmd(std::string("VOLT 1\x02;*CLS\x1f;OUTP\0 OFF", 22)), std::string());
  CHECK_EQ(b.error_code(), -102);
  CHECK_EQ(b.error_code(), -102);
  CHECK_EQ(b.error_code(), -102);
  CHECK(b.supply.calls.empty());
  // A real STOP after a forged mark still runs, once.
  b.cmd("\x01;:SYST:STOP");
  CHECK_EQ(stops_in(b.supply), 1u);
  CHECK_EQ(b.error_code(), -102);
  CHECK_EQ(b.error_code(), 0);
  // \t and \r are white space as before.
  CHECK_EQ(b.cmd("\tVOLT?\r"), std::string("12.000\n"));
}

TEST(a_forged_mark_beyond_the_input_is_refused_too) {
  // Kept bytes (the raw socket's RxSpill): "\x01YST:ERR?;STOP" is no STOP that ran plus SYST:STOP;
  // nothing runs early, and in its turn: -102, then -113 for STOP from the root.
  RawConn c;
  c.wait();
  REQUIRE(c.receive(queries(64) + "\x01YST:ERR?;STOP\n"));
  c.tick();
  CHECK(c.b.supply.calls.empty());
  c.settle();
  CHECK(c.b.supply.calls.empty());
  CHECK_EQ(c.take_output(), answers(64));
  CHECK_EQ(c.b.error_code(), -102);
  CHECK_EQ(c.b.error_code(), -113);
  CHECK_EQ(c.b.error_code(), 0);
}

// Pipelined queries on the raw socket (Codex review): 40 lines of *IDN? in one segment are all
// answered as the client reads, whatever the packetization; none is dropped with -410.
TEST(pipelined_queries_wait_for_room_and_are_all_answered) {
  Bench b;
  const std::string idn = "RIDEN,RD6024,12345,1.36/0.1.0\n";
  std::string m;
  for (int k = 0; k < 40; ++k) m += "*IDN?\n";
  REQUIRE(m.size() <= scpi::kInputMax);
  CHECK_EQ(b.s.feed(m.data(), m.size()), m.size());
  b.s.process(b.now);
  CHECK(b.s.output_held());
  CHECK(!b.s.busy());  // waits for the client, not for time
  CHECK(b.s.output_len() <= scpi::kOutputMax);
  std::string got;
  for (int round = 0; round < 100 && (b.s.output_len() > 0 || b.s.input_len() > 0); ++round) {
    // The client reads a little at a time.
    const size_t n = b.s.output_len() < 100 ? b.s.output_len() : 100;
    got.append(b.s.output(), n);
    b.s.consume(n);
    b.s.process(b.now);
  }
  CHECK(!b.s.output_held());
  std::string want;
  for (int k = 0; k < 40; ++k) want += idn;
  CHECK_EQ(got, want);
  CHECK_EQ(b.error_code(), 0);
}

TEST(a_line_without_a_query_does_not_wait_for_unread_answers) {
  Bench b;
  std::string m;
  for (int k = 0; k < 40; ++k) m += "*IDN?\n";
  b.s.feed(m.data(), m.size());
  b.s.process(b.now);
  REQUIRE(b.s.output_held());
  // Read everything, then fill the output again and send a write: it runs behind the answers.
  b.s.consume(b.s.output_len());
  b.s.process(b.now);
  while (b.s.input_len() > 0) {
    b.s.consume(b.s.output_len());
    b.s.process(b.now);
  }
  const size_t before = b.s.output_len();
  REQUIRE(before > 0);
  const size_t calls = b.supply.calls.size();
  const std::string w = "VOLT 5\n";
  b.s.feed(w.data(), w.size());
  b.s.process(b.now);
  CHECK(!b.s.output_held());
  CHECK_EQ(b.supply.calls.size(), calls + 1);
  CHECK_EQ(b.s.output_len(), before);
}

TEST(output_off_and_stop_never_wait_behind_unread_answers) {
  Bench b;
  std::string m;
  for (int k = 0; k < 40; ++k) m += "*IDN?\n";
  m += "OUTP OFF\nVOLT?;:SYST:STOP\n";
  REQUIRE(m.size() <= scpi::kInputMax);
  b.s.feed(m.data(), m.size());
  b.s.process(b.now);
  REQUIRE(b.s.output_held());
  // Both ran at once, though their lines wait behind answers the client has not read.
  REQUIRE(b.supply.calls.size() == 2u);
  CHECK(b.supply.calls[0].kind == FakeRemote::Kind::set_output && !*b.supply.calls[0].sp.on);
  CHECK(b.supply.calls[1].kind == FakeRemote::Kind::stop);
  b.s.process(b.now + 100);
  CHECK_EQ(b.supply.calls.size(), 2u);  // scanned once
  // The client reads: every line runs in order; output off once more in its place, STOP not.
  for (int round = 0; round < 100 && b.s.input_len() > 0; ++round) {
    b.s.consume(b.s.output_len());
    b.s.process(b.now);
  }
  REQUIRE(b.supply.calls.size() == 3u);
  CHECK(b.supply.calls[2].kind == FakeRemote::Kind::set_output && !*b.supply.calls[2].sp.on);
  b.s.consume(b.s.output_len());
  CHECK_EQ(b.error_code(), 0);
}

TEST(urgent_commands_in_kept_bytes_run_while_the_output_holds) {
  Bench b;
  std::string m;
  for (int k = 0; k < 100; ++k) m += "*IDN?\n";  // more than the input: the rest is kept
  const size_t taken = b.s.feed(m.data(), m.size());
  REQUIRE(taken < m.size());
  b.s.process(b.now);
  REQUIRE(b.s.output_held());
  std::string extra = m.substr(taken) + "OUTP OFF\n";
  scpi::refuse_control_bytes(&extra[0], extra.size());
  b.s.run_urgent_in(&extra[0], extra.size(), b.now);
  REQUIRE(b.supply.calls.size() == 1u);
  CHECK(b.supply.calls[0].kind == FakeRemote::Kind::set_output && !*b.supply.calls[0].sp.on);
}

// Codex review: 40 queries on ONE line (240 bytes, within the 256-byte limit) are all answered.
// The answers go out as they are made; the line waits for room as the client reads.
TEST(forty_queries_on_one_line_are_all_answered) {
  Bench b;
  std::string line;
  for (int k = 0; k < 40; ++k) line += k == 0 ? "*IDN?" : ";*IDN?";
  REQUIRE(line.size() <= scpi::kMaxLine);
  b.send(line);
  CHECK(b.s.output_held());
  std::string got;
  for (int round = 0; round < 100 && (b.s.output_len() > 0 || b.s.output_held()); ++round) {
    const size_t n = b.s.output_len() < 100 ? b.s.output_len() : 100;
    got.append(b.s.output(), n);
    b.s.consume(n);
    b.s.process(b.now);
  }
  std::string want;
  for (int k = 0; k < 40; ++k) want += (k == 0 ? "" : ";") + std::string("RIDEN,RD6024,12345,1.36/0.1.0");
  want += "\n";
  CHECK_EQ(got, want);
  CHECK_EQ(b.error_code(), 0);
}

TEST(output_off_in_a_line_held_for_room_runs_at_once_and_once_more_in_its_place) {
  Bench b;
  std::string line;
  for (int k = 0; k < 38; ++k) line += "*IDN?;";
  line += "OUTP OFF";
  b.send(line);
  REQUIRE(b.s.output_held());
  REQUIRE(b.supply.calls.size() == 1u);  // the rest of the held line was scanned
  CHECK(b.supply.calls[0].kind == FakeRemote::Kind::set_output && !*b.supply.calls[0].sp.on);
  for (int round = 0; round < 100 && b.s.output_held(); ++round) {
    b.s.consume(b.s.output_len());
    b.s.process(b.now);
  }
  REQUIRE(b.supply.calls.size() == 2u);
  CHECK(!*b.supply.calls[1].sp.on);
}
