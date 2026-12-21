// The MQTT topic tree (docs/spec/mqtt-notify.md "Topics"): the root, its rules, and the topics
// under it.
//
//   <root>/status               online / offline (retained; offline is the last will)
//   <root>/state                the supply's state (retained)
//   <root>/charge               the charge summary (retained)
//   <root>/run                  the program or constant-power summary (retained)
//   <root>/recording            state.recording or null (retained)
//   <root>/event                every event (not retained)
//   <root>/set/output           ON / OFF
//   <root>/set/v_set, set/i_set a number
//   <root>/set/stop             anything (STOP always works)
//   <root>/set/stop_release     PRESS
//
// The default root is "rd6024/<device id>" with the device id in lowercase ("rd6024/1a2b3c"),
// the client id "rd6024-<device id>" (the same as the host name). A root the owner configures
// is checked by check_root(): no wildcards, no leading or trailing /, no empty level, no $ at
// the start, plain visible ASCII, at most kRootMax bytes.
//
// Pure: no heap, no I/O.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace rdc::mqtt {

constexpr size_t kRootMax = 64;      // bytes of a root (without the terminating 0)
constexpr size_t kDeviceIdMax = 16;  // bytes of a device id ("1a2b3c")
// The longest topic under a root: "/set/stop_release" is 17 bytes.
constexpr size_t kTopicMax = kRootMax + 17;
constexpr size_t kTopicBuf = kTopicMax + 1;
constexpr size_t kClientIdMax = 7 + kDeviceIdMax;  // "rd6024-" + id

enum class Topic : uint8_t {
  status,
  state,
  charge,
  run,
  recording,
  event,
  set_output,
  set_v_set,
  set_i_set,
  set_stop,
  set_stop_release,
  set_all,  // "<root>/set/+": the one subscription for every command
};
// The part after "<root>/": "status", "set/output", "set/+", ...
const char* topic_suffix(Topic t);

// A device id: 1..kDeviceIdMax letters, digits, '-' or '_' (Home Assistant's node id allows no
// more). Returns false for anything else.
bool device_id_ok(const char* device_id);

// "rd6024/<device id>" in lowercase into out. False (and an empty string) when the id is not
// valid or out is too small.
bool default_root(const char* device_id, char* out, size_t size);
// "rd6024-<device id>" in lowercase.
bool client_id(const char* device_id, char* out, size_t size);

// Checks a topic root the owner typed. On refusal: false and a sentence in err ("The topic root
// must not contain + or #: they are wildcards."). `what` names it in the sentence ("topic root";
// the Home Assistant discovery prefix uses the same rules).
bool check_root(const char* root, char* err, size_t err_size, const char* what = "topic root");

// "<root>/<suffix>" into out. False (and an empty string) when it does not fit.
bool topic(const char* root, Topic t, char* out, size_t size);

// ---- The broker ------------------------------------------------------------------------------
// The broker address the owner types: "mqtt://host[:port]" (plain, port 1883 by default) or
// "mqtts://host[:port]" (TLS, 8883), a trailing "/" allowed. The host is a name or an IPv4
// address (letters, digits, '.', '-', '_') or an IPv6 address in brackets ("[fd00::1]"). No user
// name or password in the address (they have their own fields), no path, at most kBrokerMax bytes.
constexpr size_t kBrokerMax = 128;
constexpr size_t kBrokerHostMax = 100;
struct Broker {
  bool tls = false;
  std::array<char, kBrokerHostMax + 1> host{};  // without the brackets of an IPv6 address
  uint16_t port = 0;                            // 1883 or 8883 when the address has none
};
// False and a sentence in err when the address cannot work ("The broker address must start with
// mqtt:// ...").
bool parse_broker(const char* url, Broker& out, char* err, size_t err_size);

// The user name and the password: at most kUserMax / kPasswordMax bytes, no control characters
// (both may be empty: no login). False and a sentence otherwise.
constexpr size_t kUserMax = 64;
constexpr size_t kPasswordMax = 64;
bool check_user(const char* user, char* err, size_t err_size);
bool check_password(const char* password, char* err, size_t err_size);

}  // namespace rdc::mqtt
