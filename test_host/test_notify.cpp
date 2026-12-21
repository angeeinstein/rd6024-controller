// Notifications: the filter, the messages, the rate limit and its fold, the delivery queue, the
// ntfy and webhook requests.
#include <cstring>
#include <string>

#include "json_reader.h"
#include "notify.h"
#include "sha256.h"
#include "testing.h"

using namespace rdc;
using namespace rdc::notify;

namespace {

Event ev(uint32_t id, EventLevel level, const char* name, const char* text, int64_t t_ms = 1000) {
  Event e;
  e.id = id;
  e.t_ms = t_ms;
  e.level = level;
  copy_text(e.name.data(), e.name.size(), name);
  copy_text(e.text.data(), e.text.size(), text);
  return e;
}

Message msg(EventLevel level = EventLevel::warning, const char* name = "stop", uint32_t id = 1) {
  return event_message(ev(id, level, name, "STOP pressed."), nullptr);
}

const uint8_t kBoth = bit(Channel::ntfy) | bit(Channel::webhook);

}  // namespace

// ---- Filter ----------------------------------------------------------------------------------

TEST(default_list) {
  Filter f;
  for (const char* n : {"charge_done", "charge_aborted", "charge_resume_refused", "program_done",
                        "program_aborted", "power_aborted", "autooff_fired", "protection_tripped",
                        "link_lost", "stop", "recording_full", "recording_error",
                        "charge_off_unconfirmed", "program_off_unconfirmed",
                        "power_off_unconfirmed", "autooff_unconfirmed"}) {
    CHECK(f.wants(n, EventLevel::info));  // on by name, whatever the level
  }
  // Off by default, unless the level is alarm.
  for (const char* n : {"setpoint_refused", "charge_phase", "link_restored", "write_failed",
                        "recording_started", "mqtt_command_refused"}) {
    CHECK(!f.wants(n, EventLevel::warning));
    CHECK(f.wants(n, EventLevel::alarm));
  }
  // An event the table does not know follows the level rule, and a future *_off_unconfirmed is on.
  CHECK(!f.wants("future_event", EventLevel::warning));
  CHECK(f.wants("future_event", EventLevel::alarm));
  CHECK(f.wants("sweep_off_unconfirmed", EventLevel::warning));
  // Every known event is in the table once, with a title.
  for (size_t k = 0; k < known_event_count(); ++k) {
    const KnownEvent& e = known_event(k);
    CHECK(event_name_ok(e.name));
    CHECK(e.title != nullptr && e.title[0] != '\0');
    CHECK_EQ(find_known_event(e.name), &e);
    // The table's default agrees with the rule.
    CHECK_EQ(default_on(e.name, e.level), e.default_on || e.level == EventLevel::alarm);
  }
}

TEST(per_event_choices) {
  Filter f;
  CHECK(f.set("stop", false));
  CHECK(f.set("write_failed", true));
  CHECK(!f.wants("stop", EventLevel::warning));
  CHECK(f.wants("write_failed", EventLevel::warning));
  CHECK(f.set("protection_tripped", false));  // even an alarm can be turned off
  CHECK(!f.wants("protection_tripped", EventLevel::alarm));
  CHECK(f.choice("stop") && !*f.choice("stop"));
  CHECK(!f.choice("link_lost"));
  f.reset("stop");
  CHECK(f.wants("stop", EventLevel::warning));
  CHECK_EQ(f.choice_count(), 2u);
  CHECK(!f.set("Bad Name", true));
  CHECK(!f.set("", true));
  CHECK(!f.set("a_name_that_is_far_too_long_for_it", true));
  f.reset_all();
  CHECK_EQ(f.choice_count(), 0u);
  // The table holds 64 choices.
  for (int k = 0; k < 64; ++k) CHECK(f.set(("e" + std::to_string(k)).c_str(), true));
  CHECK(!f.set("one_more", true));
  CHECK(f.set("e5", false));  // changing one already there still works
}

