// The rules of the Benchlink connection that need no network (docs/spec/benchlink.md): the checks of
// its settings, and what happens to the output while Benchlink is away.
//
// Pure: no heap, no I/O; time is passed in.
#pragma once

#include <cstddef>
#include <cstdint>

namespace rdc::bench {

constexpr size_t kHubMax = 200;     // bytes of the address (without the terminating 0)
constexpr size_t kDeviceMax = 64;   // the hub's own limit for a device ID
constexpr size_t kKeyMax = 128;     // the dashboard's keys have 43 characters

// The address the owner types, into the form that is stored: "wss://host[:port][/path]". What a
// browser shows works too: "https://" becomes "wss://", "http://" becomes "ws://", and an address
// without either gets "wss://". No user name, password or "?..." in it. "ws://" is not encrypted:
// it is meant for a hub on the own network. False and a sentence in err when it cannot work.
bool normalize_hub(const char* typed, char* out, size_t size, char* err, size_t err_size);
// "ws://..." (the key would travel unencrypted).
bool hub_is_plain(const char* hub);

// The device ID from the dashboard: 1..64 of a-z, 0-9, _ and -, starting with a letter or a digit.
bool check_device_id(const char* id, char* err, size_t err_size);
// The device key: 8..kKeyMax visible ASCII characters without spaces.
bool check_key(const char* key, char* err, size_t err_size);

// "Switch the output off when Benchlink has been away for this long": 0 = never (the default), else
// 10 s to 24 h.
constexpr uint32_t kOffAfterMinS = 10;
constexpr uint32_t kOffAfterMaxS = 24 * 3600;
bool check_off_after(uint32_t seconds, char* err, size_t err_size);

// Decides when that moment has come. It counts from the last moment the connection was up, or from
// the start of the controller (or the moment the rule was switched on) while there was none yet.
// Once per absence: an output that a person switches on again while Benchlink is still away stays on.
class AwayRule {
 public:
  // The setting in force (0 = never) and whether Benchlink is switched on. A change starts the time
  // again, so a rule that was just switched on never fires for an absence before it.
  void configure(int64_t now_ms, bool enabled, uint32_t off_after_s);
  // The connection as it is now. True when the output must be switched off now. It stays true on
  // every call until done(), so an "off" that could not be given is given again.
  bool due(int64_t now_ms, bool connected);
  // The "off" was accepted: nothing more until the connection was up again.
  void done() { fired_ = true; }

 private:
  bool on_ = false;
  bool fired_ = false;
  int64_t since_ms_ = 0;
  int64_t after_ms_ = 0;
};

}  // namespace rdc::bench
