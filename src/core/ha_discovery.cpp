#include "ha_discovery.h"

#include <cstring>

#include "crc32.h"
#include "json_writer.h"
#include "mqtt_topics.h"
#include "text_buf.h"

namespace rdc::ha {

namespace {

using mqtt::Topic;

enum class Kind : uint8_t { plain, switch_output, number_v, number_i, button_stop, button_release };

struct Def {
  EntityInfo info;
  Kind kind;
  Topic state;              // the state topic (unused for buttons)
  const char* tmpl;         // value_template (nullptr for buttons)
  const char* device_class;
  const char* state_class;
  const char* unit;
  int precision;            // suggested_display_precision, -1: none
  const char* icon;
  bool diagnostic;          // entity_category "diagnostic"
  bool attributes;          // json_attributes_topic = the state topic
};

// A JSON null renders as "None" in Jinja: unknown in Home Assistant for numeric sensors, binary
// sensors, switches and numbers.
constexpr const char* kOnTmpl =
    "{% if value_json.on is none %}None{% elif value_json.on %}ON{% else %}OFF{% endif %}";

constexpr Def kDefs[] = {
    // sensors: <root>/state
    {{Entity::v, Component::sensor, "v", "Output voltage"}, Kind::plain, Topic::state,
     "{{ value_json.v }}", "voltage", "measurement", "V", 2, nullptr, false, false},
    {{Entity::i, Component::sensor, "i", "Output current"}, Kind::plain, Topic::state,
     "{{ value_json.i }}", "current", "measurement", "A", 3, nullptr, false, false},
    {{Entity::p, Component::sensor, "p", "Output power"}, Kind::plain, Topic::state,
     "{{ value_json.p }}", "power", "measurement", "W", 2, nullptr, false, false},
    {{Entity::v_set, Component::sensor, "v_set", "Voltage set"}, Kind::plain, Topic::state,
     "{{ value_json.v_set }}", "voltage", "measurement", "V", 2, nullptr, false, false},
    {{Entity::i_set, Component::sensor, "i_set", "Current set"}, Kind::plain, Topic::state,
     "{{ value_json.i_set }}", "current", "measurement", "A", 3, nullptr, false, false},
    {{Entity::v_in, Component::sensor, "v_in", "Input voltage"}, Kind::plain, Topic::state,
     "{{ value_json.v_in }}", "voltage", "measurement", "V", 1, nullptr, true, false},
    {{Entity::temp_int, Component::sensor, "temp_int", "Internal temperature"}, Kind::plain,
     Topic::state, "{{ value_json.temp_int }}", "temperature", "measurement", "\xC2\xB0" "C", 0,
     nullptr, true, false},
    {{Entity::temp_ext, Component::sensor, "temp_ext", "Probe temperature"}, Kind::plain,
     Topic::state, "{{ value_json.temp_ext }}", "temperature", "measurement", "\xC2\xB0" "C", 0,
     nullptr, false, false},
    // The supply's counters start again at 0: total_increasing takes a decrease as a reset.
    {{Entity::ah, Component::sensor, "ah", "Charge counter"}, Kind::plain, Topic::state,
     "{{ value_json.ah }}", nullptr, "total_increasing", "Ah", 3, "mdi:counter", false, false},
    {{Entity::wh, Component::sensor, "wh", "Energy counter"}, Kind::plain, Topic::state,
     "{{ value_json.wh }}", "energy", "total_increasing", "Wh", 1, nullptr, false, false},
    // <root>/charge: always an object, so value_json.phase is defined; the summary's other
    // fields are the phase sensor's attributes.
    {{Entity::charge_phase, Component::sensor, "charge_phase", "Charge phase"}, Kind::plain,
     Topic::charge, "{{ value_json.phase or 'none' }}", nullptr, nullptr, nullptr, -1,
     "mdi:battery-charging", false, true},
    {{Entity::charge_soc, Component::sensor, "charge_soc", "Battery state of charge"}, Kind::plain,
     Topic::charge, "{{ value_json.soc_pct }}", "battery", "measurement", "%", 0, nullptr, false,
     false},
    {{Entity::charge_remaining, Component::sensor, "charge_remaining", "Charge time left"},
     Kind::plain, Topic::charge, "{{ value_json.remaining_s }}", "duration", nullptr, "s", 0,
     nullptr, false, false},
    {{Entity::run_step, Component::sensor, "run_step", "Program step"}, Kind::plain, Topic::run,
     "{% if value_json.step is none %}none{% else %}{{ value_json.step }} of "
     "{{ value_json.steps }}{% endif %}",
     nullptr, nullptr, nullptr, -1, "mdi:format-list-numbered", false, true},
    {{Entity::link, Component::sensor, "link", "Supply link"}, Kind::plain, Topic::state,
     "{{ value_json.link }}", "enum", nullptr, nullptr, -1, "mdi:lan-connect", true, false},
    // binary sensors
    {{Entity::output_on, Component::binary_sensor, "output_on", "Output on"}, Kind::plain,
     Topic::state, kOnTmpl, "power", nullptr, nullptr, -1, nullptr, false, false},
    {{Entity::cc, Component::binary_sensor, "cc", "Constant current"}, Kind::plain, Topic::state,
     "{% if value_json.mode is none %}None{% elif value_json.mode == 'CC' %}ON{% else %}OFF"
     "{% endif %}",
     nullptr, nullptr, nullptr, -1, "mdi:current-dc", false, false},
    {{Entity::protection, Component::binary_sensor, "protection", "Protection tripped"},
     Kind::plain, Topic::state,
     "{% if value_json.protection is none %}None{% elif value_json.protection == 'none' %}OFF"
     "{% else %}ON{% endif %}",
     "problem", nullptr, nullptr, -1, nullptr, false, false},
    {{Entity::stop_latched, Component::binary_sensor, "stop_latched", "STOP latched"},
     Kind::plain, Topic::state, "{{ 'ON' if value_json.stop_latched else 'OFF' }}", nullptr,
     nullptr, nullptr, -1, "mdi:octagon", false, false},
    {{Entity::link_ok, Component::binary_sensor, "link_ok", "Supply connected"}, Kind::plain,
     Topic::state, "{{ 'ON' if value_json.link == 'ok' else 'OFF' }}", "connectivity", nullptr,
     nullptr, -1, nullptr, true, false},
    {{Entity::charging, Component::binary_sensor, "charging", "Charging"}, Kind::plain,
     Topic::charge, "{{ 'ON' if value_json.active else 'OFF' }}", "battery_charging", nullptr,
     nullptr, -1, nullptr, false, false},
    // <root>/recording is null or an object: compared as text, so no JSON is needed.
    {{Entity::recording, Component::binary_sensor, "recording", "Recording"}, Kind::plain,
     Topic::recording, "{{ 'OFF' if value == 'null' else 'ON' }}", "running", nullptr, nullptr, -1,
     "mdi:record-rec", false, false},
    // commands
    {{Entity::output, Component::switch_, "output", "Output"}, Kind::switch_output, Topic::state,
     kOnTmpl, "switch", nullptr, nullptr, -1, nullptr, false, false},
    {{Entity::v_set_cmd, Component::number, "v_set_cmd", "Set voltage"}, Kind::number_v,
     Topic::state, "{{ value_json.v_set }}", "voltage", nullptr, "V", -1, nullptr, false, false},
    {{Entity::i_set_cmd, Component::number, "i_set_cmd", "Set current"}, Kind::number_i,
     Topic::state, "{{ value_json.i_set }}", "current", nullptr, "A", -1, nullptr, false, false},
    {{Entity::stop, Component::button, "stop", "STOP"}, Kind::button_stop, Topic::state, nullptr,
     nullptr, nullptr, nullptr, -1, "mdi:stop-circle", false, false},
    {{Entity::stop_release, Component::button, "stop_release", "Release STOP"},
     Kind::button_release, Topic::state, nullptr, nullptr, nullptr, nullptr, -1,
     "mdi:play-circle-outline", false, false},
};
static_assert(sizeof kDefs / sizeof kDefs[0] == kEntityCount, "one definition per entity");

const Def& def(Entity e) {
  const size_t k = static_cast<size_t>(e);
  return kDefs[k < kEntityCount ? k : 0];
}

char lower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

// "rd6024_<device id>" in lowercase.
bool node_id(const char* device_id, char* out, size_t size) {
  if (!mqtt::device_id_ok(device_id) || size < 7 + std::strlen(device_id) + 1) return false;
  std::memcpy(out, "rd6024_", 7);
  size_t n = 0;
  for (; device_id[n] != '\0'; ++n) out[7 + n] = lower(device_id[n]);
  out[7 + n] = '\0';
  return true;
}

bool http_url(const char* url) {
  if (url == nullptr) return false;
  const char* rest = nullptr;
  if (std::strncmp(url, "http://", 7) == 0) rest = url + 7;
  if (std::strncmp(url, "https://", 8) == 0) rest = url + 8;
  if (rest == nullptr || *rest == '\0' || *rest == '/') return false;
  for (const char* c = url; *c; ++c) {
    const unsigned char u = static_cast<unsigned char>(*c);
    if (u <= 0x20 || u >= 0x7F) return false;
  }
  return std::strlen(url) <= 255;
}

const char* or_default(const char* s, const char* fallback) {
  return (s != nullptr && s[0] != '\0') ? s : fallback;
}

}  // namespace

const char* component_name(Component c) {
  switch (c) {
    case Component::sensor: return "sensor";
    case Component::binary_sensor: return "binary_sensor";
    case Component::switch_: return "switch";
    case Component::number: return "number";
    case Component::button: return "button";
  }
  return "sensor";
}

const EntityInfo& entity_info(Entity e) { return def(e).info; }

bool wanted(Entity e, const Options& o) {
  switch (def(e).kind) {
    case Kind::plain:
    case Kind::button_stop: return true;
    case Kind::switch_output:
    case Kind::button_release: return o.commands;
    case Kind::number_v: return o.commands && o.limits && o.limits->v_max > 0;
    case Kind::number_i: return o.commands && o.limits && o.limits->i_max > 0;
  }
  return false;
}

bool link_gated(Entity e) {
  switch (e) {
    case Entity::v:
    case Entity::i:
    case Entity::p:
    case Entity::v_set:
    case Entity::i_set:
    case Entity::v_in:
    case Entity::temp_int:
    case Entity::temp_ext:
    case Entity::ah:
    case Entity::wh:
    case Entity::output_on:
    case Entity::cc:
    case Entity::protection:
    case Entity::output:
    case Entity::v_set_cmd:
    case Entity::i_set_cmd: return true;
    default: return false;
  }
}

Plan plan(Entity e, const Device& d, const Options& o, char* out, size_t size) {
  Plan p;
  if (out != nullptr && size > 0) out[0] = '\0';
  if (!wanted(e, o)) {
    p.action = Action::remove;
    return p;
  }
  p.len = config_payload(e, d, o, out, size);
  p.action = p.len > 0 ? Action::publish : Action::skip;
  return p;
}

bool default_device_name(const char* device_id, char* out, size_t size) {
  if (out == nullptr || size == 0) return false;
  out[0] = '\0';
  if (!mqtt::device_id_ok(device_id)) return false;
  const size_t n = std::strlen(device_id);
  if (8 + n + 1 + 1 > size) return false;  // "RD6024 (" + id + ")"
  TextBuf t(out, size);
  t.s("RD6024 (").s(device_id).s(")");
  return true;
}

bool config_topic(Entity e, const Device& d, const Options& o, char* out, size_t size) {
  if (out == nullptr || size == 0) return false;
  out[0] = '\0';
  char node[8 + mqtt::kDeviceIdMax];
  if (!node_id(d.device_id, node, sizeof node)) return false;
  const char* prefix = or_default(o.prefix, kDefaultPrefix);
  const Def& df = def(e);
  const char* parts[] = {prefix, "/", component_name(df.info.component), "/", node, "/",
                         df.info.object, "/config"};
  size_t len = 0;
  for (const char* p : parts) len += std::strlen(p);
  if (len + 1 > size) return false;
  TextBuf t(out, size);
  for (const char* p : parts) t.s(p);
  return true;
}

size_t config_payload(Entity e, const Device& d, const Options& o, char* out, size_t size) {
  if (out != nullptr && size > 0) out[0] = '\0';
  if (o.root == nullptr || o.root[0] == '\0') return 0;
  char node[8 + mqtt::kDeviceIdMax];
  if (!node_id(d.device_id, node, sizeof node)) return 0;
  const Def& df = def(e);

  char unique_id[sizeof node + 24];
  {
    TextBuf t(unique_id, sizeof unique_id);
    t.s(node).s("_").s(df.info.object);
  }
  char state_topic[mqtt::kTopicBuf];
  char avail_topic[mqtt::kTopicBuf];
  if (!mqtt::topic(o.root, df.state, state_topic, sizeof state_topic) ||
      !mqtt::topic(o.root, Topic::status, avail_topic, sizeof avail_topic)) {
    return 0;
  }
  char name_buf[64];
  const char* device_name = d.name;
  if (device_name == nullptr || device_name[0] == '\0') {
    if (!default_device_name(d.device_id, name_buf, sizeof name_buf)) return 0;
    device_name = name_buf;
  }

  JsonWriter w(out, size);
  w.begin_object();
  w.str("name", df.info.name);
  w.str("unique_id", unique_id);

  char cmd_topic[mqtt::kTopicBuf] = {};
  switch (df.kind) {
    case Kind::plain: break;
    case Kind::switch_output: mqtt::topic(o.root, Topic::set_output, cmd_topic, sizeof cmd_topic); break;
    case Kind::number_v: mqtt::topic(o.root, Topic::set_v_set, cmd_topic, sizeof cmd_topic); break;
    case Kind::number_i: mqtt::topic(o.root, Topic::set_i_set, cmd_topic, sizeof cmd_topic); break;
    case Kind::button_stop: mqtt::topic(o.root, Topic::set_stop, cmd_topic, sizeof cmd_topic); break;
    case Kind::button_release:
      mqtt::topic(o.root, Topic::set_stop_release, cmd_topic, sizeof cmd_topic);
      break;
  }
  if (cmd_topic[0] != '\0') {
    w.str("command_topic", cmd_topic);
    w.integer("qos", 1);  // a command, STOP above all, is not lost on the way to the broker
  }
  if (df.tmpl != nullptr) {
    w.str("state_topic", state_topic);
    w.str("value_template", df.tmpl);
  }
  if (df.attributes) w.str("json_attributes_topic", state_topic);
  if (df.device_class != nullptr) w.str("device_class", df.device_class);
  if (df.state_class != nullptr) w.str("state_class", df.state_class);
  if (df.unit != nullptr) w.str("unit_of_measurement", df.unit);
  if (df.precision >= 0) w.integer("suggested_display_precision", df.precision);
  if (e == Entity::link) {
    w.begin_array("options");
    for (const char* s : {"ok", "stale", "lost", "local", "none"}) w.str(nullptr, s);
    w.end();
  }
  switch (df.kind) {
    case Kind::switch_output:
      w.str("payload_on", "ON");
      w.str("payload_off", "OFF");
      break;
    case Kind::number_v:
    case Kind::number_i: {
      const bool v = df.kind == Kind::number_v;
      const float step = v ? o.v_step : o.i_step;
      const float max = o.limits ? (v ? o.limits->v_max : o.limits->i_max) : 0.0f;
      w.num("min", 0.0, 0);
      w.num("max", static_cast<double>(max), v ? 3 : 4);
      w.num("step", static_cast<double>(step > 0 ? step : 0.001f), 4);
      w.str("mode", "box");
      break;
    }
    case Kind::button_stop:
    case Kind::button_release: w.str("payload_press", "PRESS"); break;
    case Kind::plain: break;
  }
  if (df.icon != nullptr) w.str("icon", df.icon);
  if (df.diagnostic) w.str("entity_category", "diagnostic");
  if (link_gated(e)) {
    // Available while the controller is online AND the supply answers: a stale reading (link
    // stale, lost, local or none) shows as unavailable, not as a current value.
    char state_t[mqtt::kTopicBuf];
    if (!mqtt::topic(o.root, Topic::state, state_t, sizeof state_t)) return 0;
    w.begin_array("availability");
    w.begin_object().str("topic", avail_topic).end();
    w.begin_object()
        .str("topic", state_t)
        .str("value_template", "{{ 'online' if value_json.link == 'ok' else 'offline' }}")
        .end();
    w.end();
    w.str("availability_mode", "all");
  } else {
    w.str("availability_topic", avail_topic);
  }

  w.begin_object("device");
  w.begin_array("identifiers").str(nullptr, node).end();
  w.str("name", device_name);
  w.str("manufacturer", "Riden");
  w.str("model", or_default(d.model, "RD60xx"));
  if (d.sw_version != nullptr && d.sw_version[0] != '\0') w.str("sw_version", d.sw_version);
  if (d.hw_version != nullptr && d.hw_version[0] != '\0') w.str("hw_version", d.hw_version);
  if (http_url(d.configuration_url)) w.str("configuration_url", d.configuration_url);
  w.end();

  w.begin_object("origin");
  w.str("name", "rd6024-controller");
  if (d.sw_version != nullptr && d.sw_version[0] != '\0') w.str("sw_version", d.sw_version);
  w.str("support_url", kSupportUrl);
  w.end();

  w.end();
  if (!w.ok()) {
    if (out != nullptr && size > 0) out[0] = '\0';
    return 0;
  }
  return w.length();
}

uint32_t discovery_digest(const Device& d, const Options& o) {
  uint32_t crc = 0;
  auto s = [&crc](const char* v) {
    if (v == nullptr) {
      const uint8_t x = 0xFF;
      crc = crc32(&x, 1, crc);
    } else {
      crc = crc32(v, std::strlen(v) + 1, crc);
    }
  };
  auto f = [&crc](float v) { crc = crc32(&v, sizeof v, crc); };
  s(d.device_id);
  s(d.name);
  s(d.model);
  s(d.sw_version);
  s(d.hw_version);
  s(d.configuration_url);
  s(o.prefix);
  s(o.root);
  const uint8_t flags = static_cast<uint8_t>((o.commands ? 1 : 0) | (o.limits ? 2 : 0));
  crc = crc32(&flags, 1, crc);
  if (o.limits) {
    f(o.limits->v_max);
    f(o.limits->i_max);
  }
  f(o.v_step);
  f(o.i_step);
  return crc;
}

bool status_topic(const char* prefix, char* out, size_t size) {
  if (out == nullptr || size == 0) return false;
  out[0] = '\0';
  prefix = or_default(prefix, kDefaultPrefix);
  const size_t n = std::strlen(prefix);
  if (n + 8 > size) return false;  // "/status" + 0
  TextBuf t(out, size);
  t.s(prefix).s("/status");
  return true;
}

bool is_birth(const char* prefix, const char* topic, size_t topic_len, const void* payload,
              size_t len) {
  char want[kPrefixMax + 8];
  if (topic == nullptr || !status_topic(prefix, want, sizeof want)) return false;
  if (topic_len != std::strlen(want) || std::memcmp(topic, want, topic_len) != 0) return false;
  return payload != nullptr && len == 6 && std::memcmp(payload, "online", 6) == 0;
}

}  // namespace rdc::ha
