// The JSON writer, the MQTT payloads (exact text) and the publish policy.
#include <cmath>
#include <cstring>
#include <string>

#include "json_reader.h"
#include "json_writer.h"
#include "mqtt_payloads.h"
#include "testing.h"

using namespace rdc;
using namespace rdc::mqtt;

namespace {

bool parses(const char* text) {
  JsonToken tok[128];
  JsonDoc d;
  return d.parse(text, std::strlen(text), tok, 128);
}

State full_state() {
  State s;
  s.on = true;
  s.mode = OutputMode::cv;
  s.v_set = 12.0f;
  s.i_set = 2.0f;
  s.v = 11.998f;
  s.i = 1.2034f;
  s.p = 14.44f;
  s.v_in = 36.12f;
  s.temp_int = 31.5f;
  s.ah = 0.12f;
  s.wh = 1.4f;
  s.protection = Protection::none;
  s.link = LinkState::ok;
  s.owner = Source::manual;
  s.limits = Limits{60.0f, 24.0f, 1440.0f};
  return s;
}

}  // namespace

// ---- JsonWriter ------------------------------------------------------------------------------

TEST(json_writer_numbers) {
  char buf[256];
  JsonWriter w(buf, sizeof buf);
  w.begin_array();
  w.num(nullptr, 12.0, 3).num(nullptr, 12.5, 3).num(nullptr, 0.125, 3).num(nullptr, 0.1236, 3);
  w.num(nullptr, -0.0001, 3).num(nullptr, -2.5, 1).num(nullptr, 1.005, 2).num(nullptr, 7.0, 0);
  w.num(nullptr, std::nullopt, 3).num(nullptr, std::nan(""), 3);
  w.integer(nullptr, -9223372036854775807LL - 1).uinteger(nullptr, 18446744073709551615ULL);
  w.end();
  REQUIRE(w.ok());
  // 1.005 is 1.00499999... as a double: rounds to 1.
  CHECK_EQ(buf, "[12,12.5,0.125,0.124,0,-2.5,1,7,null,null,-9223372036854775808,18446744073709551615]");
}

TEST(json_writer_escapes_and_repairs_text) {
  char buf[256];
  JsonWriter w(buf, sizeof buf);
  w.begin_object();
  w.str("a", "q\"b\\s/\n\t\x01");
  w.str("u", "\xC2\xB0" "C \xE2\x80\xA6 \xF0\x9F\x94\x8B");  // °C … 🔋: kept
  w.str("bad", "x\xFFy\xC3");          // not UTF-8: U+FFFD
  w.str("sur", "\xED\xA0\x80");         // a surrogate in UTF-8: not valid
  w.str("null", nullptr);
  w.boolean("t", true).boolean("n", std::nullopt);
  w.end();
  REQUIRE(w.ok());
  CHECK_EQ(buf,
           "{\"a\":\"q\\\"b\\\\s/\\n\\t\\u0001\",\"u\":\"\xC2\xB0" "C \xE2\x80\xA6 \xF0\x9F\x94\x8B\","
           "\"bad\":\"x\\ufffdy\\ufffd\",\"sur\":\"\\ufffd\\ufffd\\ufffd\",\"null\":null,\"t\":true,\"n\":null}");
  CHECK(parses(buf));
}

TEST(json_writer_overflow_and_misuse_fail) {
  char buf[8];
  JsonWriter w(buf, sizeof buf);
  w.begin_object().str("key", "long value").end();
  CHECK(!w.ok());
  CHECK(std::strlen(buf) < sizeof buf);

  char b2[64];
  JsonWriter k(b2, sizeof b2);
  k.begin_array().str("key", "x");  // a key in a list
  CHECK(k.failed());
  JsonWriter v(b2, sizeof b2);
  v.begin_object().str(nullptr, "x");  // no key in an object
  CHECK(v.failed());
  JsonWriter e(b2, sizeof b2);
  e.end();
  CHECK(e.failed());
  JsonWriter open(b2, sizeof b2);
  open.begin_object();
  CHECK(!open.ok());  // not closed
  JsonWriter two(b2, sizeof b2);
  two.null(nullptr).null(nullptr);  // two values at the top
  CHECK(two.failed());
  JsonWriter deep(b2, sizeof b2);
  for (int d = 0; d < JsonWriter::kMaxDepth + 1; ++d) deep.begin_array();
  CHECK(deep.failed());
}

