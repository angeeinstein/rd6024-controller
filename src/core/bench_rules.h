// The rules of the Benchlink connection that need no network (docs/spec/benchlink.md): the checks of
// its settings, and what happens to the output while Benchlink is away.
//
// Pure: no heap, no I/O; time is passed in.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

#include "rd_models.h"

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

// A pairing code as it is shown or typed ("1234 5678", "1234-5678"), as its 8 digits.
constexpr size_t kPairCodeLen = 8;
constexpr size_t kPairLinkMax = 400;
bool parse_pair_code(const char* typed, char out[kPairCodeLen + 1], char* err, size_t err_size);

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

// Carries that rule out: gives the "off", and gives it again until the supply is read back as off. An
// "off" that was only accepted may still get lost on the way to the supply.
class AwayOff {
 public:
  struct Supply {
    bool answers = false;  // the link is ok: the values below are current
    bool local = false;    // Local mode: somebody works at the front panel, and the controller is silent
    bool off = false;      // the output reads off
    bool engine = false;   // a charge or a program owns the output, or is ending
    bool settled = false;  // no write is on its way, and the values were read after the last one
  };
  enum class Act : uint8_t {
    none,
    switch_off,  // give the "off" now
    confirmed,   // it was given and the output reads off now
    alarm,       // due for kRetryMs and still not off; told once per absence
  };
  static constexpr int64_t kRetryMs = 10000;

  void configure(int64_t now_ms, bool enabled, uint32_t off_after_s) { rule_.configure(now_ms, enabled, off_after_s); }
  // Call it every half second or so. In Local mode the time does not count: it starts again after it.
  Act step(int64_t now_ms, bool connected, const Supply& s);

 private:
  AwayRule rule_;
  int64_t due_ms_ = -1;    // since when it is due
  int64_t asked_ms_ = -1;  // the last "off" given
  bool told_ = false;
};

// "Wait until a reading is above, below or steady" (the action wait_until). A reading that is not known
// is no value: it never fulfils anything, and the time it must hold starts again.
class WaitRule {
 public:
  std::optional<float> above, below;  // both: between them
  std::optional<float> within;        // steady: largest minus smallest reading over for_ms
  int64_t for_ms = 0;

  bool step(int64_t now_ms, std::optional<float> v);  // true: fulfilled now

 private:
  static constexpr int64_t kGapMs = 2000;  // nobody looked for longer: what was between is not known
  int64_t since_ms_ = -1, last_ms_ = 0;
  float lo_ = 0, hi_ = 0;
};

// Remembers a tripped protection until it was reset. The supply itself forgets it at the next "output
// off", also at one that was not meant as a reset (docs/spec/benchlink.md: only reset_protection
// releases a trip). When the output reads on again without a trip, a person switched it on at the
// supply or in the web interface: that ends it as well.
class TripLatch {
 public:
  // After each status read; `settled`: it was sent after the last write ended, and none is waiting.
  void on_status(std::optional<Protection> now, std::optional<bool> on, bool settled);
  // A reset was asked for. It counts once a settled read shows the output off and no trip: one that
  // did not get through, or whose cause is still there, leaves the trip in place.
  void reset() { resetting_ = true; }
  Protection latched() const { return latched_; }

 private:
  Protection latched_ = Protection::none;
  bool resetting_ = false;
};

}  // namespace rdc::bench