TEST(filter_text_round_trip) {
  Filter f;
  f.set("write_failed", true);
  f.set("stop", false);
  char buf[128];
  CHECK_EQ(f.to_text(buf, sizeof buf), std::strlen("+write_failed,-stop"));
  CHECK_EQ(buf, "+write_failed,-stop");
  Filter g;
  char err[128];
  CHECK(g.from_text(buf, err, sizeof err));
  CHECK(*g.choice("write_failed"));
  CHECK(!*g.choice("stop"));
  CHECK(g.from_text("", err, sizeof err));
  CHECK_EQ(g.choice_count(), 0u);
  char small[8];
  CHECK_EQ(f.to_text(small, sizeof small), 0u);
  CHECK_EQ(small, "");
  // All or nothing, with a sentence.
  g.set("stop", false);
  CHECK(!g.from_text("+ok,stop", err, sizeof err));
  CHECK_EQ(err, "Each entry of the event list is +name or -name.");
  CHECK(!*g.choice("stop"));  // unchanged
  CHECK(!g.from_text("+Bad", err, sizeof err));
  CHECK_EQ(err, "An event name has only lowercase letters, digits and _ (at most 31).");
  CHECK(!g.from_text("+a,-a", err, sizeof err));
  CHECK_EQ(err, "An event is listed twice.");
  CHECK(!g.from_text("+a,", err, sizeof err));
  CHECK(!g.from_text(",+a", err, sizeof err));
}

// ---- Messages --------------------------------------------------------------------------------

TEST(messages_per_event) {
  const Message m = event_message(ev(17, EventLevel::alarm, "protection_tripped", "OCP tripped at 2.5 A."),
                                  "2026-12-18T10:00:00Z");
  CHECK_EQ(m.kind, MessageKind::event);
  CHECK_EQ(m.event_id, 17u);
  CHECK_EQ(m.count, 1u);
  CHECK_EQ(m.title.data(), "Protection tripped");
  CHECK_EQ(m.text.data(), "OCP tripped at 2.5 A.");
  CHECK_EQ(m.utc.data(), "2026-12-18T10:00:00Z");
  CHECK_EQ(priority_name(EventLevel::alarm), "high");
  CHECK_EQ(priority_name(EventLevel::warning), "default");
  CHECK_EQ(priority_name(EventLevel::info), "low");
  char t[64];
  tags(m, t, sizeof t);
  CHECK_EQ(t, "rotating_light,protection_tripped");
  tags(msg(EventLevel::info, "charge_done"), t, sizeof t);
  CHECK_EQ(t, "white_check_mark,charge_done");
  tags(msg(EventLevel::warning, "charge_aborted"), t, sizeof t);  // stop: a warning
  CHECK_EQ(t, "warning,charge_aborted");
  tags(msg(EventLevel::warning, "unknown_thing"), t, sizeof t);
  CHECK_EQ(t, "warning,unknown_thing");
  // An unknown event takes its level as the title.
  CHECK_EQ(msg(EventLevel::alarm, "unknown_thing").title.data(), "Alarm");
  CHECK_EQ(msg(EventLevel::info, "unknown_thing").title.data(), "Note");
  const Message test = test_message(5, nullptr);
  CHECK_EQ(test.kind, MessageKind::test);
  CHECK_EQ(test.text.data(), "Test from RD6024: notifications reach you on this channel.");
  tags(test, t, sizeof t);
  CHECK_EQ(t, "test_tube,test");
}

TEST(more_message_text) {
  const Message newest = msg(EventLevel::warning, "link_lost");
  const Message m = more_message(70000, nullptr, 7, EventLevel::alarm, newest);
  CHECK_EQ(m.kind, MessageKind::more);
  CHECK_EQ(m.count, 7u);
  CHECK_EQ(m.level, EventLevel::alarm);
  CHECK_EQ(m.name.data(), "more_events");
  CHECK_EQ(m.title.data(), "7 more events");
  CHECK_EQ(m.text.data(),
           "\xE2\x80\xA6" "and 7 more events within a minute; the event log has them all. The newest: "
           "Supply not answering: STOP pressed.");
}

// ---- Rate limit ------------------------------------------------------------------------------