// ---- State -----------------------------------------------------------------------------------

TEST(state_payload_exact) {
  char buf[kStateMax];
  const size_t n = build_state(full_state(), buf, sizeof buf);
  CHECK_EQ(n, std::strlen(buf));
  CHECK_EQ(buf,
           "{\"on\":true,\"mode\":\"CV\",\"v_set\":12,\"i_set\":2,\"v\":11.998,\"i\":1.2034,"
           "\"p\":14.44,\"v_in\":36.12,\"temp_int\":31.5,\"temp_ext\":null,\"ah\":0.12,\"wh\":1.4,"
           "\"protection\":\"none\",\"link\":\"ok\",\"owner\":\"manual\",\"stop_latched\":false,"
           "\"local\":false,\"limits\":{\"v_max\":60,\"i_max\":24,\"p_max\":1440}}");
  CHECK(parses(buf));
}

TEST(state_payload_nothing_known_is_null_not_0) {
  char buf[kStateMax];
  State s;  // nothing read yet
  CHECK(build_state(s, buf, sizeof buf) > 0);
  CHECK_EQ(buf,
           "{\"on\":null,\"mode\":null,\"v_set\":null,\"i_set\":null,\"v\":null,\"i\":null,"
           "\"p\":null,\"v_in\":null,\"temp_int\":null,\"temp_ext\":null,\"ah\":null,\"wh\":null,"
           "\"protection\":null,\"link\":\"none\",\"owner\":\"manual\",\"stop_latched\":false,"
           "\"local\":false,\"limits\":{\"v_max\":null,\"i_max\":null,\"p_max\":null}}");
}

TEST(state_mode_follows_the_output) {
  char buf[kStateMax];
  State s = full_state();
  s.on = false;  // off: "OFF" whatever the CV/CC bit says
  build_state(s, buf, sizeof buf);
  CHECK(std::strstr(buf, "\"mode\":\"OFF\"") != nullptr);
  s.on = true;
  s.mode = OutputMode::cc;
  build_state(s, buf, sizeof buf);
  CHECK(std::strstr(buf, "\"mode\":\"CC\"") != nullptr);
  s.mode.reset();
  build_state(s, buf, sizeof buf);
  CHECK(std::strstr(buf, "\"mode\":null") != nullptr);
  s.on.reset();
  s.mode = OutputMode::cv;
  build_state(s, buf, sizeof buf);
  CHECK(std::strstr(buf, "\"mode\":null") != nullptr);
  s.protection = Protection::ocp;
  s.stop_latched = true;
  s.owner = Source::charger;
  s.link = LinkState::stale;
  build_state(s, buf, sizeof buf);
  CHECK(std::strstr(buf, "\"protection\":\"OCP\",\"link\":\"stale\",\"owner\":\"charger\",\"stop_latched\":true") != nullptr);
  // NaN from a bad decode is still null, never a number.
  s.v = std::nanf("");
  build_state(s, buf, sizeof buf);
  CHECK(std::strstr(buf, "\"v\":null") != nullptr);
}

TEST(state_from_supply_state) {
  SupplyState st;
  st.output = true;
  st.mode = OutputMode::cc;
  st.v_set = 5.0f;
  st.i_out = 0.5f;
  st.temp_ext_c = 22.0f;
  const Limits lim{30.0f, 3.0f, 90.0f};
  const State s = state_from(st, LinkState::ok, Source::remote, true, false, &lim);
  CHECK(s.on && *s.on);
  CHECK(s.mode && *s.mode == OutputMode::cc);
  CHECK(s.v_set && *s.v_set == 5.0f);
  CHECK(s.i && *s.i == 0.5f);
  CHECK(!s.v);
  CHECK(s.temp_ext && *s.temp_ext == 22.0f);
  CHECK(s.limits && s.limits->p_max == 90.0f);
  CHECK(s.stop_latched);
  CHECK_EQ(s.owner, Source::remote);
  CHECK(!state_from(st, LinkState::ok, Source::manual, false, false, nullptr).limits);
}

TEST(state_payload_too_small_buffer_gives_0) {
  char buf[64];
  CHECK_EQ(build_state(full_state(), buf, sizeof buf), 0u);
  CHECK_EQ(buf, "");
}

