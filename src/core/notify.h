// Notifications (docs/spec/mqtt-notify.md "Notifications"): which events go out, the message for
// each channel, the rate limit, the delivery queue, and the HTTP requests for ntfy and webhooks.
//
// The firmware's part is thin: on each new event it calls Notifier::on_event(); its sending task
// loops
//     notifier.poll(now, utc_now);                       // "N more events" messages that are due
//     if (notifier.queue().take(now, job)) {
//       build the Request with ntfy_request() or webhook_request(), send it (HTTP, in that task),
//       notifier.queue().done(now, job, ok);
//     } else wait until queue().next_due_ms(now) or a new message
// Nothing here waits, sends or reads a clock: every call is bounded work on fixed memory, so it
// never blocks the psu task, STOP or the web server.
//
// Channels: ntfy and webhook. The MQTT <root>/event topic carries every event unfiltered and is
// not handled here (mqtt_payloads.h).
//
// Pure: no heap, no I/O.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "events.h"

namespace rdc::notify {

enum class Channel : uint8_t { ntfy, webhook };
constexpr size_t kChannels = 2;
const char* channel_name(Channel c);  // "ntfy", "webhook"
constexpr uint8_t bit(Channel c) { return static_cast<uint8_t>(1u << static_cast<unsigned>(c)); }

// ---- The events the controller raises ----------------------------------------------------------
struct KnownEvent {
  const char* name;
  EventLevel level;   // the usual level (some events have two: the higher is listed)
  bool default_on;    // on the default list
  const char* title;  // the notification's title: "Charge done"
  const char* tag;    // an ntfy emoji tag instead of the level's, or nullptr
};
size_t known_event_count();
const KnownEvent& known_event(size_t k);
const KnownEvent* find_known_event(const char* name);

// On by default: the default list (charge_done, ..., every *_off_unconfirmed) and every event of
// level alarm, also one not in the table.
bool default_on(const char* name, EventLevel level);

// An event name: 1..31 lowercase letters, digits or '_'.
bool event_name_ok(const char* name);

// ---- Which events are sent ---------------------------------------------------------------------
// The default rule plus the owner's per-event choices.
class Filter {
 public:
  static constexpr size_t kMaxOverrides = 64;

  bool wants(const char* name, EventLevel level) const;
  // The owner's choice for one event. False when the name is not valid or the table is full.
  bool set(const char* name, bool on);
  void reset(const char* name);  // back to the default
  void reset_all() { count_ = 0; }
  std::optional<bool> choice(const char* name) const;
  size_t choice_count() const { return count_; }

  // The choices as text, for NVS: "+write_failed,-stop" ("" when none). Returns the length, or 0
  // when it did not fit (out then holds an empty string; with no choices 0 is also the length).
  size_t to_text(char* out, size_t size) const;
  // Reads that text back (all or nothing). False and a sentence in err on a bad entry.
  bool from_text(const char* text, char* err, size_t err_size);

 private:
  struct Choice {
    std::array<char, 32> name{};
    bool on = false;
  };
  int index_of(const char* name) const;
  std::array<Choice, kMaxOverrides> choices_{};
  size_t count_ = 0;
};

// ---- A message -------------------------------------------------------------------------------
enum class MessageKind : uint8_t { event, more, test };

struct Message {
  MessageKind kind = MessageKind::event;
  EventLevel level = EventLevel::info;
  uint32_t event_id = 0;  // the event's id; 0 for "more" and test (null in the webhook body)
  int64_t t_ms = 0;
  uint32_t count = 1;     // the events it stands for: 1, N for "more", 0 for a test
  std::array<char, 25> utc{};    // "" when the clock was not set
  std::array<char, 32> name{};   // the event's name, "more_events", "test"
  std::array<char, 64> title{};  // "Charge done" (the device name is added per channel)
  std::array<char, 256> text{};
};

Message event_message(const Event& e, const char* utc);
// "…and 7 more events within a minute. The newest: <text>" at the highest level folded.
Message more_message(int64_t now_ms, const char* utc, uint32_t count, EventLevel level,
                     const Message& newest);
Message test_message(int64_t now_ms, const char* utc);

// ntfy's priority: alarm "high", warning "default", info "low".
const char* priority_name(EventLevel level);
// ntfy tags: an emoji short code (the event's own, else the level's: "rotating_light",
// "warning", "information_source") and the event name: "rotating_light,protection_tripped".
size_t tags(const Message& m, char* out, size_t size);

// ---- The rate limit, per channel ---------------------------------------------------------------
// At most kMax messages in any kWindowMs. Events beyond are folded: counted, the highest level and
// the newest kept, and sent as one "N more events" message as soon as the window has room.
class RateLimit {
 public:
  static constexpr int kMax = 6;
  static constexpr int64_t kWindowMs = 60000;