TEST(six_a_minute_then_folded_into_one_more_message) {
  RateLimit r;
  for (int k = 0; k < 6; ++k) CHECK(r.admit(k * 1000, msg()));
  // 7 more within the minute: folded.
  for (int k = 0; k < 7; ++k) {
    CHECK(!r.admit(10000 + k * 1000, msg(k == 3 ? EventLevel::alarm : EventLevel::info, "link_lost")));
  }
  CHECK_EQ(r.waiting(), 7u);
  Message more;
  CHECK(!r.take_more(59999, nullptr, more));  // the first send is still in the window
  CHECK(r.take_more(60000, nullptr, more));
  CHECK_EQ(more.kind, MessageKind::more);
  CHECK_EQ(more.count, 7u);
  CHECK_EQ(more.level, EventLevel::alarm);  // the highest folded
  CHECK_EQ(more.title.data(), "7 more events");
  CHECK_EQ(r.waiting(), 0u);
  CHECK_EQ(r.folded_total(), 7u);
  CHECK(!r.take_more(60000, nullptr, more));  // nothing left
  // The "more" message took a place in the window: the next event waits for the second slot.
  CHECK(r.admit(61000, msg()));
  CHECK(!r.admit(61500, msg()));  // slots of 2 s .. 5 s are still in the window
  CHECK(r.take_more(62000, nullptr, more));
  CHECK_EQ(more.kind, MessageKind::event);  // a single folded event goes out as itself
}

TEST(a_new_event_waits_behind_folded_ones) {
  RateLimit r;
  for (int k = 0; k < 6; ++k) r.admit(0, msg());
  CHECK(!r.admit(1000, msg()));
  // The window has room again, but one is folded: the new one joins it (order kept).
  CHECK(!r.admit(60000, msg()));
  Message more;
  CHECK(r.take_more(60000, nullptr, more));
  CHECK_EQ(more.count, 2u);
}

TEST(rate_limit_is_per_channel_in_the_notifier) {
  Notifier n;
  n.set_channel(Channel::ntfy, true);
  // 8 stop events: 6 queued, 2 folded on the one channel that is on.
  for (uint32_t k = 1; k <= 8; ++k) n.on_event(k * 100, ev(k, EventLevel::warning, "stop", "STOP."), nullptr);
  CHECK_EQ(n.queue().counts(Channel::ntfy).waiting, 6u);
  CHECK_EQ(n.queue().counts(Channel::webhook).waiting, 0u);
  CHECK_EQ(n.rate(Channel::ntfy).waiting(), 2u);
  n.poll(30000, nullptr);
  CHECK_EQ(n.queue().counts(Channel::ntfy).waiting, 6u);
  n.poll(60100, nullptr);
  CHECK_EQ(n.queue().counts(Channel::ntfy).waiting, 7u);
  CHECK_EQ(n.rate(Channel::ntfy).waiting(), 0u);
  // Filtered events take no place at all.
  n.on_event(61000, ev(9, EventLevel::info, "charge_phase", "CV."), nullptr);
  CHECK_EQ(n.queue().counts(Channel::ntfy).waiting, 7u);
}

// ---- Queue -----------------------------------------------------------------------------------

TEST(queue_delivers_in_order_per_channel) {
  Queue q;
  CHECK(q.push(0, msg(EventLevel::warning, "stop", 1), kBoth));
  CHECK(q.push(0, msg(EventLevel::warning, "stop", 2), bit(Channel::webhook)));
  CHECK_EQ(q.used(), 2u);
  Job a, b, c;
  REQUIRE(q.take(0, a));
  REQUIRE(q.take(0, b));
  CHECK(a.channel != b.channel);                  // one per channel at a time
  CHECK_EQ(q.message(a).event_id, 1u);
  CHECK_EQ(q.message(b).event_id, 1u);
  CHECK(!q.take(0, c));                           // the webhook's second waits for its first
  CHECK_EQ(q.done(1, a, true), Outcome::delivered);
  CHECK_EQ(q.done(1, b, true), Outcome::delivered);
  REQUIRE(q.take(1, c));
  CHECK_EQ(c.channel, Channel::webhook);
  CHECK_EQ(q.message(c).event_id, 2u);
  CHECK_EQ(q.done(2, c, true), Outcome::delivered);
  CHECK_EQ(q.used(), 0u);
  CHECK_EQ(q.counts(Channel::ntfy).sent, 1u);
  CHECK_EQ(q.counts(Channel::webhook).sent, 2u);
  CHECK_EQ(q.next_due_ms(5), INT64_MAX);
}

