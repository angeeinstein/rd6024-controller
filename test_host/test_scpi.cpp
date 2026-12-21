// SCPI (docs/spec/instruments.md "SCPI"): parser, command table, error queue, status registers,
// modes, and that every write is one of the typed requests (never a register write).
#include <string>

#include "fake_remote.h"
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
  CHECK_EQ(b.cmd("OUTP:MODE?"), std::string(""));
  CHECK(b.s.failed_query());
  CHECK_EQ(b.error_code(), -240);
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
