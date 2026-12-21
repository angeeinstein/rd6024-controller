// Commands from MQTT (docs/spec/mqtt-notify.md "Commands"): an incoming message on
// <root>/set/... becomes a typed request, or a refusal with a sentence.
//
//   set/output        "ON" or "OFF" (exactly; Home Assistant's switch sends these)
//   set/v_set         a number in V, JSON syntax ("12.5"), 0 or more
//   set/i_set         a number in A, the same
//   set/stop          any payload, even an empty one: STOP always works
//   set/stop_release  "PRESS" (Home Assistant's button sends this)
//
// The rules:
//   - With commands off, only "output OFF" and "stop" are accepted: both only make the supply
//     safer.
//   - A retained message (the broker hands out a stored one when the controller subscribes) is
//     refused unless it is one of those two: a stored "ON" must never switch the output on at
//     the next connect.
//   - Numbers are strict: JSON number syntax, nothing before or after, at most 24 characters,
//     finite and not negative. "12,5", "12V", " 12", "nan", "inf", "1e999" are refused.
//
// An accepted request still goes through the guard exactly as the web UI's requests do: as
// Source::manual (an MQTT client is one more screen of manual control; Source::remote is
// benchlink's, which takes ownership of the output). to_setpoints() gives the request for
// Guard::check(); the firmware calls the same path as POST /api/output, so "output OFF" also ends
// a charge or a run that owns the output, as it does from the web UI.
//
// Pure: no heap, no I/O.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "guard.h"

namespace rdc::mqtt {

enum class CommandKind : uint8_t { output_on, output_off, v_set, i_set, stop, stop_release };
const char* command_name(CommandKind k);  // "output ON", "output OFF", "v_set", ...

enum class CommandStatus : uint8_t {
  accepted,  // `command` holds the request
  refused,   // a sentence in `message`; the firmware raises mqtt_command_refused
  not_ours,  // not under <root>/set/: ignored without a word
};

struct Command {
  CommandKind kind = CommandKind::stop;
  float value = 0;  // v_set and i_set only
};

struct CommandResult {
  CommandStatus status = CommandStatus::not_ours;
  Command command;
  std::array<char, 160> message{};  // the refusal, empty otherwise

  bool ok() const { return status == CommandStatus::accepted; }
  const char* text() const { return message.data(); }
};

// The longest payload looked at; longer ones are refused (stop is accepted whatever its payload).
constexpr size_t kCommandPayloadMax = 24;

// `topic` (topic_len bytes) and `payload` (len bytes) need not end in 0. `root` is the topic root
// in force. `commands_on` is the owner's setting (off by default).
CommandResult parse_command(const char* root, const char* topic, size_t topic_len,
                            const void* payload, size_t len, bool retained, bool commands_on);

// A command that waited too long before it could run (the firmware's queue, a busy task) is not
// run late: output ON, v_set, i_set and stop_release older than kCommandMaxAgeMs are refused with
// a sentence. output OFF and STOP always run, however old (they only make the supply safer).
// `age_ms` is the time from arrival to now. An accepted result that is not too old, and every
// other result, comes back unchanged.
constexpr int64_t kCommandMaxAgeMs = 2000;
CommandResult check_age(const CommandResult& r, int64_t age_ms);

// A command that arrived before a STOP (from any source) but runs after it is not run: STOP runs at
// once, so a release or an output ON that waited in the queue must never undo it. output OFF and
// STOP still run. `stopped_since` is true when a STOP happened between the command's arrival and
// now (the firmware compares a STOP counter taken at arrival with the one now). An accepted result
// with no STOP since, and every other result, comes back unchanged.
CommandResult check_stop_order(const CommandResult& r, bool stopped_since);

// The guard request for output on/off, v_set and i_set; stop and stop_release give an empty one
// (they are Guard::stop() and release_stop(), not setpoints).
Setpoints to_setpoints(const Command& c);

}  // namespace rdc::mqtt