TEST(queue_retries_with_back_off_and_gives_up_after_10_min) {
  Queue q;
  q.push(0, msg(), bit(Channel::ntfy));
  Job j;
  int64_t now = 0;
  // The tries: 0, then +2 s, +10 s, +60 s, +60 s ... while the next one is within 10 min.
  const int64_t want[] = {0, 2000, 12000, 72000, 132000, 192000, 252000, 312000, 372000, 432000, 492000, 552000};
  for (size_t k = 0; k < sizeof want / sizeof want[0]; ++k) {
    CHECK_EQ(q.next_due_ms(now), want[k]);
    CHECK(!q.take(want[k] - 1, j) || want[k] == 0);
    now = want[k];
    REQUIRE(q.take(now, j));
    const Outcome o = q.done(now, j, false);
    if (k + 1 < sizeof want / sizeof want[0]) {
      CHECK_EQ(o, Outcome::retry);
    } else {
      CHECK_EQ(o, Outcome::dropped);  // 552 s + 60 s is past 10 min
    }
  }
  CHECK_EQ(q.counts(Channel::ntfy).dropped, 1u);
  CHECK_EQ(q.counts(Channel::ntfy).waiting, 0u);
  CHECK_EQ(q.unreported_drops(Channel::ntfy), 1u);
  CHECK_EQ(q.used(), 0u);
}

TEST(queue_expires_messages_the_network_never_took) {
  Queue q;
  q.push(0, msg(), kBoth);
  q.expire(599999);
  CHECK_EQ(q.counts(Channel::ntfy).waiting, 1u);
  q.expire(600000);
  CHECK_EQ(q.counts(Channel::ntfy).waiting, 0u);
  CHECK_EQ(q.counts(Channel::ntfy).dropped, 1u);
  CHECK_EQ(q.counts(Channel::webhook).dropped, 1u);
  Job j;
  CHECK(!q.take(600001, j));
}

TEST(drops_are_reported_in_the_next_delivered_message) {
  Queue q;
  q.push(0, msg(), bit(Channel::ntfy));
  q.expire(600000);  // dropped
  q.push(600000, msg(EventLevel::warning, "stop", 2), bit(Channel::ntfy));
  Job j;
  REQUIRE(q.take(600000, j));
  CHECK_EQ(j.dropped_before, 1u);
  CHECK_EQ(q.done(600001, j, false), Outcome::retry);  // not delivered: still unreported
  CHECK_EQ(q.unreported_drops(Channel::ntfy), 1u);
  REQUIRE(q.take(602001, j));
  CHECK_EQ(j.dropped_before, 1u);
  CHECK_EQ(q.done(602002, j, true), Outcome::delivered);
  CHECK_EQ(q.unreported_drops(Channel::ntfy), 0u);
  CHECK_EQ(q.counts(Channel::ntfy).dropped, 1u);  // the count stays
}

