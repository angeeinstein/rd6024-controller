#include "notify.h"

#include <cstring>

#include "json_writer.h"
#include "sha256.h"
#include "text_buf.h"

namespace rdc::notify {

namespace {

constexpr EventLevel I = EventLevel::info;
constexpr EventLevel W = EventLevel::warning;
constexpr EventLevel A = EventLevel::alarm;

// Every event the firmware raises today (docs/spec/api.md, the event lists of each section).
// default_on: docs/spec/mqtt-notify.md "What is sent"; every alarm is on by default as well.
constexpr KnownEvent kEvents[] = {
    // the supply
    {"stop", W, true, "STOP", "octagonal_sign"},
    {"stop_released", I, false, "STOP released", nullptr},
    {"protection_tripped", A, true, "Protection tripped", nullptr},
    {"protection_changed", I, false, "Protection settings changed", nullptr},
    {"protection_reset", I, false, "Protection reset", nullptr},
    {"link_lost", W, true, "Supply not answering", "electric_plug"},
    {"link_restored", I, false, "Supply answers again", nullptr},
    {"psu_found", I, false, "Supply found", nullptr},
    {"psu_failed", A, false, "Supply service failed", nullptr},
    {"model_unknown", A, false, "Unknown supply model", nullptr},
    {"output_on_during_stop", A, false, "Output on during STOP", nullptr},
    {"setpoint_refused", W, false, "Setpoint refused", nullptr},
    {"setpoint_lowered", W, false, "Setpoint lowered", nullptr},
    {"write_failed", W, false, "Write to the supply failed", nullptr},
    {"front_panel_change", W, false, "Changed at the front panel", nullptr},
    {"limits_changed", I, false, "Limits changed", nullptr},
    {"input_power", W, false, "Input power changed", nullptr},
    {"supply_clock", I, false, "Supply's clock set", nullptr},
    {"time_zone", I, false, "Time zone changed", nullptr},
    {"local_on", I, false, "Local mode on", nullptr},
    {"local_off", I, false, "Local mode off", nullptr},
    {"sim_on", I, false, "Simulator on", nullptr},
    {"sim_off", I, false, "Simulator off", nullptr},
    // charging
    {"charge_started", I, false, "Charge started", "battery"},
    {"charge_phase", I, false, "Charge phase", "battery"},
    {"charge_info", I, false, "Charge", "battery"},
    {"charge_ir", I, false, "Battery resistance", "battery"},
    {"charge_warning", W, false, "Charge warning", nullptr},
    {"charge_done", I, true, "Charge done", "white_check_mark"},
    {"charge_aborted", A, true, "Charge aborted", nullptr},
    {"charge_resumed", I, false, "Charge resumed", "battery"},
    {"charge_resume_refused", A, true, "Charge not resumed", nullptr},
    {"charge_off_unconfirmed", A, true, "Output not confirmed off", nullptr},
    // programs and constant power
    {"program_started", I, false, "Program started", nullptr},
    {"program_step", I, false, "Program step", nullptr},
    {"program_warning", W, false, "Program warning", nullptr},
    {"program_info", I, false, "Program", nullptr},
    {"program_done", I, true, "Program done", "white_check_mark"},
    {"program_aborted", A, true, "Program aborted", nullptr},
    {"program_off_unconfirmed", A, true, "Output not confirmed off", nullptr},
    {"program_resume_refused", A, true, "Program not resumed", nullptr},
    {"power_started", I, false, "Constant power started", nullptr},
    {"power_warning", W, false, "Constant power warning", nullptr},
    {"power_info", I, false, "Constant power", nullptr},
    {"power_done", I, true, "Constant power done", "white_check_mark"},
    {"power_aborted", A, true, "Constant power aborted", nullptr},
    {"power_off_unconfirmed", A, true, "Output not confirmed off", nullptr},
    {"power_resume_refused", A, true, "Constant power not resumed", nullptr},
    // auto-off
    {"autooff_fired", I, true, "Auto-off", "white_check_mark"},
    {"autooff_warning", W, false, "Auto-off warning", nullptr},
    {"autooff_unconfirmed", A, true, "Output not confirmed off", nullptr},
    {"autooff_rearmed", I, false, "Auto-off re-armed", nullptr},
    {"autooff_not_rearmed", W, false, "Auto-off not re-armed", nullptr},
    // recording
    {"recording_started", I, false, "Recording started", nullptr},
    {"recording_stopped", I, false, "Recording stopped", nullptr},
    {"recording_resumed", W, false, "Recording resumed", nullptr},
    {"recording_low_space", W, false, "Recording: little space left", nullptr},
    {"recording_full", W, true, "Recording stopped: flash full", nullptr},
    {"recording_error", A, true, "Recording failed", nullptr},
    // the controller
    {"reboot", I, false, "Controller restarted", nullptr},
    {"ota_started", I, false, "Update started", nullptr},
    {"ota_installed", I, false, "Update installed", nullptr},
    {"ota_failed", W, false, "Update failed", nullptr},
    {"pin_changed", I, false, "Admin PIN changed", nullptr},
    {"config_restored", I, false, "Configuration restored", nullptr},
    {"button_stuck", A, false, "Button stuck", nullptr},
    {"programs_damaged", W, false, "Program library damaged", nullptr},
    {"batteries_damaged", W, false, "Battery library damaged", nullptr},
    {"boot", I, false, "Controller started", nullptr},
    {"default_credentials", W, false, "Default PIN or password", nullptr},
    {"fs_failed", W, false, "File system not mounted", nullptr},
    {"time_synced", I, false, "Clock set", nullptr},
    {"wifi_connected", I, false, "Wi-Fi connected", nullptr},
    {"wifi_disconnected", W, false, "Wi-Fi disconnected", nullptr},
    {"wifi_failed", A, false, "Wi-Fi failed", nullptr},
    // instrument interfaces
    {"interfaces_changed", I, false, "Interfaces changed", nullptr},
    {"remote_connected", I, false, "Interface client connected", nullptr},
    {"remote_disconnected", I, false, "Interface client disconnected", nullptr},
    {"remote_refused", W, false, "Interface client refused", nullptr},
    // MQTT and notifications
    {"mqtt_connected", I, false, "MQTT connected", nullptr},
    {"mqtt_disconnected", W, false, "MQTT connection lost", nullptr},
    {"mqtt_failed", W, false, "MQTT broker not reachable", nullptr},
    {"mqtt_changed", I, false, "MQTT settings changed", nullptr},
    {"mqtt_command_refused", W, false, "MQTT command refused", nullptr},
    {"mqtt_retained", W, false, "Retained MQTT command", nullptr},
    {"mqtt_subscribe_failed", W, false, "MQTT commands not subscribed", nullptr},
    {"benchlink_connected", I, false, "Benchlink connected", nullptr},
    {"benchlink_disconnected", W, false, "Benchlink connection lost", nullptr},
    {"benchlink_failed", W, false, "Benchlink not reachable", nullptr},
    {"benchlink_changed", I, false, "Benchlink settings changed", nullptr},
    {"benchlink_action", I, false, "Changed through Benchlink", nullptr},
    {"benchlink_lost_off", W, true, "Output off: Benchlink away", nullptr},
    {"notify_changed", I, false, "Notification settings changed", nullptr},
};

const char* level_tag(EventLevel l) {
  switch (l) {
    case EventLevel::alarm: return "rotating_light";
    case EventLevel::warning: return "warning";
    case EventLevel::info: return "information_source";
  }
  return "information_source";
}

const char* level_title(EventLevel l) {
  switch (l) {
    case EventLevel::alarm: return "Alarm";
    case EventLevel::warning: return "Warning";
    case EventLevel::info: return "Note";
  }
  return "Note";
}

bool ends_with(const char* s, const char* suffix) {
  const size_t n = std::strlen(s), m = std::strlen(suffix);
  return n >= m && std::strcmp(s + n - m, suffix) == 0;
}

template <size_t N>
void set_text(std::array<char, N>& dst, const char* src) {
  copy_text(dst.data(), N, src);
}

bool visible_ascii(const char* s, size_t max) {
  if (s == nullptr) return false;
  size_t n = 0;
  for (; s[n] != '\0'; ++n) {
    const unsigned char u = static_cast<unsigned char>(s[n]);
    if (n >= max || u <= 0x20 || u >= 0x7F) return false;
  }
  return n > 0;
}

// http(s)://host... with no spaces or control characters, at most `max` bytes, no query or
// fragment when `plain` (a base that a path is added to).
bool http_url(const char* url, size_t max, bool plain) {
  if (!visible_ascii(url, max)) return false;
  const char* rest = nullptr;
  if (std::strncmp(url, "http://", 7) == 0) rest = url + 7;
  if (std::strncmp(url, "https://", 8) == 0) rest = url + 8;
  if (rest == nullptr || *rest == '\0' || *rest == '/') return false;
  if (plain && (std::strchr(url, '?') != nullptr || std::strchr(url, '#') != nullptr)) return false;
  return true;
}

bool empty(const char* s) { return s == nullptr || s[0] == '\0'; }

void say(char* err, size_t size, const char* text) {
  if (err != nullptr && size > 0) copy_text(err, size, text);
}

}  // namespace

const char* channel_name(Channel c) { return c == Channel::webhook ? "webhook" : "ntfy"; }

size_t known_event_count() { return sizeof kEvents / sizeof kEvents[0]; }
const KnownEvent& known_event(size_t k) { return kEvents[k < known_event_count() ? k : 0]; }

const KnownEvent* find_known_event(const char* name) {
  if (name == nullptr) return nullptr;
  for (const KnownEvent& e : kEvents) {
    if (std::strcmp(e.name, name) == 0) return &e;
  }
  return nullptr;
}

bool default_on(const char* name, EventLevel level) {
  if (level == EventLevel::alarm) return true;
  if (name == nullptr) return false;
  if (ends_with(name, "_off_unconfirmed")) return true;
  const KnownEvent* k = find_known_event(name);
  return k != nullptr && k->default_on;
}

bool event_name_ok(const char* name) {
  if (name == nullptr || name[0] == '\0') return false;
  size_t n = 0;
  for (; name[n] != '\0'; ++n) {
    const char c = name[n];
    if (n >= 31 || !((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return false;
  }
  return true;
}

// ---- Filter ----------------------------------------------------------------------------------

int Filter::index_of(const char* name) const {
  if (name == nullptr) return -1;
  for (size_t k = 0; k < count_; ++k) {
    if (std::strcmp(choices_[k].name.data(), name) == 0) return static_cast<int>(k);
  }
  return -1;
}

bool Filter::wants(const char* name, EventLevel level) const {
  const int k = index_of(name);
  if (k >= 0) return choices_[static_cast<size_t>(k)].on;
  return default_on(name, level);
}

bool Filter::set(const char* name, bool on) {
  if (!event_name_ok(name)) return false;
  const int k = index_of(name);
  if (k >= 0) {
    choices_[static_cast<size_t>(k)].on = on;
    return true;
  }
  if (count_ >= kMaxOverrides) return false;
  set_text(choices_[count_].name, name);
  choices_[count_].on = on;
  ++count_;
  return true;
}

void Filter::reset(const char* name) {
  const int k = index_of(name);
  if (k < 0) return;
  for (size_t j = static_cast<size_t>(k); j + 1 < count_; ++j) choices_[j] = choices_[j + 1];
  --count_;
}

std::optional<bool> Filter::choice(const char* name) const {
  const int k = index_of(name);
  if (k < 0) return std::nullopt;
  return choices_[static_cast<size_t>(k)].on;
}

size_t Filter::to_text(char* out, size_t size) const {
  if (out == nullptr || size == 0) return 0;
  out[0] = '\0';
  size_t len = 0;
  for (size_t k = 0; k < count_; ++k) {
    const char* n = choices_[k].name.data();
    const size_t need = (k > 0 ? 1 : 0) + 1 + std::strlen(n);
    if (len + need + 1 > size) {
      out[0] = '\0';
      return 0;
    }
    if (k > 0) out[len++] = ',';
    out[len++] = choices_[k].on ? '+' : '-';
    std::memcpy(out + len, n, std::strlen(n));
    len += std::strlen(n);
    out[len] = '\0';
  }
  return len;
}

bool Filter::from_text(const char* text, char* err, size_t err_size) {
  if (err != nullptr && err_size > 0) err[0] = '\0';
  Filter parsed;
  if (text != nullptr && text[0] != '\0') {
    const char* p = text;
    while (true) {
      const char* end = std::strchr(p, ',');
      const size_t n = end != nullptr ? static_cast<size_t>(end - p) : std::strlen(p);
      char name[40];
      if (n < 2 || n > 32 || (p[0] != '+' && p[0] != '-')) {
        say(err, err_size, "Each entry of the event list is +name or -name.");
        return false;
      }
      std::memcpy(name, p + 1, n - 1);
      name[n - 1] = '\0';
      if (!event_name_ok(name)) {
        say(err, err_size, "An event name has only lowercase letters, digits and _ (at most 31).");
        return false;
      }
      if (parsed.choice(name)) {
        say(err, err_size, "An event is listed twice.");
        return false;
      }
      if (!parsed.set(name, p[0] == '+')) {
        say(err, err_size, "The event list has more than 64 entries.");
        return false;
      }
      if (end == nullptr) break;
      p = end + 1;
    }
  }
  *this = parsed;
  return true;
}

// ---- Messages --------------------------------------------------------------------------------

Message event_message(const Event& e, const char* utc) {
  Message m;
  m.kind = MessageKind::event;
  m.level = e.level;
  m.event_id = e.id;
  m.t_ms = e.t_ms;
  m.count = 1;
  set_text(m.utc, utc != nullptr ? utc : "");
  set_text(m.name, e.name.data());
  const KnownEvent* k = find_known_event(e.name.data());
  set_text(m.title, k != nullptr ? k->title : level_title(e.level));
  set_text(m.text, e.text.data());
  return m;
}

Message more_message(int64_t now_ms, const char* utc, uint32_t count, EventLevel level,
                     const Message& newest) {
  Message m;
  m.kind = MessageKind::more;
  m.level = level;
  m.event_id = 0;
  m.t_ms = now_ms;
  m.count = count;
  set_text(m.utc, utc != nullptr ? utc : "");
  set_text(m.name, "more_events");
  {
    TextBuf t(m.title.data(), m.title.size());
    t.i(count).s(count == 1 ? " more event" : " more events");
  }
  TextBuf t(m.text.data(), m.text.size());
  t.s("\xE2\x80\xA6" "and ").i(count).s(count == 1 ? " more event" : " more events");
  t.s(" within a minute; the event log has them all. The newest: ");
  t.s(newest.title.data()).s(": ").s(newest.text.data());
  return m;
}

Message test_message(int64_t now_ms, const char* utc) {
  Message m;
  m.kind = MessageKind::test;
  m.level = EventLevel::info;
  m.event_id = 0;
  m.t_ms = now_ms;
  m.count = 0;
  set_text(m.utc, utc != nullptr ? utc : "");
  set_text(m.name, "test");
  set_text(m.title, "Test");
  set_text(m.text, "Test from RD6024: notifications reach you on this channel.");
  return m;
}

const char* priority_name(EventLevel level) {
  switch (level) {
    case EventLevel::alarm: return "high";
    case EventLevel::warning: return "default";
    case EventLevel::info: return "low";
  }
  return "default";
}

size_t tags(const Message& m, char* out, size_t size) {
  if (out == nullptr || size == 0) return 0;
  const char* emoji = level_tag(m.level);
  if (m.kind == MessageKind::test) {
    emoji = "test_tube";
  } else if (m.kind == MessageKind::event) {
    const KnownEvent* k = find_known_event(m.name.data());
    if (k != nullptr && k->tag != nullptr && m.level != EventLevel::alarm) emoji = k->tag;
  }
  TextBuf t(out, size);
  t.s(emoji).s(",").s(m.name.data());
  return t.length();
}

// ---- RateLimit -------------------------------------------------------------------------------

bool RateLimit::room(int64_t now_ms) const {
  if (count_ < kMax) return true;
  return now_ms - sent_[static_cast<size_t>(head_)] >= kWindowMs;  // the oldest left the window
}

void RateLimit::record(int64_t now_ms) {
  if (count_ < kMax) {
    sent_[static_cast<size_t>((head_ + count_) % kMax)] = now_ms;
    ++count_;
  } else {
    sent_[static_cast<size_t>(head_)] = now_ms;  // replaces the oldest
    head_ = (head_ + 1) % kMax;
  }
}

bool RateLimit::admit(int64_t now_ms, const Message& m) {
  // Folded events go out first, as "more": a new one waits behind them.
  if (folded_ == 0 && room(now_ms)) {
    record(now_ms);
    return true;
  }
  if (folded_ == 0 || m.level > folded_level_) folded_level_ = m.level;
  ++folded_;
  ++total_;
  newest_ = m;
  return false;
}

bool RateLimit::take_more(int64_t now_ms, const char* utc, Message& out) {
  if (folded_ == 0 || !room(now_ms)) return false;
  // One folded event goes out as itself; more as "N more events".
  out = folded_ == 1 ? newest_ : more_message(now_ms, utc, folded_, folded_level_, newest_);
  record(now_ms);
  folded_ = 0;
  folded_level_ = EventLevel::info;
  return true;
}

void RateLimit::reset() {
  count_ = 0;
  head_ = 0;
  folded_ = 0;
  folded_level_ = EventLevel::info;
}

// ---- Queue -----------------------------------------------------------------------------------

const char* test_state_name(TestState s) {
  switch (s) {
    case TestState::none: return "none";
    case TestState::waiting: return "waiting";
    case TestState::delivered: return "delivered";
    case TestState::failed: return "failed";
  }
  return "none";
}

void Queue::drop(Entry& e, size_t c) {
  e.ch[c].pending = false;
  e.ch[c].in_flight = false;
  if (e.test) {
    test_[c] = TestState::failed;
    return;  // a test reports its own result
  }
  ++dropped_[c];
  ++unreported_[c];
}

void Queue::release_if_done(Entry& e) {
  for (const Try& t : e.ch) {
    if (t.pending) return;
  }
  e.used = false;
}

bool Queue::insert(int64_t now_ms, const Message& m, uint8_t mask, bool test) {
  mask &= static_cast<uint8_t>((1u << kChannels) - 1);
  if (mask == 0) return false;
  int free_slot = -1;
  for (size_t k = 0; k < kCapacity; ++k) {
    if (!entries_[k].used) {
      free_slot = static_cast<int>(k);
      break;
    }
  }
  if (free_slot < 0) {
    // Full: the oldest message of the lowest level makes room, unless the new one is lower.
    int victim = -1;
    for (size_t k = 0; k < kCapacity; ++k) {
      const Entry& e = entries_[k];
      bool flying = false;
      for (const Try& t : e.ch) flying = flying || t.in_flight;
      if (flying) continue;
      if (victim < 0) {
        victim = static_cast<int>(k);
        continue;
      }
      const Entry& v = entries_[static_cast<size_t>(victim)];
      if (e.msg.level < v.msg.level || (e.msg.level == v.msg.level && e.seq < v.seq)) {
        victim = static_cast<int>(k);
      }
    }
    if (victim < 0 || (!test && m.level < entries_[static_cast<size_t>(victim)].msg.level)) {
      for (size_t c = 0; c < kChannels; ++c) {
        if (mask & (1u << c)) {
          if (test) {
            test_[c] = TestState::failed;
          } else {
            ++dropped_[c];
            ++unreported_[c];
          }
        }
      }
      return false;
    }
    Entry& v = entries_[static_cast<size_t>(victim)];
    for (size_t c = 0; c < kChannels; ++c) {
      if (v.ch[c].pending) drop(v, c);
    }
    v.used = false;
    free_slot = victim;
  }
  Entry& e = entries_[static_cast<size_t>(free_slot)];
  e = Entry{};
  e.used = true;
  e.test = test;
  e.seq = next_seq_++;
  e.created_ms = now_ms;
  e.msg = m;
  for (size_t c = 0; c < kChannels; ++c) {
    if (mask & (1u << c)) {
      e.ch[c].pending = true;
      e.ch[c].next_ms = now_ms;
      if (test) test_[c] = TestState::waiting;
    }
  }
  return true;
}

bool Queue::push(int64_t now_ms, const Message& m, uint8_t mask) {
  return insert(now_ms, m, mask, false);
}

bool Queue::push_test(int64_t now_ms, const Message& m, uint8_t mask) {
  return insert(now_ms, m, mask, true);
}

int Queue::candidate(Channel ch) const {
  const size_t c = static_cast<size_t>(ch);
  int best = -1;
  int best_test = -1;
  for (size_t k = 0; k < kCapacity; ++k) {
    const Entry& e = entries_[k];
    if (!e.used || !e.ch[c].pending) continue;
    if (e.ch[c].in_flight) return -1;  // one at a time per channel
    if (e.test) {
      if (best_test < 0 || e.seq < entries_[static_cast<size_t>(best_test)].seq) {
        best_test = static_cast<int>(k);
      }
    } else if (best < 0 || e.seq < entries_[static_cast<size_t>(best)].seq) {
      best = static_cast<int>(k);
    }
  }
  return best_test >= 0 ? best_test : best;  // a test goes first
}

void Queue::expire(int64_t now_ms) {
  for (Entry& e : entries_) {
    if (!e.used) continue;
    const int64_t max_age = e.test ? kTestMaxAgeMs : kMaxAgeMs;
    if (now_ms - e.created_ms < max_age) continue;
    for (size_t c = 0; c < kChannels; ++c) {
      if (e.ch[c].pending && !e.ch[c].in_flight) drop(e, c);
    }
    release_if_done(e);
  }
}

bool Queue::take(int64_t now_ms, Job& job) {
  expire(now_ms);
  int best = -1;
  size_t best_c = 0;
  for (size_t c = 0; c < kChannels; ++c) {
    const int k = candidate(static_cast<Channel>(c));
    if (k < 0) continue;
    const Entry& e = entries_[static_cast<size_t>(k)];
    if (e.ch[c].next_ms > now_ms) continue;
    // A test goes before everything else; then the earliest due, then the oldest.
    if (best >= 0 && entries_[static_cast<size_t>(best)].test != e.test) {
      if (e.test) {
        best = k;
        best_c = c;
      }
      continue;
    }
    if (best < 0) {
      best = k;
      best_c = c;
      continue;
    }
    const Entry& b = entries_[static_cast<size_t>(best)];
    if (e.ch[c].next_ms < b.ch[best_c].next_ms ||
        (e.ch[c].next_ms == b.ch[best_c].next_ms && e.seq < b.seq)) {
      best = k;
      best_c = c;
    }
  }
  if (best < 0) return false;
  Entry& e = entries_[static_cast<size_t>(best)];
  e.ch[best_c].in_flight = true;
  job.slot = static_cast<uint8_t>(best);
  job.channel = static_cast<Channel>(best_c);
  job.seq = e.seq;
  job.dropped_before = e.test ? 0 : unreported_[best_c];
  return true;
}

Outcome Queue::done(int64_t now_ms, const Job& job, bool ok) {
  const size_t c = static_cast<size_t>(job.channel);
  if (job.slot >= kCapacity || c >= kChannels) return Outcome::stale;
  Entry& e = entries_[job.slot];
  if (!e.used || e.seq != job.seq || !e.ch[c].in_flight) return Outcome::stale;
  Try& t = e.ch[c];
  t.in_flight = false;
  Outcome out;
  if (ok) {
    t.pending = false;
    if (e.test) {
      test_[c] = TestState::delivered;
    } else {
      ++sent_[c];
      unreported_[c] -= job.dropped_before <= unreported_[c] ? job.dropped_before : unreported_[c];
    }
    out = Outcome::delivered;
  } else if (e.test) {
    t.pending = false;
    test_[c] = TestState::failed;
    out = Outcome::test_failed;
  } else {
    if (t.attempts < 255) ++t.attempts;
    const size_t step = t.attempts <= 3 ? t.attempts - 1u : 2u;
    const int64_t next = now_ms + kBackoffMs[step];
    if (next - e.created_ms > kMaxAgeMs) {
      drop(e, c);
      out = Outcome::dropped;
    } else {
      t.next_ms = next;
      out = Outcome::retry;
    }
  }
  release_if_done(e);
  return out;
}

void Queue::lost(Channel ch, uint32_t n) {
  const size_t c = static_cast<size_t>(ch);
  if (c >= kChannels || n == 0) return;
  dropped_[c] += n;
  unreported_[c] += n;
}

void Queue::cancel(Channel ch) {
  const size_t c = static_cast<size_t>(ch);
  for (Entry& e : entries_) {
    if (!e.used || !e.ch[c].pending) continue;
    e.ch[c].pending = false;  // an in-flight one is forgotten too; its done() is then ignored
    e.ch[c].in_flight = false;
    if (e.test) test_[c] = TestState::none;
    release_if_done(e);
  }
  unreported_[c] = 0;
}

int64_t Queue::next_due_ms(int64_t now_ms) const {
  int64_t next = INT64_MAX;
  for (size_t c = 0; c < kChannels; ++c) {
    const int k = candidate(static_cast<Channel>(c));
    if (k < 0) continue;
    const int64_t t = entries_[static_cast<size_t>(k)].ch[c].next_ms;
    if (t < next) next = t;
  }
  return next < now_ms ? now_ms : next;
}

Counts Queue::counts(Channel ch) const {
  const size_t c = static_cast<size_t>(ch);
  Counts n;
  n.sent = sent_[c];
  n.dropped = dropped_[c];
  for (const Entry& e : entries_) {
    if (e.used && !e.test && e.ch[c].pending) ++n.waiting;
  }
  return n;
}

size_t Queue::used() const {
  size_t n = 0;
  for (const Entry& e : entries_) n += e.used ? 1 : 0;
  return n;
}

// ---- Notifier --------------------------------------------------------------------------------

void Notifier::set_channel(Channel c, bool on) {
  const size_t k = static_cast<size_t>(c);
  if (on_[k] && !on) {
    queue_.cancel(c);
    rate_[k].reset();
  }
  on_[k] = on;
}

void Notifier::on_event(int64_t now_ms, const Event& e, const char* utc) {
  if (!filter_.wants(e.name.data(), e.level)) return;
  const Message m = event_message(e, utc);
  uint8_t mask = 0;
  for (size_t c = 0; c < kChannels; ++c) {
    if (on_[c] && rate_[c].admit(now_ms, m)) mask |= static_cast<uint8_t>(1u << c);
  }
  if (mask != 0) queue_.push(now_ms, m, mask);
}

void Notifier::poll(int64_t now_ms, const char* utc_now) {
  for (size_t c = 0; c < kChannels; ++c) {
    if (!on_[c]) continue;
    Message more;
    if (rate_[c].take_more(now_ms, utc_now, more)) {
      queue_.push(now_ms, more, static_cast<uint8_t>(1u << c));
    }
  }
}

uint8_t Notifier::test(int64_t now_ms, const char* utc_now) {
  uint8_t mask = 0;
  for (size_t c = 0; c < kChannels; ++c) {
    if (on_[c]) mask |= static_cast<uint8_t>(1u << c);
  }
  if (mask != 0) queue_.push_test(now_ms, test_message(now_ms, utc_now), mask);
  return mask;
}

int64_t Notifier::next_due_ms(int64_t now_ms) const {
  int64_t next = queue_.next_due_ms(now_ms);
  for (size_t c = 0; c < kChannels; ++c) {
    // Folded events: the window has room again 60 s after its oldest entry; poll() once a
    // second covers it, so "within a second" is enough here.
    if (on_[c] && rate_[c].waiting() > 0 && now_ms + 1000 < next) next = now_ms + 1000;
  }
  return next;
}

// ---- Requests --------------------------------------------------------------------------------

bool Request::add_header(const char* name, const char* value) {
  if (header_count >= headers.size() || name == nullptr || value == nullptr) return false;
  if (std::strlen(name) >= headers[0].name.size() || std::strlen(value) >= headers[0].value.size()) {
    return false;
  }
  set_text(headers[header_count].name, name);
  set_text(headers[header_count].value, value);
  ++header_count;
  return true;
}

const char* Request::header(const char* name) const {
  for (size_t k = 0; k < header_count; ++k) {
    if (std::strcmp(headers[k].name.data(), name) == 0) return headers[k].value.data();
  }
  return nullptr;
}

bool header_text(const char* text, char* out, size_t size) {
  if (out == nullptr || size == 0) return false;
  out[0] = '\0';
  if (text == nullptr) text = "";
  const size_t n = std::strlen(text);
  bool plain = std::strstr(text, "=?") == nullptr;
  for (size_t k = 0; k < n && plain; ++k) {
    const unsigned char u = static_cast<unsigned char>(text[k]);
    if (u < 0x20 || u >= 0x7F) plain = false;
  }
  if (plain) {
    if (n + 1 > size) return false;
    std::memcpy(out, text, n + 1);
    return true;
  }
  // =?UTF-8?B?<base64>?= of the text with control characters as spaces.
  static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  const size_t need = 10 + 4 * ((n + 2) / 3) + 2 + 1;
  if (need > size) return false;
  size_t len = 0;
  std::memcpy(out, "=?UTF-8?B?", 10);
  len = 10;
  auto byte = [text](size_t k) -> uint32_t {
    const unsigned char u = static_cast<unsigned char>(text[k]);
    return (u < 0x20 || u == 0x7F) ? 0x20u : u;
  };
  for (size_t k = 0; k < n; k += 3) {
    const uint32_t b0 = byte(k);
    const uint32_t b1 = k + 1 < n ? byte(k + 1) : 0;
    const uint32_t b2 = k + 2 < n ? byte(k + 2) : 0;
    const uint32_t v = (b0 << 16) | (b1 << 8) | b2;
    out[len++] = kB64[(v >> 18) & 63];
    out[len++] = kB64[(v >> 12) & 63];
    out[len++] = k + 1 < n ? kB64[(v >> 6) & 63] : '=';
    out[len++] = k + 2 < n ? kB64[v & 63] : '=';
  }
  out[len++] = '?';
  out[len++] = '=';
  out[len] = '\0';
  return true;
}

bool check_ntfy_server_private(const char* server, char* err, size_t err_size) {
  if (err != nullptr && err_size > 0) err[0] = '\0';
  if (server != nullptr && std::strchr(server, '@') != nullptr) {
    say(err, err_size, "The ntfy server address may not hold a user name or password (an @): it is shown without the admin PIN. Put the credential in the access token.");
    return false;
  }
  return true;
}

bool check_ntfy(const NtfyConfig& c, char* err, size_t err_size) {
  if (err != nullptr && err_size > 0) err[0] = '\0';
  if (!http_url(c.server, 190, true)) {
    say(err, err_size,
        "The ntfy server must be an http:// or https:// address of at most 190 characters, "
        "without spaces, ? or #.");
    return false;
  }
  if (!check_ntfy_server_private(c.server, err, err_size)) return false;
  if (empty(c.topic)) {
    say(err, err_size, "The ntfy topic is missing.");
    return false;
  }
  size_t n = 0;
  for (; c.topic[n] != '\0'; ++n) {
    const char ch = c.topic[n];
    if (n >= 64 || !((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                     (ch >= '0' && ch <= '9') || ch == '_' || ch == '-')) {
      say(err, err_size,
          "The ntfy topic may have at most 64 letters, digits, - and _ (as ntfy allows).");
      return false;
    }
  }
  if (!empty(c.token) && !visible_ascii(c.token, 128)) {
    say(err, err_size, "The ntfy access token must be plain text without spaces, at most 128 characters.");
    return false;
  }
  return true;
}

namespace {

void dropped_note(TextBuf& t, uint32_t dropped_before) {
  if (dropped_before == 0) return;
  t.s("\n\n(").i(dropped_before);
  t.s(dropped_before == 1 ? " earlier message" : " earlier messages");
  t.s(" could not be delivered and ").s(dropped_before == 1 ? "was" : "were").s(" dropped.)");
}

}  // namespace

bool ntfy_request(const NtfyConfig& c, const Sender& s, const Message& m, uint32_t dropped_before,
                  Request& out) {
  out = Request{};
  if (!check_ntfy(c, nullptr, 0)) return false;
  {
    size_t n = std::strlen(c.server);
    while (n > 0 && c.server[n - 1] == '/') --n;
    if (n + 1 + std::strlen(c.topic) > kUrlMax) return false;
    std::memcpy(out.url.data(), c.server, n);
    out.url[n] = '/';
    std::memcpy(out.url.data() + n + 1, c.topic, std::strlen(c.topic) + 1);
  }
  // The title: "<device name>: <title>", at most 120 bytes before the encoding.
  char title[121];
  {
    TextBuf t(title, sizeof title);
    if (!empty(s.device_name)) t.s(s.device_name).s(": ");
    t.s(m.title.data());
  }
  char value[sizeof(Header::value)];
  if (!header_text(title, value, sizeof value)) return false;
  out.add_header("X-Title", value);
  out.add_header("X-Priority", priority_name(m.level));
  tags(m, value, sizeof value);
  out.add_header("X-Tags", value);
  if (http_url(s.ui_url, sizeof(Header::value) - 1, false)) out.add_header("X-Click", s.ui_url);
  if (!empty(c.token)) {
    TextBuf t(value, sizeof value);
    t.s("Bearer ").s(c.token);
    out.add_header("Authorization", value);
  }
  out.add_header("Content-Type", "text/plain; charset=utf-8");
  TextBuf b(out.body.data(), out.body.size());
  b.s(m.text.data());
  dropped_note(b, dropped_before);
  out.body_len = b.length();
  return true;
}

bool check_webhook(const WebhookConfig& c, char* err, size_t err_size) {
  if (err != nullptr && err_size > 0) err[0] = '\0';
  if (!http_url(c.url, kUrlMax, false)) {
    say(err, err_size,
        "The webhook must be an http:// or https:// address of at most 255 characters, without "
        "spaces.");
    return false;
  }
  if (!empty(c.secret) && std::strlen(c.secret) > 128) {
    say(err, err_size, "The webhook secret may have at most 128 characters.");
    return false;
  }
  return true;
}

size_t webhook_body(const Sender& s, const Message& m, uint32_t dropped_before, char* out,
                    size_t size) {
  JsonWriter w(out, size);
  w.begin_object();
  w.str("device", empty(s.device_name) ? nullptr : s.device_name);
  w.str("device_id", empty(s.device_id) ? nullptr : s.device_id);
  w.str("url", http_url(s.ui_url, kUrlMax, false) ? s.ui_url : nullptr);
  w.str("kind", m.kind == MessageKind::event ? "event" : m.kind == MessageKind::more ? "more" : "test");
  if (m.kind == MessageKind::event) {
    w.uinteger("id", m.event_id);
  } else {
    w.null("id");
  }
  w.integer("t_ms", m.t_ms);
  w.str("utc", m.utc[0] != '\0' ? m.utc.data() : nullptr);
  w.str("level", event_level_name(m.level));
  w.str("name", m.name.data());
  w.str("title", m.title.data());
  w.str("text", m.text.data());
  w.uinteger("count", m.count);
  w.uinteger("dropped", dropped_before);
  w.end();
  if (!w.ok()) {
    if (out != nullptr && size > 0) out[0] = '\0';
    return 0;
  }
  return w.length();
}

bool webhook_signature(const char* secret, const char* body, size_t len, char* out, size_t size) {
  if (out == nullptr || size < 7 + 2 * kSha256Size + 1 || secret == nullptr) {
    if (out != nullptr && size > 0) out[0] = '\0';
    return false;
  }
  uint8_t mac[kSha256Size];
  hmac_sha256(secret, std::strlen(secret), body, len, mac);
  std::memcpy(out, "sha256=", 7);
  return to_hex(mac, sizeof mac, out + 7, size - 7);
}

bool webhook_request(const WebhookConfig& c, const Sender& s, const Message& m,
                     uint32_t dropped_before, Request& out) {
  out = Request{};
  if (!check_webhook(c, nullptr, 0)) return false;
  set_text(out.url, c.url);
  out.body_len = webhook_body(s, m, dropped_before, out.body.data(), out.body.size());
  if (out.body_len == 0) return false;
  out.add_header("Content-Type", "application/json");
  out.add_header("X-RD6024-Event", m.name.data());
  if (!empty(c.secret)) {
    char sig[7 + 2 * kSha256Size + 1];
    if (!webhook_signature(c.secret, out.body.data(), out.body_len, sig, sizeof sig)) return false;
    out.add_header("X-RD6024-Signature", sig);
  }
  return true;
}

}  // namespace rdc::notify