// ---- Charge, run, recording, event -------------------------------------------------------------

TEST(charge_payload_exact) {
  Charge c;
  c.present = true;
  c.active = true;
  c.outcome = "running";
  c.phase = "cc";
  c.phase_name = "constant current";
  c.battery = "Drone pack 1";
  c.profile = "Li-ion NMC 4.20 V";
  c.text = "Charging at 2.50 A (constant current) up to 16.80 V.";
  c.soc = 0.4831f;
  c.v = 15.9f;
  c.i = 2.5f;
  c.ah = 0.86f;
  c.wh = 13.4f;
  c.elapsed_ms = 1234400;
  c.remaining_ms = 3100600;
  char buf[kChargeMax];
  CHECK(build_charge(c, buf, sizeof buf) > 0);
  CHECK_EQ(buf,
           "{\"active\":true,\"outcome\":\"running\",\"phase\":\"cc\",\"phase_name\":\"constant current\","
           "\"battery\":\"Drone pack 1\",\"profile\":\"Li-ion NMC 4.20 V\",\"reason\":null,"
           "\"text\":\"Charging at 2.50 A (constant current) up to 16.80 V.\",\"soc_pct\":48.3,"
           "\"v\":15.9,\"i\":2.5,\"temp\":null,\"ah\":0.86,\"wh\":13.4,\"elapsed_s\":1234,"
           "\"remaining_s\":3101}");
  CHECK(parses(buf));
}

TEST(charge_payload_without_a_session) {
  Charge c;
  c.active = true;  // ignored while not present
  char buf[kChargeMax];
  CHECK(build_charge(c, buf, sizeof buf) > 0);
  CHECK_EQ(buf,
           "{\"active\":false,\"outcome\":null,\"phase\":null,\"phase_name\":null,\"battery\":null,"
           "\"profile\":null,\"reason\":null,\"text\":null,\"soc_pct\":null,\"v\":null,\"i\":null,"
           "\"temp\":null,\"ah\":null,\"wh\":null,\"elapsed_s\":null,\"remaining_s\":null}");
}

TEST(charge_payload_longest_texts_fit) {
  // Every byte a control character: each one is escaped to 6 bytes (\u0001).
  const std::string name(48, '\x01');
  const std::string text(159, '\x01');
  Charge c;
  c.present = true;
  c.outcome = "aborted";
  c.phase = "top_off";
  c.phase_name = "top-off charge";
  c.battery = name.c_str();
  c.profile = name.c_str();
  c.reason = "over_temperature";
  c.text = text.c_str();
  c.soc = 1.0f;
  c.v = 59.999f;
  c.i = 23.9999f;
  c.temp = -10.5f;
  c.ah = 99999.999f;
  c.wh = 999999.999f;
  c.elapsed_ms = 1000LL * 3600 * 24 * 365;
  c.remaining_ms = 1000LL * 3600 * 24 * 365;
  char buf[kChargeMax];
  CHECK(build_charge(c, buf, sizeof buf) > 0);
  CHECK(parses(buf));
}

TEST(run_payload_exact) {
  Run r;
  r.present = true;
  r.active = true;
  r.id = 2718281828u;
  r.kind = "program";
  r.name = "Burn-in cycle";
  r.outcome = "running";
  r.text = "Step 4 of 12 (hold 50 s), pass 3 of 10.";
  r.step = 4;
  r.steps = 12;
  r.step_kind = "hold";
  r.v_set = 12.0f;
  r.i_set = 2.0f;
  r.v = 11.98f;
  r.i = 1.2f;
  r.p = 14.4f;
  r.ah = 0.12f;
  r.wh = 1.4f;
  r.elapsed_ms = 123000;
  char buf[kRunMax];
  CHECK(build_run(r, buf, sizeof buf) > 0);
  CHECK_EQ(buf,
           "{\"active\":true,\"id\":2718281828,\"kind\":\"program\",\"name\":\"Burn-in cycle\","
           "\"outcome\":\"running\",\"end\":null,\"text\":\"Step 4 of 12 (hold 50 s), pass 3 of 10.\","
           "\"step\":4,\"steps\":12,\"step_kind\":\"hold\",\"target_w\":null,\"v_set\":12,\"i_set\":2,"
           "\"v\":11.98,\"i\":1.2,\"p\":14.4,\"ah\":0.12,\"wh\":1.4,\"elapsed_s\":123}");
  CHECK(parses(buf));
  Run none;
  CHECK(build_run(none, buf, sizeof buf) > 0);
  CHECK_EQ(buf,
           "{\"active\":false,\"id\":null,\"kind\":null,\"name\":null,\"outcome\":null,\"end\":null,"
           "\"text\":null,\"step\":null,\"steps\":null,\"step_kind\":null,\"target_w\":null,"
           "\"v_set\":null,\"i_set\":null,\"v\":null,\"i\":null,\"p\":null,\"ah\":null,\"wh\":null,"
           "\"elapsed_s\":null}");
}