TEST(a_full_queue_pushes_out_the_oldest_lowest_and_never_blocks) {
  Queue q;
  for (uint32_t k = 1; k <= Queue::kCapacity; ++k) {
    CHECK(q.push(k, msg(k == 1 ? EventLevel::alarm : EventLevel::info, "x", k), bit(Channel::webhook)));
  }
  CHECK_EQ(q.used(), Queue::kCapacity);
  // An alarm pushes out the oldest info (id 2), not the older alarm (id 1).
  CHECK(q.push(100, msg(EventLevel::alarm, "protection_tripped", 99), bit(Channel::webhook)));
  CHECK_EQ(q.counts(Channel::webhook).dropped, 1u);
  CHECK_EQ(q.used(), Queue::kCapacity);
  // Fill the rest with warnings: they push out the infos one by one.
  for (uint32_t k = 0; k < Queue::kCapacity - 2; ++k) {
    CHECK(q.push(200 + k, msg(EventLevel::warning, "stop", 200 + k), bit(Channel::webhook)));
  }
  CHECK_EQ(q.counts(Channel::webhook).dropped, 15u);
  // Now the lowest is a warning: an info is dropped itself, a warning pushes the oldest warning.
  CHECK(!q.push(300, msg(EventLevel::info, "x", 300), bit(Channel::webhook)));
  CHECK_EQ(q.counts(Channel::webhook).dropped, 16u);
  CHECK(q.push(301, msg(EventLevel::warning, "x", 301), bit(Channel::webhook)));
  CHECK_EQ(q.counts(Channel::webhook).dropped, 17u);
  // The alarms are still the first out.
  Job j;
  REQUIRE(q.take(400, j));
  CHECK_EQ(q.message(j).event_id, 1u);
  CHECK_EQ(q.done(400, j, true), Outcome::delivered);
  REQUIRE(q.take(400, j));
  CHECK_EQ(q.message(j).event_id, 99u);
  // A push while a job is in flight never touches it.
  for (uint32_t k = 0; k < 40; ++k) q.push(500, msg(EventLevel::alarm, "x", 1000 + k), bit(Channel::webhook));
  CHECK_EQ(q.done(501, j, true), Outcome::delivered);
  CHECK_EQ(q.counts(Channel::webhook).sent, 2u);
  // Nothing to send on an empty channel and nothing waits: take() simply says no.
  Job none;
  CHECK(!q.take(501, none) || none.channel == Channel::webhook);
}

TEST(cancel_and_stale_jobs) {
  Queue q;
  q.push(0, msg(), kBoth);
  Job j;
  REQUIRE(q.take(0, j));
  const Channel c = j.channel;
  q.cancel(c);  // the channel was switched off meanwhile
  CHECK_EQ(q.done(1, j, false), Outcome::stale);  // ignored: no retry, no error to record
  CHECK_EQ(q.done(1, j, true), Outcome::stale);
  CHECK_EQ(q.counts(c).sent, 0u);
  CHECK_EQ(q.counts(c).dropped, 0u);  // a cancel is not a drop
  CHECK_EQ(q.counts(c).waiting, 0u);
  CHECK_EQ(q.used(), 1u);  // still waiting for the other channel
  Job bad;
  bad.slot = 200;
  CHECK_EQ(q.done(1, bad, true), Outcome::stale);
}

TEST(events_lost_before_the_queue_are_counted_and_reported) {
  Queue q;
  q.lost(Channel::ntfy, 3);
  q.lost(Channel::ntfy, 0);
  CHECK_EQ(q.counts(Channel::ntfy).dropped, 3u);
  CHECK_EQ(q.unreported_drops(Channel::ntfy), 3u);
  CHECK_EQ(q.counts(Channel::webhook).dropped, 0u);
  // the next message on that channel carries the count, and a delivery clears it
  q.push(0, msg(), bit(Channel::ntfy));
  Job j;
  REQUIRE(q.take(0, j));
  CHECK_EQ(j.dropped_before, 3u);
  CHECK_EQ(q.done(1, j, true), Outcome::delivered);
  CHECK_EQ(q.unreported_drops(Channel::ntfy), 0u);
  CHECK_EQ(q.counts(Channel::ntfy).dropped, 3u);
}

TEST(test_messages_go_first_once) {
  Notifier n;
  CHECK_EQ(n.test(0, nullptr), 0u);  // no channel on
  n.set_channel(Channel::ntfy, true);
  n.set_channel(Channel::webhook, true);
  n.on_event(0, ev(1, EventLevel::warning, "stop", "STOP."), nullptr);
  CHECK_EQ(n.test(0, nullptr), kBoth);
  CHECK_EQ(n.queue().test_state(Channel::ntfy), TestState::waiting);
  Job j;
  REQUIRE(n.queue().take(0, j));
  CHECK_EQ(n.queue().message(j).kind, MessageKind::test);
  CHECK_EQ(n.queue().done(1, j, false), Outcome::test_failed);  // no retry
  Job k;
  REQUIRE(n.queue().take(1, k));  // the other channel's test, before the event
  CHECK_EQ(n.queue().message(k).kind, MessageKind::test);
  CHECK_EQ(n.queue().done(1, k, true), Outcome::delivered);
  CHECK_EQ(n.queue().test_state(j.channel), TestState::failed);
  CHECK_EQ(n.queue().test_state(k.channel), TestState::delivered);
  CHECK_EQ(test_state_name(TestState::failed), "failed");
  // Tests do not count as sent or dropped; the event is still there for both.
  CHECK_EQ(n.queue().counts(Channel::ntfy).sent + n.queue().counts(Channel::webhook).sent, 0u);
  CHECK_EQ(n.queue().counts(Channel::ntfy).waiting, 1u);
  // A test that is not sent within 30 s failed.
  n.test(10, nullptr);
  n.queue().expire(30010);
  CHECK_EQ(n.queue().test_state(Channel::ntfy), TestState::failed);
  CHECK_EQ(n.queue().counts(Channel::ntfy).dropped, 0u);
  // Turning a channel off cancels what waits for it.
  n.set_channel(Channel::ntfy, false);
  CHECK_EQ(n.queue().counts(Channel::ntfy).waiting, 0u);
  CHECK_EQ(n.next_due_ms(40000), 40000);  // the webhook's event is due
}

