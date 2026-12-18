// Event ring: increasing ids, "since id", newest first, and safe text copies.
#include <cstring>
#include <string>

#include "events.h"
#include "testing.h"

using namespace rdc;

TEST(ids_increase_from_1) {
  EventLog log(4);
  CHECK_EQ(log.last_id(), 0u);
  CHECK_EQ(log.oldest_id(), 0u);
  CHECK_EQ(log.add(100, EventLevel::info, "boot", "Started."), 1u);
  CHECK_EQ(log.add(200, EventLevel::warning, "setpoint_refused", "12.5 V is above the limit of 12.0 V."), 2u);
  CHECK_EQ(log.last_id(), 2u);
  CHECK_EQ(log.size(), 2u);
}

TEST(since_returns_what_was_missed_oldest_first) {
  EventLog log(8);
  for (int k = 0; k < 5; ++k) log.add(k * 10, EventLevel::info, "e", "text");
  Event out[8];
  size_t n = log.since(2, out, 8);
  CHECK_EQ(n, 3u);
  CHECK_EQ(out[0].id, 3u);
  CHECK_EQ(out[2].id, 5u);
  CHECK_EQ(out[0].t_ms, 20);
  n = log.since(5, out, 8);
  CHECK_EQ(n, 0u);
  n = log.since(0, out, 2);  // limited: the oldest two
  CHECK_EQ(n, 2u);
  CHECK_EQ(out[1].id, 2u);
}

TEST(ring_drops_the_oldest) {
  EventLog log(3);
  for (int k = 0; k < 7; ++k) log.add(k, EventLevel::alarm, "e", "t");
  CHECK_EQ(log.size(), 3u);
  CHECK_EQ(log.oldest_id(), 5u);
  CHECK_EQ(log.last_id(), 7u);
  Event out[3];
  CHECK_EQ(log.since(1, out, 3), 3u);  // id 2..4 are gone: the client sees the gap by the ids
  CHECK_EQ(out[0].id, 5u);
}

TEST(newest_first) {
  EventLog log(4);
  log.add(1, EventLevel::info, "a", "A");
  log.add(2, EventLevel::warning, "b", "B");
  log.add(3, EventLevel::alarm, "c", "C");
  Event out[2];
  CHECK_EQ(log.newest(out, 2), 2u);
  CHECK_EQ(out[0].id, 3u);
  CHECK_EQ(out[0].name.data(), "c");
  CHECK_EQ(out[0].level, EventLevel::alarm);
  CHECK_EQ(out[1].text.data(), "B");
  CHECK_EQ(event_level_name(EventLevel::warning), "warning");
}

TEST(long_texts_are_cut_at_a_character_boundary) {
  EventLog log(2);
  std::string text(158, 'x');
  text += "\xC3\x97 more";  // "×" would straddle the end of the 160-byte buffer
  log.add(0, EventLevel::info, "a_very_long_event_name_that_does_not_fit", text.c_str());
  Event out[1];
  REQUIRE(log.newest(out, 1) == 1);
  CHECK_EQ(std::strlen(out[0].text.data()), 158u);  // the 2-byte character is left out whole
  CHECK_EQ(std::strlen(out[0].name.data()), 31u);
  char small[4];
  copy_text(small, sizeof(small), "ab\xC3\x97");
  CHECK_EQ(small, "ab");
  copy_text(small, sizeof(small), nullptr);
  CHECK_EQ(small, "");
}