TEST(run_payload_constant_power_ended) {
  Run r;
  r.present = true;
  r.active = false;
  r.id = 7;
  r.kind = "power";
  r.name = "25 W";
  r.outcome = "aborted";
  r.end = "stop";
  r.text = "Stopped.";
  r.target_w = 25.0f;
  r.ah = 0.5f;
  r.wh = 6.25f;
  r.elapsed_ms = 60000;
  char buf[kRunMax];
  CHECK(build_run(r, buf, sizeof buf) > 0);
  CHECK_EQ(buf,
           "{\"active\":false,\"id\":7,\"kind\":\"power\",\"name\":\"25 W\",\"outcome\":\"aborted\","
           "\"end\":\"stop\",\"text\":\"Stopped.\",\"step\":null,\"steps\":null,\"step_kind\":null,"
           "\"target_w\":25,\"v_set\":null,\"i_set\":null,\"v\":null,\"i\":null,\"p\":null,"
           "\"ah\":0.5,\"wh\":6.25,\"elapsed_s\":60}");
}

TEST(run_and_recording_longest_texts_fit) {
  const std::string name(48, '\x01');
  const std::string text(159, '\x01');
  Run r;
  r.present = true;
  r.active = true;
  r.id = 4294967295u;
  r.kind = "program";
  r.name = name.c_str();
  r.outcome = "finishing";
  r.end = "abort_condition";
  r.text = text.c_str();
  r.step = 1000;
  r.steps = 1000;
  r.step_kind = "wait_until";
  r.target_w = 1440.0f;
  r.v_set = r.v = 60.0f;
  r.i_set = r.i = 24.0f;
  r.p = 1440.0f;
  r.ah = r.wh = 999999.0f;
  r.elapsed_ms = 1000LL * 3600 * 24 * 365;
  char buf[kRunMax];
  CHECK(build_run(r, buf, sizeof buf) > 0);
  CHECK(parses(buf));
  Recording g;
  g.active = true;
  g.id = "r4294967295";
  g.name = name.c_str();
  g.source = "charge";
  g.elapsed_s = 4294967.3;
  g.bytes = 18446744073709551615ULL;
  g.left_s = 9223372036854775807LL;
  g.step_s = 3600.0f;
  char rb[kRecordingMax];
  CHECK(build_recording(g, rb, sizeof rb) > 0);
  CHECK(parses(rb));
}

TEST(recording_payload_exact) {
  char buf[kRecordingMax];
  Recording r;
  CHECK_EQ(build_recording(r, buf, sizeof buf), 4u);
  CHECK_EQ(buf, "null");
  r.active = true;
  r.id = "r12";
  r.name = "Bench test";
  r.source = "manual";
  r.elapsed_s = 61.54;
  r.bytes = 4096;
  r.left_s = 23400;
  r.step_s = 0.2f;
  CHECK(build_recording(r, buf, sizeof buf) > 0);
  CHECK_EQ(buf,
           "{\"id\":\"r12\",\"name\":\"Bench test\",\"source\":\"manual\",\"elapsed_s\":61.5,"
           "\"bytes\":4096,\"left_s\":23400,\"step_s\":0.2}");
  r.left_s.reset();
  build_recording(r, buf, sizeof buf);
  CHECK(std::strstr(buf, "\"left_s\":null") != nullptr);
}