// ---- Requests --------------------------------------------------------------------------------

TEST(ntfy_request_exact) {
  NtfyConfig c;
  c.server = "https://ntfy.sh/";
  c.topic = "rd6024-bench";
  c.token = "tk_abc123";
  Sender s;
  s.device_name = "RD6024 (1a2b3c)";
  s.ui_url = "http://192.168.1.50/";
  Request r;
  const Message m = event_message(ev(17, EventLevel::alarm, "protection_tripped", "OCP tripped at 2.5 A."), nullptr);
  REQUIRE(ntfy_request(c, s, m, 0, r));
  CHECK_EQ(r.url.data(), "https://ntfy.sh/rd6024-bench");
  CHECK_EQ(r.header("X-Title"), "RD6024 (1a2b3c): Protection tripped");
  CHECK_EQ(r.header("X-Priority"), "high");
  CHECK_EQ(r.header("X-Tags"), "rotating_light,protection_tripped");
  CHECK_EQ(r.header("X-Click"), "http://192.168.1.50/");
  CHECK_EQ(r.header("Authorization"), "Bearer tk_abc123");
  CHECK_EQ(r.header("Content-Type"), "text/plain; charset=utf-8");
  CHECK_EQ(r.header_count, 6u);
  CHECK_EQ(std::string(r.body.data(), r.body_len), std::string("OCP tripped at 2.5 A."));
  // Without a token and a UI link, and with drops to report.
  c.token = "";
  s.ui_url = nullptr;
  REQUIRE(ntfy_request(c, s, m, 2, r));
  CHECK(r.header("Authorization") == nullptr);
  CHECK(r.header("X-Click") == nullptr);
  CHECK_EQ(r.body.data(),
           "OCP tripped at 2.5 A.\n\n(2 earlier messages could not be delivered and were dropped.)");
  REQUIRE(ntfy_request(c, s, m, 1, r));
  CHECK(std::strstr(r.body.data(), "(1 earlier message could not be delivered and was dropped.)") != nullptr);
}

TEST(ntfy_title_outside_ascii_is_rfc_2047_encoded) {
  char out[128];
  CHECK(header_text("Charge done", out, sizeof out));
  CHECK_EQ(out, "Charge done");
  CHECK(header_text("B\xC3\xBCro: 30 \xC2\xB0" "C", out, sizeof out));
  CHECK_EQ(out, "=?UTF-8?B?QsO8cm86IDMwIMKwQw==?=");  // base64 of the UTF-8 bytes
  CHECK(header_text("a\r\nX-Evil: 1", out, sizeof out));  // no header injection
  CHECK_EQ(out, "=?UTF-8?B?YSAgWC1FdmlsOiAx?=");     // "a  X-Evil: 1"
  CHECK(header_text("=?x?=", out, sizeof out));       // would be read as an encoded word
  CHECK_EQ(out, "=?UTF-8?B?PT94Pz0=?=");
  char small[8];
  CHECK(!header_text("\xC3\xBC\xC3\xBC", small, sizeof small));
}

