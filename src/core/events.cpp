#include "events.h"

namespace rdc {

const char* event_level_name(EventLevel l) {
  switch (l) {
    case EventLevel::info: return "info";
    case EventLevel::warning: return "warning";
    case EventLevel::alarm: return "alarm";
  }
  return "info";
}

void copy_text(char* dst, size_t size, const char* src) {
  if (dst == nullptr || size == 0) return;
  size_t n = 0;
  if (src != nullptr) {
    while (src[n] != '\0' && n + 1 < size) ++n;
    // Cut: if the next byte is a UTF-8 continuation byte (10xxxxxx), the character at the end
    // is incomplete; go back to its first byte.
    if (src[n] != '\0') {
      while (n > 0 && (static_cast<unsigned char>(src[n]) & 0xC0) == 0x80) --n;
    }
    for (size_t k = 0; k < n; ++k) dst[k] = src[k];
  }
  dst[n] = '\0';
}

EventLog::EventLog(size_t capacity) : ring_(capacity > 0 ? capacity : 1) {}

uint32_t EventLog::add(int64_t t_ms, EventLevel level, const char* name, const char* text) {
  Event& e = ring_[head_];
  e.id = next_id_++;
  e.t_ms = t_ms;
  e.level = level;
  copy_text(e.name.data(), e.name.size(), name);
  copy_text(e.text.data(), e.text.size(), text);
  head_ = (head_ + 1) % ring_.size();
  if (size_ < ring_.size()) ++size_;
  return e.id;
}

const Event& EventLog::nth_oldest(size_t k) const {
  const size_t cap = ring_.size();
  return ring_[(head_ + cap - size_ + k) % cap];
}

uint32_t EventLog::oldest_id() const { return size_ == 0 ? 0 : nth_oldest(0).id; }

size_t EventLog::since(uint32_t after_id, Event* out, size_t max) const {
  if (out == nullptr) return 0;
  size_t n = 0;
  for (size_t k = 0; k < size_ && n < max; ++k) {
    const Event& e = nth_oldest(k);
    if (e.id > after_id) out[n++] = e;
  }
  return n;
}

size_t EventLog::newest(Event* out, size_t max) const {
  if (out == nullptr) return 0;
  size_t n = 0;
  for (size_t k = 0; k < size_ && n < max; ++k) out[n++] = nth_oldest(size_ - 1 - k);
  return n;
}

}  // namespace rdc
