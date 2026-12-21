// Home Assistant MQTT discovery (docs/spec/mqtt-notify.md "Home Assistant discovery"): the
// config topic and payload of every entity, and the empty payload that removes one.
//
// One config per entity under <prefix>/<component>/rd6024_<device id>/<object>/config (retained),
// all in one device. The firmware walks all entities after connecting, after Home Assistant's
// birth message (<prefix>/status = online), and whenever discovery_digest() changes:
//   for each entity e:
//     wanted(e, options) ? publish(config_topic, config_payload, retain)
//                        : publish(config_topic, "", retain)   // removes it
// With discovery off every config is removed the same way, once.
//
// The keys used, as Home Assistant's MQTT documentation defines them (per-entity discovery,
// no abbreviations, which Home Assistant accepts as well as the short forms):
//   all:            name, unique_id, availability_topic (the default payloads "online" and
//                   "offline" are ours), device {identifiers, name, manufacturer, model,
//                   sw_version, hw_version, configuration_url}, origin {name, sw_version,
//                   support_url}, icon, entity_category ("diagnostic"), qos
//   sensor:         state_topic, value_template, device_class, state_class,
//                   unit_of_measurement, suggested_display_precision, options (enum),
//                   json_attributes_topic
//   binary_sensor:  state_topic, value_template, device_class (payload_on/off: the defaults
//                   "ON"/"OFF")
//   switch:         command_topic, state_topic, value_template, payload_on, payload_off,
//                   device_class
//   number:         command_topic, state_topic, value_template, min, max, step, mode ("box"),
//                   unit_of_measurement, device_class
//   button:         command_topic, payload_press
// What Home Assistant does with a missing value: a template that renders "None" (Jinja's text
// for a JSON null) sets a numeric sensor, a binary sensor, a switch and a number (its
// payload_reset default) to "unknown". Text sensors would show "None" as text, so their
// templates render a word instead ("none": no charge, no run). The configuration_url must be a
// valid http(s) URL or Home Assistant refuses the whole config: anything else is left out.
//
// Pure: no heap, no I/O.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

#include "guard.h"

namespace rdc::ha {

constexpr size_t kConfigMax = 1280;  // every payload fits: at most 1176 bytes (a 64-byte root, a 48-byte name of quotes), about 800 usually
constexpr size_t kPrefixMax = 64;
constexpr size_t kConfigTopicMax = kPrefixMax + 64;  // + "/binary_sensor/rd6024_<id>/<object>/config"
constexpr const char* kDefaultPrefix = "homeassistant";
constexpr const char* kSupportUrl = "https://github.com/angeeinstein/rd6024-controller";

enum class Component : uint8_t { sensor, binary_sensor, switch_, number, button };
const char* component_name(Component c);  // "sensor", "binary_sensor", "switch", "number", "button"

enum class Entity : uint8_t {
  // sensors
  v, i, p, v_set, i_set, v_in, temp_int, temp_ext, ah, wh,
  charge_phase, charge_soc, charge_remaining, run_step, link,
  // binary sensors
  output_on, cc, protection, stop_latched, link_ok, charging, recording,
  // commands (with commands on), STOP always
  output, v_set_cmd, i_set_cmd, stop, stop_release,
  count_,
};
constexpr size_t kEntityCount = static_cast<size_t>(Entity::count_);

struct EntityInfo {
  Entity entity;
  Component component;
  const char* object;  // the object id in the topic and the unique_id: "v", "output", ...
  const char* name;    // the entity's name in Home Assistant: "Output voltage"
};
const EntityInfo& entity_info(Entity e);
inline Entity entity_at(size_t k) { return static_cast<Entity>(k); }

struct Device {
  const char* device_id = nullptr;          // "1a2b3c" (mqtt::device_id_ok)
  const char* name = nullptr;               // nullptr: "RD6024 (<device id>)"
  const char* model = nullptr;              // the detected model, nullptr: "RD60xx"
  const char* sw_version = nullptr;         // the controller's firmware version
  const char* hw_version = nullptr;         // the supply's own firmware ("1.36"), nullptr: left out
  const char* configuration_url = nullptr;  // the web UI, "http://..." or "https://...", else left out
};

struct Options {
  const char* prefix = kDefaultPrefix;
  const char* root = nullptr;  // the MQTT topic root
  bool commands = false;       // the owner's "commands from MQTT" setting
  std::optional<Limits> limits;  // the limits in force; nullopt while the model is not known
  float v_step = 0.01f;   // the supply's voltage step (1 / v_div)
  float i_step = 0.001f;  // the current step (1 / i_div)
};

// Is the entity published with these options (else its config is removed)?
//  - sensors and binary sensors: always;
//  - STOP: always, even with commands off (STOP always works, CLAUDE.md);
//  - output switch, STOP release: with commands on;
//  - the V set and I set numbers: with commands on and the limits known.
bool wanted(Entity e, const Options& o);

// Is the entity a reading of the supply (a measurement, a setpoint, the output, the mode, the
// protection, and the commands that act on them)? Then it is available only while the supply link
// is ok: its config has a second availability entry on <root>/state ("online" while
// value_json.link == 'ok') and availability_mode "all", so a stale value never looks current. Not
// gated: the link itself (link, link_ok), STOP latched (the controller's own state), the charge,
// the run, the recording, and the STOP and release buttons (STOP always works).
bool link_gated(Entity e);

// "<prefix>/<component>/rd6024_<device id>/<object>/config". False when it does not fit or the
// device id is not valid.
bool config_topic(Entity e, const Device& d, const Options& o, char* out, size_t size);

// The config JSON. Returns the length, or 0 when it could not be built (no root, a bad device id,
// or it did not fit).
size_t config_payload(Entity e, const Device& d, const Options& o, char* out, size_t size);

// What to publish for one entity, decided in one place so a removal can never carry a payload:
//   publish: `len` bytes of config in out;
//   remove:  an empty retained message (data nullptr, length 0); out holds "";
//   skip:    the config could not be built (no root, a bad id, it did not fit): publish nothing,
//            which leaves the broker's last config as it was.
enum class Action : uint8_t { publish, remove, skip };
struct Plan {
  Action action = Action::skip;
  size_t len = 0;
};
Plan plan(Entity e, const Device& d, const Options& o, char* out, size_t size);

// A digest of everything the configs depend on: when it changes, publish them all again.
uint32_t discovery_digest(const Device& d, const Options& o);

// "<prefix>/status": Home Assistant's birth and last-will topic.
bool status_topic(const char* prefix, char* out, size_t size);
// True for Home Assistant's birth message ("online" on <prefix>/status): publish the configs and
// the state again.
bool is_birth(const char* prefix, const char* topic, size_t topic_len, const void* payload,
              size_t len);

// "RD6024 (<device id>)" into out.
bool default_device_name(const char* device_id, char* out, size_t size);

}  // namespace rdc::ha