TEST(ntfy_settings_are_checked) {
  char err[160];
  NtfyConfig c;
  c.topic = "bench";
  CHECK(check_ntfy(c, err, sizeof err));
  c.server = "http://10.0.0.2:8080/ntfy";
  CHECK(check_ntfy(c, err, sizeof err));
  c.server = "ntfy.sh";
  CHECK(!check_ntfy(c, err, sizeof err));
  CHECK_EQ(err, "The ntfy server must be an http:// or https:// address of at most 190 characters, without spaces, ? or #.");
  c.server = "https://ntfy.sh/?x=1";
  CHECK(!check_ntfy(c, err, sizeof err));
  // Codex review: no credentials in the server address (it is shown without admin).
  for (const char* s : {"https://alice:private@example.org", "https://alice@example.org/ntfy", "http://example.org/a@b"}) {
    c.server = s;
    CHECK(!check_ntfy(c, err, sizeof err));
    CHECK_EQ(err, "The ntfy server address may not hold a user name or password (an @): it is shown without the admin PIN. Put the credential in the access token.");
    CHECK(!check_ntfy_server_private(s, err, sizeof err));
  }
  CHECK(check_ntfy_server_private("https://ntfy.example.org:8443/base", err, sizeof err));
  c.server = "https://ntfy.sh";
  c.topic = "";
  CHECK(!check_ntfy(c, err, sizeof err));
  CHECK_EQ(err, "The ntfy topic is missing.");
  c.topic = "a/b";
  CHECK(!check_ntfy(c, err, sizeof err));
  CHECK_EQ(err, "The ntfy topic may have at most 64 letters, digits, - and _ (as ntfy allows).");
  c.topic = "ok";
  c.token = "has space";
  CHECK(!check_ntfy(c, err, sizeof err));
  Request r;
  CHECK(!ntfy_request(c, Sender{}, msg(), 0, r));
}

