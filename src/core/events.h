// A small ring of events (protection trips, refused setpoints, link loss, ...), for the UI's
// log and toasts, GET /api/events and benchlink.
//
// Every event gets the next id (1, 2, 3, ...), so a client that has seen id n asks for
// "since n" and gets exactly what it missed, as long as it is still in the ring. Names and
// texts are copied into fixed buffers and cut at the end (at a UTF-8 character boundary).
//
// Not thread-safe: the firmware guards it with a mutex.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace rdc {

enum class EventLevel : uint8_t { info, warning, alarm };
const char* event_level_name(EventLevel l);  // "info", "warning", "alarm"

struct Event {
  uint32_t id = 0;
  int64_t t_ms = 0;
  EventLevel level = EventLevel::info;
  std::array<char, 32> name{};   // short machine name, e.g. "setpoint_refused"
  std::array<char, 160> text{};  // a plain sentence for a person
};

class EventLog {
 public:
  explicit EventLog(size_t capacity = 64);  // allocated once, here

  // Adds an event and returns its id.
  uint32_t add(int64_t t_ms, EventLevel level, const char* name, const char* text);

  // Events with id > after_id, oldest first, at most max. Returns how many were copied.
  size_t since(uint32_t after_id, Event* out, size_t max) const;
  // The newest events, newest first, at most max.
  size_t newest(Event* out, size_t max) const;

  size_t size() const { return size_; }
  size_t capacity() const { return ring_.size(); }
  uint32_t last_id() const { return next_id_ - 1; }  // 0 before the first event
  // Id of the oldest event held (0 when empty). A client whose last id is below oldest_id()-1
  // has missed events.
  uint32_t oldest_id() const;

 private:
  const Event& nth_oldest(size_t k) const;

  std::vector<Event> ring_;
  size_t head_ = 0;  // where the next event goes
  size_t size_ = 0;
  uint32_t next_id_ = 1;
};

// Copies text into dst (size bytes, always terminated), cut at a UTF-8 character boundary.
void copy_text(char* dst, size_t size, const char* src);

}  // namespace rdc