  // True: send it (it counts in the window). False: folded.
  bool admit(int64_t now_ms, const Message& m);
  // The "N more events" message, when events were folded and the window has room; it counts in
  // the window. A single folded event goes out as itself.
  bool take_more(int64_t now_ms, const char* utc, Message& out);
  uint32_t waiting() const { return folded_; }        // folded, not yet sent as "more"
  uint32_t folded_total() const { return total_; }    // every event folded since boot
  void reset();

 private:
  bool room(int64_t now_ms) const;
  void record(int64_t now_ms);

  std::array<int64_t, kMax> sent_{};
  int count_ = 0;  // entries in sent_ (oldest at head_)
  int head_ = 0;
  uint32_t folded_ = 0;
  uint32_t total_ = 0;
  EventLevel folded_level_ = EventLevel::info;
  Message newest_;
};

// ---- The delivery queue ----------------------------------------------------------------------
enum class Outcome : uint8_t {
  delivered,
  retry,        // failed; tried again later (next_due_ms)
  dropped,      // failed, and the next try would be more than 10 min after it was queued
  test_failed,  // a test is tried once
  stale,        // the job is no longer in the queue (its channel was turned off meanwhile): the
                // result means nothing; no error is recorded for it
};
enum class TestState : uint8_t { none, waiting, delivered, failed };
const char* test_state_name(TestState s);  // "none", "waiting", "delivered", "failed"

struct Counts {
  uint32_t sent = 0;     // delivered since boot
  uint32_t waiting = 0;  // in the queue now
  uint32_t dropped = 0;  // given up or pushed out since boot
};

struct Job {
  uint8_t slot = 0;
  Channel channel = Channel::ntfy;
  uint32_t seq = 0;            // which message the slot held when taken
  uint32_t dropped_before = 0; // drops not yet reported on this channel: the request mentions them
};

class Queue {
 public:
  static constexpr size_t kCapacity = 16;
  static constexpr int64_t kMaxAgeMs = 600000;  // 10 min
  // The wait after the 1st, 2nd, 3rd failure; then the last one again.
  static constexpr int64_t kBackoffMs[3] = {2000, 10000, 60000};
  static constexpr int64_t kTestMaxAgeMs = 30000;  // a test not sent within 30 s failed

  // Queues `m` for the channels in `mask`. Never blocks. When the queue is full, the oldest
  // message of the lowest level makes room, unless the new one is lower still (then the new one
  // is dropped); either way the drop is counted. Returns false when `m` itself was dropped.
  bool push(int64_t now_ms, const Message& m, uint8_t mask);
  // A test message for the channels in `mask`: tried once, before anything else waiting.
  bool push_test(int64_t now_ms, const Message& m, uint8_t mask);

  // The next message to send now, oldest first per channel (a channel's later messages wait for
  // its first one, so they arrive in order); one at a time per channel. False when none is due.
  bool take(int64_t now_ms, Job& job);
  const Message& message(const Job& job) const { return entries_[job.slot].msg; }
  // The result of sending `job`.
  Outcome done(int64_t now_ms, const Job& job, bool ok);

  // Drops what waited too long (take() does it too; call it before reading counts()).
  void expire(int64_t now_ms);
  // A channel was turned off: its waiting messages go (not counted as dropped).
  void cancel(Channel c);
  // `n` events never reached the queue for this channel (the firmware's event ring moved on before
  // they were read): counted as dropped, and the next delivered message says so.
  void lost(Channel c, uint32_t n);
  // When take() may next return a job (now if one is due); INT64_MAX when nothing waits.
  int64_t next_due_ms(int64_t now_ms) const;

  Counts counts(Channel c) const;
  uint32_t unreported_drops(Channel c) const { return unreported_[static_cast<size_t>(c)]; }
  TestState test_state(Channel c) const { return test_[static_cast<size_t>(c)]; }
  size_t used() const;

 private:
  struct Try {
    bool pending = false;
    bool in_flight = false;
    uint8_t attempts = 0;
    int64_t next_ms = 0;
  };
  struct Entry {
    bool used = false;
    bool test = false;
    uint32_t seq = 0;
    int64_t created_ms = 0;
    Message msg;
    std::array<Try, kChannels> ch{};
  };

  bool insert(int64_t now_ms, const Message& m, uint8_t mask, bool test);
  int candidate(Channel c) const;  // the slot this channel would send next, -1 for none
  void drop(Entry& e, size_t c);   // counted
  void release_if_done(Entry& e);

  std::array<Entry, kCapacity> entries_{};
  uint32_t next_seq_ = 1;
  std::array<uint32_t, kChannels> sent_{};
  std::array<uint32_t, kChannels> dropped_{};
  std::array<uint32_t, kChannels> unreported_{};
  std::array<TestState, kChannels> test_{};
};

// ---- The whole: filter, rate limits, queue ------------------------------------------------------
class Notifier {
 public:
  // A channel is used only while on (configured and switched on). Turning it off cancels what
  // waits for it.
  void set_channel(Channel c, bool on);
  bool channel_on(Channel c) const { return on_[static_cast<size_t>(c)]; }