TEST(webhook_body_exact_and_signed) {
  Sender s;
  s.device_name = "RD6024 (1a2b3c)";
  s.device_id = "1a2b3c";
  s.ui_url = "http://192.168.1.50/";
  const Message m = event_message(ev(17, EventLevel::alarm, "protection_tripped", "OCP tripped at 2.5 A."),
                                  "2026-12-18T10:00:00Z");
  char body[1024];
  const size_t n = webhook_body(s, m, 0, body, sizeof body);
  CHECK_EQ(n, std::strlen(body));
  CHECK_EQ(body,
           "{\"device\":\"RD6024 (1a2b3c)\",\"device_id\":\"1a2b3c\",\"url\":\"http://192.168.1.50/\","
           "\"kind\":\"event\",\"id\":17,\"t_ms\":1000,\"utc\":\"2026-12-18T10:00:00Z\",\"level\":\"alarm\","
           "\"name\":\"protection_tripped\",\"title\":\"Protection tripped\","
           "\"text\":\"OCP tripped at 2.5 A.\",\"count\":1,\"dropped\":0}");
  JsonToken tok[64];
  JsonDoc d;
  CHECK(d.parse(body, n, tok, 64));

  WebhookConfig c;
  c.url = "http://homeassistant.local:8123/api/webhook/rd6024";
  c.secret = "s3cret";
  Request r;
  REQUIRE(webhook_request(c, s, m, 0, r));
  CHECK_EQ(r.url.data(), "http://homeassistant.local:8123/api/webhook/rd6024");
  CHECK_EQ(r.body.data(), body);
  CHECK_EQ(r.body_len, n);
  CHECK_EQ(r.header("Content-Type"), "application/json");
  CHECK_EQ(r.header("X-RD6024-Event"), "protection_tripped");
  // The signature is HMAC-SHA256(secret, body) in hex.
  uint8_t mac[kSha256Size];
  hmac_sha256("s3cret", 6, body, n, mac);
  char hex[65];
  to_hex(mac, sizeof mac, hex, sizeof hex);
  CHECK_EQ(r.header("X-RD6024-Signature"), ("sha256=" + std::string(hex)).c_str());
  // A fixed vector (RFC 4231 test case 2, as a webhook would sign it).
  char sig[72];
  CHECK(webhook_signature("Jefe", "what do ya want for nothing?", 28, sig, sizeof sig));
  CHECK_EQ(sig, "sha256=5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
  CHECK(!webhook_signature("Jefe", "x", 1, sig, 70));
  // Without a secret, no signature.
  c.secret = nullptr;
  REQUIRE(webhook_request(c, s, m, 0, r));
  CHECK(r.header("X-RD6024-Signature") == nullptr);
}

TEST(webhook_body_for_more_and_test) {
  Sender s;  // nothing known: nulls
  char body[1024];
  const Message more = more_message(70000, nullptr, 7, EventLevel::warning, msg());
  CHECK(webhook_body(s, more, 3, body, sizeof body) > 0);
  CHECK(std::strstr(body, "{\"device\":null,\"device_id\":null,\"url\":null,\"kind\":\"more\",\"id\":null,"
                          "\"t_ms\":70000,\"utc\":null,\"level\":\"warning\",\"name\":\"more_events\","
                          "\"title\":\"7 more events\",") == body);
  CHECK(std::strstr(body, "\"count\":7,\"dropped\":3}") != nullptr);
  CHECK(webhook_body(s, test_message(5, nullptr), 0, body, sizeof body) > 0);
  CHECK(std::strstr(body, "\"kind\":\"test\",\"id\":null") != nullptr);
  CHECK(std::strstr(body, "\"count\":0,") != nullptr);
  // The longest message still fits the request body.
  Message big = msg();
  std::memset(big.text.data(), '\x01', big.text.size() - 1);  // each byte escaped to 6
  std::memset(big.title.data(), '\x01', big.title.size() - 1);
  const std::string name(48, '\x01');
  const std::string url = "https://" + std::string(240, 'u');
  s.device_name = name.c_str();
  s.device_id = "abcdefghijklmnop";
  s.ui_url = url.c_str();
  Request r;
  WebhookConfig c;
  c.url = url.c_str();
  CHECK(webhook_request(c, s, big, 4000000000u, r));
}

TEST(webhook_settings_are_checked) {
  char err[160];
  WebhookConfig c;
  c.url = "https://example.com/hook?x=1";
  CHECK(check_webhook(c, err, sizeof err));
  c.url = "example.com/hook";
  CHECK(!check_webhook(c, err, sizeof err));
  CHECK_EQ(err, "The webhook must be an http:// or https:// address of at most 255 characters, without spaces.");
  c.url = "https://example.com/a b";
  CHECK(!check_webhook(c, err, sizeof err));
  c.url = "https://example.com/";
  const std::string long_secret(129, 's');
  c.secret = long_secret.c_str();
  CHECK(!check_webhook(c, err, sizeof err));
  CHECK_EQ(err, "The webhook secret may have at most 128 characters.");
}

TEST(the_whole_path_from_event_to_request) {
  // What the firmware's sending task does, end to end, with a failing network for a while.
  Notifier n;
  n.set_channel(Channel::ntfy, true);
  NtfyConfig cfg;
  cfg.topic = "bench";
  Sender s;
  s.device_name = "RD6024 (1a2b3c)";
  n.on_event(0, ev(5, EventLevel::info, "charge_done", "The battery is full: 4.20 Ah."), nullptr);
  n.on_event(0, ev(6, EventLevel::info, "charge_phase", "Constant voltage."), nullptr);  // filtered
  int64_t now = 0;
  int attempts = 0;
  Request req;
  while (now < 700000) {
    n.poll(now, nullptr);
    Job j;
    if (n.queue().take(now, j)) {
      REQUIRE(ntfy_request(cfg, s, n.queue().message(j), j.dropped_before, req));
      ++attempts;
      const bool network_up = now >= 12000;  // the 3rd try gets through
      n.queue().done(now, j, network_up);
    }
    const int64_t next = n.next_due_ms(now);
    if (next == INT64_MAX) break;
    now = next > now ? next : now + 1;
  }
  CHECK_EQ(attempts, 3);
  CHECK_EQ(req.header("X-Title"), "RD6024 (1a2b3c): Charge done");
  CHECK_EQ(req.header("X-Priority"), "low");
  CHECK_EQ(req.header("X-Tags"), "white_check_mark,charge_done");
  CHECK_EQ(n.queue().counts(Channel::ntfy).sent, 1u);
  CHECK_EQ(n.queue().counts(Channel::ntfy).waiting, 0u);
}