TEST(event_payload_exact) {
  EventLog log(4);
  log.add(1000, EventLevel::warning, "setpoint_refused", "12.5 V is above the limit of 12 V.");
  Event e;
  REQUIRE(log.newest(&e, 1) == 1);
  char buf[kEventMax];
  CHECK(build_event(e, nullptr, buf, sizeof buf) > 0);
  CHECK_EQ(buf,
           "{\"id\":1,\"t_ms\":1000,\"utc\":null,\"level\":\"warning\",\"name\":\"setpoint_refused\","
           "\"text\":\"12.5 V is above the limit of 12 V.\"}");
  CHECK(build_event(e, "2026-12-18T10:00:00Z", buf, sizeof buf) > 0);
  CHECK(std::strstr(buf, "\"utc\":\"2026-12-18T10:00:00Z\"") != nullptr);
  // The longest event (31-byte name, 159-byte text of control characters, each escaped) fits.
  Event big;
  big.id = 4294967295u;
  big.t_ms = 9223372036854775807LL;
  big.level = EventLevel::alarm;
  std::memset(big.name.data(), 'n', 31);
  std::memset(big.text.data(), '\x01', 159);
  CHECK(build_event(big, "2026-12-18T10:00:00.000Z", buf, sizeof buf) > 0);
  CHECK(parses(buf));
}

// ---- Publish policy --------------------------------------------------------------------------

TEST(state_publishes_every_2_s_while_changing_else_every_30_s) {
  PublishTimer t(kStateRule);
  CHECK(t.due(0, 1, 9));  // never published
  t.published(0, 1, 9);
  CHECK(!t.due(100, 1, 9));
  CHECK(!t.due(1999, 2, 9));  // changed, but too soon
  CHECK_EQ(t.next_check_ms(1000, 2, 9), 2000);
  CHECK(t.due(2000, 2, 9));
  t.published(2000, 2, 9);
  CHECK(!t.due(31999, 2, 9));  // unchanged: the heartbeat
  CHECK_EQ(t.next_check_ms(5000, 2, 9), 32000);
  CHECK(t.due(32000, 2, 9));
  t.published(32000, 2, 9);
  CHECK(t.due(32001, 2, 10));  // a major change: at once
  CHECK(t.due(31000, 2, 9));   // the clock went back
  t.reset();                    // reconnected
  CHECK(t.due(32001, 2, 9));
}

TEST(summaries_publish_on_change_at_most_every_5_s) {
  PublishTimer t(kSummaryRule);
  t.published(0, 1, 1);
  CHECK(!t.due(4999, 2, 1));
  CHECK(t.due(5000, 2, 1));
  CHECK(!t.due(1000000, 1, 1));  // unchanged: never again (retained)
  CHECK_EQ(t.next_check_ms(1000, 1, 1), INT64_MAX);
  CHECK(t.due(1, 1, 2));  // a major change (phase, outcome): at once
}

TEST(major_digests_see_the_right_fields) {
  State a = full_state();
  State b = a;
  b.v = 11.5f;  // a measurement: not major
  b.temp_int = 40.0f;
  CHECK_EQ(state_major(a), state_major(b));
  b.on = false;
  CHECK(state_major(a) != state_major(b));
  b = a;
  b.stop_latched = true;
  CHECK(state_major(a) != state_major(b));
  b = a;
  b.limits.reset();
  CHECK(state_major(a) != state_major(b));

  Charge c1;
  c1.present = true;
  c1.phase = "cc";
  c1.outcome = "running";
  Charge c2 = c1;
  c2.v = 12.0f;
  CHECK_EQ(charge_major(c1), charge_major(c2));
  c2.phase = "cv";
  CHECK(charge_major(c1) != charge_major(c2));
  Charge c3 = c1;
  c3.outcome = "done";
  CHECK(charge_major(c1) != charge_major(c3));

  Run r1;
  r1.present = true;
  r1.step = 1;
  Run r2 = r1;
  r2.elapsed_ms = 5;
  CHECK_EQ(run_major(r1), run_major(r2));
  r2.step = 2;
  CHECK(run_major(r1) != run_major(r2));

  Recording g1, g2;
  CHECK_EQ(recording_major(g1), recording_major(g2));
  g2.active = true;
  g2.id = "r1";
  CHECK(recording_major(g1) != recording_major(g2));
  Recording g3 = g2;
  g3.bytes = 100;
  CHECK_EQ(recording_major(g2), recording_major(g3));

  const char p1[] = "{\"v\":1}";
  const char p2[] = "{\"v\":2}";
  CHECK(payload_digest(p1, std::strlen(p1)) != payload_digest(p2, std::strlen(p2)));
}