  Filter& filter() { return filter_; }
  const Filter& filter() const { return filter_; }
  Queue& queue() { return queue_; }
  const Queue& queue() const { return queue_; }
  const RateLimit& rate(Channel c) const { return rate_[static_cast<size_t>(c)]; }

  // A new event: the filter, then each channel's rate limit, then the queue. Never blocks.
  void on_event(int64_t now_ms, const Event& e, const char* utc);
  // The "N more events" messages that are due. Call it about once a second.
  void poll(int64_t now_ms, const char* utc_now);
  // The test button: one test message on every channel that is on (the filter and the rate limit
  // do not apply). Returns the channels it went to.
  uint8_t test(int64_t now_ms, const char* utc_now);
  // When poll() or take() may have something to do (for the sending task's wait).
  int64_t next_due_ms(int64_t now_ms) const;

 private:
  Filter filter_;
  std::array<RateLimit, kChannels> rate_{};
  Queue queue_;
  std::array<bool, kChannels> on_{};
};

// ---- HTTP requests ---------------------------------------------------------------------------
constexpr size_t kUrlMax = 255;

struct Header {
  std::array<char, 32> name{};
  std::array<char, 272> value{};
};

struct Request {
  std::array<char, kUrlMax + 1> url{};
  std::array<Header, 6> headers{};
  size_t header_count = 0;
  std::array<char, 3072> body{};  // the longest webhook body, every byte escaped, fits
  size_t body_len = 0;

  bool add_header(const char* name, const char* value);
  const char* header(const char* name) const;  // the value, or nullptr
};

// The device as the messages name it.
struct Sender {
  const char* device_name = nullptr;  // "RD6024 (1a2b3c)"
  const char* device_id = nullptr;    // "1a2b3c"
  const char* ui_url = nullptr;       // "http://192.168.1.50/", or nullptr
};

struct NtfyConfig {
  const char* server = "https://ntfy.sh";  // http(s)://host[:port][/path], no query
  const char* topic = nullptr;             // 1..64 of A-Z a-z 0-9 _ -
  const char* token = nullptr;             // an access token, or nullptr / ""
};
// The owner's settings. False and a sentence in err when they cannot work.
bool check_ntfy(const NtfyConfig& c, char* err, size_t err_size);
// The server address alone, checked whether or not the channel is on: no '@' (a user name or
// password in it would be readable without admin; the access token is for that). False and a
// sentence in err.
bool check_ntfy_server_private(const char* server, char* err, size_t err_size);

// POST <server>/<topic>, the text as the body (text/plain; charset=utf-8), and the headers
// X-Title ("<device name>: <title>"; RFC 2047 "=?UTF-8?B?...?=" when it is not plain ASCII),
// X-Priority, X-Tags, X-Click (the UI, when known) and Authorization: Bearer <token> (when set).
// `dropped_before`: drops not yet reported on this channel; the body then ends with a sentence
// about them. False when the config is not valid.
bool ntfy_request(const NtfyConfig& c, const Sender& s, const Message& m, uint32_t dropped_before,
                  Request& out);

struct WebhookConfig {
  const char* url = nullptr;     // http(s)://...
  const char* secret = nullptr;  // signs the body, or nullptr / ""
};
bool check_webhook(const WebhookConfig& c, char* err, size_t err_size);

// The body: the <event> JSON plus the device, the UI link, the title and the counts:
// {"device":"RD6024 (1a2b3c)","device_id":"1a2b3c","url":"http://192.168.1.50/","kind":"event",
//  "id":17,"t_ms":1000,"utc":null,"level":"alarm","name":"protection_tripped",
//  "title":"Protection tripped","text":"...","count":1,"dropped":0}
size_t webhook_body(const Sender& s, const Message& m, uint32_t dropped_before, char* out,
                    size_t size);
// "sha256=<64 lowercase hex digits>": HMAC-SHA256 of the body with the secret as key.
bool webhook_signature(const char* secret, const char* body, size_t len, char* out, size_t size);
// POST <url> with the body, Content-Type: application/json, X-RD6024-Event: <name> and, with a
// secret, X-RD6024-Signature.
bool webhook_request(const WebhookConfig& c, const Sender& s, const Message& m,
                     uint32_t dropped_before, Request& out);

// RFC 2047 "B" encoding of UTF-8 text for a header ("=?UTF-8?B?...?="), or the text itself when
// it is printable ASCII. Control characters become spaces. Returns false when it did not fit.
bool header_text(const char* text, char* out, size_t size);

}  // namespace rdc::notify
