// Received bytes into a protocol in chunks, the rest kept up to the limit (rx_spill.h).
#include <string>
#include <vector>

#include "rx_spill.h"
#include "testing.h"

using namespace rdc;

namespace {

// A protocol with an input of `room` bytes; run() consumes all of it unless it waits.
struct Sink : ByteSink {
  size_t room;
  bool waiting = false;
  bool closing = false;
  std::string held;      // taken, not run yet
  std::string consumed;  // run, in order
  int runs = 0;
  explicit Sink(size_t r) : room(r) {}
  size_t take(const uint8_t* data, size_t len) override {
    const size_t n = len < room - held.size() ? len : room - held.size();
    held.append(reinterpret_cast<const char*>(data), n);
    return n;
  }
  bool run() override {
    ++runs;
    if (!waiting) {
      consumed += held;
      held.clear();
    }
    return !closing;
  }
};

std::vector<uint8_t> pattern(size_t n, char base) {
  std::vector<uint8_t> v(n);
  for (size_t k = 0; k < n; ++k) v[k] = static_cast<uint8_t>(base + k % 26);
  return v;
}

}  // namespace

TEST(a_segment_larger_than_the_spill_goes_through_in_chunks) {
  Sink s(600);
  RxSpill spill;
  const std::vector<uint8_t> in = pattern(1500, 'a');
  CHECK(spill.receive(in.data(), in.size(), s));
  CHECK_EQ(spill.size(), 0u);
  s.run();
  CHECK_EQ(s.consumed, std::string(in.begin(), in.end()));
  CHECK(s.runs >= 2);
}

TEST(only_what_the_protocol_cannot_take_is_kept_and_more_closes) {
  Sink s(600);
  s.waiting = true;  // a *OPC? waits: nothing is consumed
  RxSpill spill;
  const std::vector<uint8_t> a = pattern(1000, 'a');
  CHECK(spill.receive(a.data(), a.size(), s));
  CHECK_EQ(s.held.size(), 600u);
  CHECK_EQ(spill.size(), 400u);
  const std::vector<uint8_t> b = pattern(624, 'A');
  CHECK(spill.receive(b.data(), b.size(), s));  // 400 + 624 = 1024: still fits
  CHECK_EQ(spill.size(), 1024u);
  const uint8_t one = 'x';
  CHECK(!spill.receive(&one, 1, s));  // more than can be answered
  // The wait ends: everything in order, kept bytes first.
  s.waiting = false;
  s.run();
  spill.drain(s);
  s.run();
  CHECK_EQ(spill.size(), 0u);
  CHECK_EQ(s.consumed, std::string(a.begin(), a.end()) + std::string(b.begin(), b.end()));
}

TEST(new_bytes_wait_behind_kept_ones) {
  Sink s(10);
  s.waiting = true;
  RxSpill spill;
  const std::vector<uint8_t> a = pattern(20, 'a');
  CHECK(spill.receive(a.data(), a.size(), s));
  CHECK_EQ(spill.size(), 10u);
  s.waiting = false;  // room comes back only by running: the kept bytes go first
  const std::vector<uint8_t> b = pattern(5, 'A');
  CHECK(spill.receive(b.data(), b.size(), s));
  s.run();
  spill.drain(s);
  s.run();
  CHECK_EQ(s.consumed, std::string(a.begin(), a.end()) + std::string(b.begin(), b.end()));
}

TEST(a_limit_of_zero_keeps_nothing) {
  Sink s(100);
  s.waiting = true;
  RxSpill spill(0);
  const std::vector<uint8_t> a = pattern(100, 'a');
  CHECK(spill.receive(a.data(), a.size(), s));  // all taken
  const uint8_t one = 'x';
  CHECK(!spill.receive(&one, 1, s));
}

TEST(a_closing_protocol_stops_the_feed) {
  Sink s(10);
  s.closing = true;
  RxSpill spill;
  const std::vector<uint8_t> a = pattern(5000, 'a');
  CHECK(spill.receive(a.data(), a.size(), s));  // not an overflow: the client goes anyway
  CHECK_EQ(s.runs, 1);
  CHECK_EQ(spill.size(), 0u);
}

TEST(kept_bytes_can_be_changed_in_place_and_go_in_as_changed) {
  Sink s(4);
  s.waiting = true;
  RxSpill spill;
  const std::string in = "abcdefgh";
  CHECK(spill.receive(reinterpret_cast<const uint8_t*>(in.data()), in.size(), s));
  REQUIRE(spill.size() == 4u);
  CHECK_EQ(std::string(reinterpret_cast<const char*>(spill.data()), spill.size()), std::string("efgh"));
  spill.data()[1] = ' ';  // a STOP that ran, blanked out
  s.waiting = false;
  s.run();
  spill.drain(s);
  s.run();
  CHECK_EQ(s.consumed, std::string("abcde gh"));
}
