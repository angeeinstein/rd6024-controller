// Home Assistant MQTT discovery: topics, exact payloads, every payload parsed back with the core's
// JSON reader and its keys checked, the commands rule, STOP always, removal and the digest.
#include <cstring>
#include <string>

#include "ha_discovery.h"
#include "json_reader.h"
#include "mqtt_topics.h"
#include "testing.h"

using namespace rdc;
using namespace rdc::ha;

namespace {

Device device() {
  Device d;
  d.device_id = "1A2B3C";
  d.model = "RD6024";
  d.sw_version = "0.1.0";
  d.hw_version = "1.36";
  d.configuration_url = "http://192.168.1.50/";
  return d;
}

Options options(bool commands) {
  Options o;
  o.root = "rd6024/1a2b3c";
  o.commands = commands;
  o.limits = Limits{60.0f, 24.0f, 1440.0f};
  o.v_step = 0.01f;
  o.i_step = 0.01f;
  return o;
}

struct Parsed {
  char buf[kConfigMax];
  JsonToken tok[160];
  JsonDoc doc;
  bool ok = false;
  size_t len = 0;
  Parsed(Entity e, const Device& d, const Options& o) {
    len = config_payload(e, d, o, buf, sizeof buf);
    ok = len > 0 && doc.parse(buf, len, tok, 160);
  }
  std::string str(int obj, const char* key) const {
    char out[256];
    const int k = doc.find(obj, key);
    if (k < 0 || !doc.string(k, out, sizeof out)) return "<missing>";
    return out;
  }
  std::string str(const char* key) const { return str(0, key); }
  bool has(const char* key) const { return doc.find(0, key) >= 0; }
  double num(const char* key) const {
    double v = -1;
    doc.number(doc.find(0, key), v);
    return v;
  }
};

}  // namespace

TEST(config_topics) {
  char t[kConfigTopicMax + 1];
  const Device d = device();
  const Options o = options(true);
  CHECK(config_topic(Entity::v, d, o, t, sizeof t));
  CHECK_EQ(t, "homeassistant/sensor/rd6024_1a2b3c/v/config");
  CHECK(config_topic(Entity::output_on, d, o, t, sizeof t));
  CHECK_EQ(t, "homeassistant/binary_sensor/rd6024_1a2b3c/output_on/config");
  CHECK(config_topic(Entity::output, d, o, t, sizeof t));
  CHECK_EQ(t, "homeassistant/switch/rd6024_1a2b3c/output/config");
  CHECK(config_topic(Entity::v_set_cmd, d, o, t, sizeof t));
  CHECK_EQ(t, "homeassistant/number/rd6024_1a2b3c/v_set_cmd/config");
  CHECK(config_topic(Entity::stop, d, o, t, sizeof t));
  CHECK_EQ(t, "homeassistant/button/rd6024_1a2b3c/stop/config");
  Options p = o;
  p.prefix = "ha";
  CHECK(config_topic(Entity::stop, d, p, t, sizeof t));
  CHECK_EQ(t, "ha/button/rd6024_1a2b3c/stop/config");
  // The longest: a 64-byte prefix, a 16-character id, the longest component and object.
  const std::string prefix(kPrefixMax, 'p');
  p.prefix = prefix.c_str();
  Device long_id = d;
  long_id.device_id = "abcdefghijklmnop";
  for (size_t k = 0; k < kEntityCount; ++k) CHECK(config_topic(entity_at(k), long_id, p, t, sizeof t));
  Device bad = d;
  bad.device_id = "a/b";
  CHECK(!config_topic(Entity::v, bad, o, t, sizeof t));
  char small[16];
  CHECK(!config_topic(Entity::v, d, o, small, sizeof small));
}

TEST(sensor_payload_exact) {
  char buf[kConfigMax];
  const size_t n = config_payload(Entity::v, device(), options(false), buf, sizeof buf);
  CHECK_EQ(n, std::strlen(buf));
  CHECK_EQ(buf,
           "{\"name\":\"Output voltage\",\"unique_id\":\"rd6024_1a2b3c_v\","
           "\"state_topic\":\"rd6024/1a2b3c/state\",\"value_template\":\"{{ value_json.v }}\","
           "\"device_class\":\"voltage\",\"state_class\":\"measurement\",\"unit_of_measurement\":\"V\","
           "\"suggested_display_precision\":2,"
           "\"availability\":[{\"topic\":\"rd6024/1a2b3c/status\"},{\"topic\":\"rd6024/1a2b3c/state\","
           "\"value_template\":\"{{ 'online' if value_json.link == 'ok' else 'offline' }}\"}],"
           "\"availability_mode\":\"all\","
           "\"device\":{\"identifiers\":[\"rd6024_1a2b3c\"],\"name\":\"RD6024 (1A2B3C)\","
           "\"manufacturer\":\"Riden\",\"model\":\"RD6024\",\"sw_version\":\"0.1.0\",\"hw_version\":\"1.36\","
           "\"configuration_url\":\"http://192.168.1.50/\"},"
           "\"origin\":{\"name\":\"rd6024-controller\",\"sw_version\":\"0.1.0\","
           "\"support_url\":\"https://github.com/angeeinstein/rd6024-controller\"}}");
}

TEST(number_switch_and_button_payloads_exact) {
  Device d;
  d.device_id = "1a2b3c";  // no model, version or URL yet
  char buf[kConfigMax];
  CHECK(config_payload(Entity::v_set_cmd, d, options(true), buf, sizeof buf) > 0);
  CHECK_EQ(buf,
           "{\"name\":\"Set voltage\",\"unique_id\":\"rd6024_1a2b3c_v_set_cmd\","
           "\"command_topic\":\"rd6024/1a2b3c/set/v_set\",\"qos\":1,"
           "\"state_topic\":\"rd6024/1a2b3c/state\",\"value_template\":\"{{ value_json.v_set }}\","
           "\"device_class\":\"voltage\",\"unit_of_measurement\":\"V\",\"min\":0,\"max\":60,"
           "\"step\":0.01,\"mode\":\"box\","
           "\"availability\":[{\"topic\":\"rd6024/1a2b3c/status\"},{\"topic\":\"rd6024/1a2b3c/state\","
           "\"value_template\":\"{{ 'online' if value_json.link == 'ok' else 'offline' }}\"}],"
           "\"availability_mode\":\"all\","
           "\"device\":{\"identifiers\":[\"rd6024_1a2b3c\"],\"name\":\"RD6024 (1a2b3c)\","
           "\"manufacturer\":\"Riden\",\"model\":\"RD60xx\"},"
           "\"origin\":{\"name\":\"rd6024-controller\","
           "\"support_url\":\"https://github.com/angeeinstein/rd6024-controller\"}}");
  CHECK(config_payload(Entity::output, d, options(true), buf, sizeof buf) > 0);
  CHECK_EQ(buf,
           "{\"name\":\"Output\",\"unique_id\":\"rd6024_1a2b3c_output\","
           "\"command_topic\":\"rd6024/1a2b3c/set/output\",\"qos\":1,"
           "\"state_topic\":\"rd6024/1a2b3c/state\",\"value_template\":\"{% if value_json.on is none %}"
           "None{% elif value_json.on %}ON{% else %}OFF{% endif %}\",\"device_class\":\"switch\","
           "\"payload_on\":\"ON\",\"payload_off\":\"OFF\","
           "\"availability\":[{\"topic\":\"rd6024/1a2b3c/status\"},{\"topic\":\"rd6024/1a2b3c/state\","
           "\"value_template\":\"{{ 'online' if value_json.link == 'ok' else 'offline' }}\"}],"
           "\"availability_mode\":\"all\","
           "\"device\":{\"identifiers\":[\"rd6024_1a2b3c\"],\"name\":\"RD6024 (1a2b3c)\","
           "\"manufacturer\":\"Riden\",\"model\":\"RD60xx\"},"
           "\"origin\":{\"name\":\"rd6024-controller\","
           "\"support_url\":\"https://github.com/angeeinstein/rd6024-controller\"}}");
  CHECK(config_payload(Entity::stop, d, options(false), buf, sizeof buf) > 0);
  CHECK_EQ(buf,
           "{\"name\":\"STOP\",\"unique_id\":\"rd6024_1a2b3c_stop\","
           "\"command_topic\":\"rd6024/1a2b3c/set/stop\",\"qos\":1,\"payload_press\":\"PRESS\","
           "\"icon\":\"mdi:stop-circle\",\"availability_topic\":\"rd6024/1a2b3c/status\","
           "\"device\":{\"identifiers\":[\"rd6024_1a2b3c\"],\"name\":\"RD6024 (1a2b3c)\","
           "\"manufacturer\":\"Riden\",\"model\":\"RD60xx\"},"
           "\"origin\":{\"name\":\"rd6024-controller\","
           "\"support_url\":\"https://github.com/angeeinstein/rd6024-controller\"}}");
}

TEST(every_payload_parses_and_has_the_common_keys) {
  const Device d = device();
  const Options o = options(true);
  for (size_t k = 0; k < kEntityCount; ++k) {
    const Entity e = entity_at(k);
    const EntityInfo& info = entity_info(e);
    CHECK_EQ(info.entity, e);
    Parsed p(e, d, o);
    REQUIRE(p.ok);
    CHECK_EQ(p.str("name"), std::string(info.name));
    CHECK_EQ(p.str("unique_id"), std::string("rd6024_1a2b3c_") + info.object);
    if (link_gated(e)) {
      // the controller online AND the supply link ok
      CHECK(!p.has("availability_topic"));
      CHECK_EQ(p.str("availability_mode"), std::string("all"));
      const int av = p.doc.find(0, "availability");
      REQUIRE(av >= 0 && p.doc.type(av) == JsonType::array);
      const int a0 = p.doc.first(av);
      REQUIRE(a0 >= 0);
      CHECK_EQ(p.str(a0, "topic"), std::string("rd6024/1a2b3c/status"));
      const int a1 = p.doc.next(a0, av);
      REQUIRE(a1 >= 0);
      CHECK_EQ(p.str(a1, "topic"), std::string("rd6024/1a2b3c/state"));
      CHECK_EQ(p.str(a1, "value_template"),
               std::string("{{ 'online' if value_json.link == 'ok' else 'offline' }}"));
    } else {
      CHECK_EQ(p.str("availability_topic"), std::string("rd6024/1a2b3c/status"));
      CHECK(!p.has("availability"));
    }
    const int dev = p.doc.find(0, "device");
    REQUIRE(dev >= 0);
    const int ids = p.doc.find(dev, "identifiers");
    REQUIRE(ids >= 0 && p.doc.type(ids) == JsonType::array);
    CHECK(p.doc.equals(p.doc.first(ids), "rd6024_1a2b3c"));
    CHECK_EQ(p.str(dev, "name"), std::string("RD6024 (1A2B3C)"));
    CHECK_EQ(p.str(dev, "manufacturer"), std::string("Riden"));
    CHECK_EQ(p.str(dev, "model"), std::string("RD6024"));
    CHECK_EQ(p.str(dev, "sw_version"), std::string("0.1.0"));
    CHECK_EQ(p.str(dev, "configuration_url"), std::string("http://192.168.1.50/"));
    const int origin = p.doc.find(0, "origin");
    CHECK_EQ(p.str(origin, "name"), std::string("rd6024-controller"));
    const bool button = info.component == Component::button;
    // A button has no state; every other entity reads a topic of ours with a template.
    CHECK_EQ(p.has("state_topic"), !button);
    CHECK_EQ(p.has("value_template"), !button);
    if (!button) CHECK_EQ(p.str("state_topic").rfind("rd6024/1a2b3c/", 0), 0u);
    const bool command = info.component == Component::switch_ || info.component == Component::number || button;
    CHECK_EQ(p.has("command_topic"), command);
    if (command) {
      CHECK_EQ(p.str("command_topic").rfind("rd6024/1a2b3c/set/", 0), 0u);
      CHECK_EQ(p.num("qos"), 1.0);
    }
    CHECK(p.len < kConfigMax);
  }
}

TEST(device_classes_units_and_templates) {
  const Device d = device();
  const Options o = options(true);
  const struct {
    Entity e;
    const char* device_class;
    const char* state_class;
    const char* unit;
    const char* state;
  } want[] = {
      {Entity::v, "voltage", "measurement", "V", "state"},
      {Entity::i, "current", "measurement", "A", "state"},
      {Entity::p, "power", "measurement", "W", "state"},
      {Entity::v_set, "voltage", "measurement", "V", "state"},
      {Entity::i_set, "current", "measurement", "A", "state"},
      {Entity::v_in, "voltage", "measurement", "V", "state"},
      {Entity::temp_int, "temperature", "measurement", "\xC2\xB0" "C", "state"},
      {Entity::temp_ext, "temperature", "measurement", "\xC2\xB0" "C", "state"},
      {Entity::ah, nullptr, "total_increasing", "Ah", "state"},
      {Entity::wh, "energy", "total_increasing", "Wh", "state"},
      {Entity::charge_phase, nullptr, nullptr, nullptr, "charge"},
      {Entity::charge_soc, "battery", "measurement", "%", "charge"},
      {Entity::charge_remaining, "duration", nullptr, "s", "charge"},
      {Entity::run_step, nullptr, nullptr, nullptr, "run"},
      {Entity::link, "enum", nullptr, nullptr, "state"},
      {Entity::output_on, "power", nullptr, nullptr, "state"},
      {Entity::cc, nullptr, nullptr, nullptr, "state"},
      {Entity::protection, "problem", nullptr, nullptr, "state"},
      {Entity::stop_latched, nullptr, nullptr, nullptr, "state"},
      {Entity::link_ok, "connectivity", nullptr, nullptr, "state"},
      {Entity::charging, "battery_charging", nullptr, nullptr, "charge"},
      {Entity::recording, "running", nullptr, nullptr, "recording"},
      {Entity::output, "switch", nullptr, nullptr, "state"},
      {Entity::v_set_cmd, "voltage", nullptr, "V", "state"},
      {Entity::i_set_cmd, "current", nullptr, "A", "state"},
  };
  for (const auto& w : want) {
    Parsed p(w.e, d, o);
    REQUIRE(p.ok);
    CHECK_EQ(p.str("device_class"), std::string(w.device_class ? w.device_class : "<missing>"));
    CHECK_EQ(p.str("state_class"), std::string(w.state_class ? w.state_class : "<missing>"));
    CHECK_EQ(p.str("unit_of_measurement"), std::string(w.unit ? w.unit : "<missing>"));
    CHECK_EQ(p.str("state_topic"), std::string("rd6024/1a2b3c/") + w.state);
  }
  // The enum sensor lists every link state.
  Parsed link(Entity::link, d, o);
  const int opts = link.doc.find(0, "options");
  REQUIRE(opts >= 0);
  CHECK_EQ(link.doc.tok(opts).size, 5u);
  // The summaries' other fields are attributes of the phase and step sensors.
  CHECK_EQ(Parsed(Entity::charge_phase, d, o).str("json_attributes_topic"), std::string("rd6024/1a2b3c/charge"));
  CHECK_EQ(Parsed(Entity::run_step, d, o).str("json_attributes_topic"), std::string("rd6024/1a2b3c/run"));
  CHECK_EQ(Parsed(Entity::v_in, d, o).str("entity_category"), std::string("diagnostic"));
  CHECK_EQ(Parsed(Entity::v, d, o).str("entity_category"), std::string("<missing>"));
  // Text sensors render a word for "nothing", never "None".
  CHECK_EQ(Parsed(Entity::charge_phase, d, o).str("value_template"), std::string("{{ value_json.phase or 'none' }}"));
  CHECK_EQ(Parsed(Entity::recording, d, o).str("value_template"),
           std::string("{{ 'OFF' if value == 'null' else 'ON' }}"));
}

TEST(numbers_take_the_limits_in_force) {
  Options o = options(true);
  o.limits = Limits{12.006f, 2.5f, 30.0f};
  o.i_step = 0.001f;
  Parsed v(Entity::v_set_cmd, device(), o);
  REQUIRE(v.ok);
  CHECK_NEAR(v.num("min"), 0.0, 1e-9);
  CHECK_NEAR(v.num("max"), 12.006, 1e-9);
  CHECK_NEAR(v.num("step"), 0.01, 1e-9);
  CHECK_EQ(v.str("mode"), std::string("box"));
  Parsed i(Entity::i_set_cmd, device(), o);
  REQUIRE(i.ok);
  CHECK_NEAR(i.num("max"), 2.5, 1e-9);
  CHECK_NEAR(i.num("step"), 0.001, 1e-9);
}

TEST(what_is_published_with_commands_off_and_on) {
  Options off = options(false);
  Options on = options(true);
  size_t n_off = 0, n_on = 0;
  for (size_t k = 0; k < kEntityCount; ++k) {
    n_off += wanted(entity_at(k), off) ? 1 : 0;
    n_on += wanted(entity_at(k), on) ? 1 : 0;
  }
  CHECK_EQ(n_off, 23u);  // 15 sensors, 7 binary sensors, STOP
  CHECK_EQ(n_on, kEntityCount);
  CHECK(wanted(Entity::stop, off));  // STOP always
  CHECK(!wanted(Entity::stop_release, off));
  CHECK(!wanted(Entity::output, off));
  CHECK(!wanted(Entity::v_set_cmd, off));
  CHECK(!wanted(Entity::i_set_cmd, off));
  CHECK(wanted(Entity::stop_release, on));
  // Without the limits (model not known) the numbers wait; STOP and the switch do not.
  on.limits.reset();
  CHECK(!wanted(Entity::v_set_cmd, on));
  CHECK(!wanted(Entity::i_set_cmd, on));
  CHECK(wanted(Entity::output, on));
  CHECK(wanted(Entity::stop, on));
  // A payload can still be built for a removed entity; the firmware sends "" instead.
}

TEST(stop_is_published_even_with_commands_off) {
  Parsed p(Entity::stop, device(), options(false));
  REQUIRE(p.ok);
  CHECK_EQ(p.str("command_topic"), std::string("rd6024/1a2b3c/set/stop"));
  CHECK_EQ(p.str("payload_press"), std::string("PRESS"));
}

TEST(bad_inputs_build_nothing_or_leave_fields_out) {
  char buf[kConfigMax];
  Options o = options(true);
  o.root = nullptr;
  CHECK_EQ(config_payload(Entity::v, device(), o, buf, sizeof buf), 0u);
  CHECK_EQ(buf, "");
  Device d = device();
  d.device_id = "";
  CHECK_EQ(config_payload(Entity::v, d, options(true), buf, sizeof buf), 0u);
  char small[100];
  CHECK_EQ(config_payload(Entity::v, device(), options(true), small, sizeof small), 0u);
  // A configuration_url Home Assistant would refuse is left out, not sent.
  d = device();
  for (const char* url : {"192.168.1.50", "ftp://x/", "http://", "http:///x", "http://a b/"}) {
    d.configuration_url = url;
    Parsed p(Entity::v, d, options(true));
    REQUIRE(p.ok);
    CHECK_EQ(p.str(p.doc.find(0, "device"), "configuration_url"), std::string("<missing>"));
  }
  d.configuration_url = "https://rd6024-1a2b3c.local/";
  Parsed p(Entity::v, d, options(true));
  CHECK_EQ(p.str(p.doc.find(0, "device"), "configuration_url"), std::string("https://rd6024-1a2b3c.local/"));
  // A device name with quotes and UTF-8 is escaped, and still parses.
  d.name = "B\xC3\xBC" "ro \"links\"";
  Parsed q(Entity::v, d, options(true));
  REQUIRE(q.ok);
  CHECK_EQ(q.str(q.doc.find(0, "device"), "name"), std::string("B\xC3\xBC" "ro \"links\""));
}

TEST(the_largest_payloads_fit) {
  // A 64-byte root, a 16-character id, a 48-character name of quotes (each escaped), a 64-character
  // URL, long versions.
  const std::string root(mqtt::kRootMax, 'r');
  const std::string name(48, '"');
  const std::string url = "http://" + std::string(57, 'u');
  Device d;
  d.device_id = "abcdefghijklmnop";
  d.name = name.c_str();
  d.model = "RD6012P";
  d.sw_version = "10.20.30-beta.4";
  d.hw_version = "1.41";
  d.configuration_url = url.c_str();
  Options o = options(true);
  o.root = root.c_str();
  for (size_t k = 0; k < kEntityCount; ++k) {
    Parsed p(entity_at(k), d, o);
    CHECK(p.ok);
  }
}

TEST(digest_changes_with_what_the_configs_show) {
  const Device d = device();
  const Options o = options(true);
  const uint32_t base = discovery_digest(d, o);
  CHECK_EQ(discovery_digest(device(), options(true)), base);
  Options o2 = o;
  o2.commands = false;
  CHECK(discovery_digest(d, o2) != base);
  o2 = o;
  o2.limits->v_max = 30.0f;
  CHECK(discovery_digest(d, o2) != base);
  o2 = o;
  o2.root = "lab/psu";
  CHECK(discovery_digest(d, o2) != base);
  Device d2 = d;
  d2.model = "RD6018";
  CHECK(discovery_digest(d2, o) != base);
  d2 = d;
  d2.hw_version = nullptr;
  CHECK(discovery_digest(d2, o) != base);
}

TEST(birth_message) {
  char t[kPrefixMax + 8];
  CHECK(status_topic(nullptr, t, sizeof t));
  CHECK_EQ(t, "homeassistant/status");
  const char* topic = "homeassistant/status";
  CHECK(is_birth("homeassistant", topic, std::strlen(topic), "online", 6));
  CHECK(!is_birth("homeassistant", topic, std::strlen(topic), "offline", 7));
  CHECK(!is_birth("homeassistant", topic, std::strlen(topic), "online\n", 7));
  CHECK(!is_birth("ha", topic, std::strlen(topic), "online", 6));
  CHECK(is_birth("ha", "ha/status", 9, "online", 6));
  CHECK(!is_birth("homeassistant", "homeassistant/statusX", 21, "online", 6));
  char name[32];
  CHECK(default_device_name("1a2b3c", name, sizeof name));
  CHECK_EQ(name, "RD6024 (1a2b3c)");
  CHECK(!default_device_name("a b", name, sizeof name));
  CHECK_EQ(component_name(Component::switch_), "switch");
}

TEST(which_entities_wait_for_the_supply_link) {
  // readings and the commands that act on them: unavailable while the link is not ok
  for (Entity e : {Entity::v, Entity::i, Entity::p, Entity::v_set, Entity::i_set, Entity::v_in,
                   Entity::temp_int, Entity::temp_ext, Entity::ah, Entity::wh, Entity::output_on,
                   Entity::cc, Entity::protection, Entity::output, Entity::v_set_cmd,
                   Entity::i_set_cmd}) {
    CHECK(link_gated(e));
  }
  // the link itself, the controller's own state, the summaries and STOP stay available
  for (Entity e : {Entity::link, Entity::link_ok, Entity::stop_latched, Entity::charge_phase,
                   Entity::charge_soc, Entity::charge_remaining, Entity::run_step, Entity::charging,
                   Entity::recording, Entity::stop, Entity::stop_release}) {
    CHECK(!link_gated(e));
  }
}

TEST(plan_never_publishes_a_payload_for_a_removal) {
  char buf[kConfigMax];
  const Device d = device();
  // commands off: the switch, the numbers and the release are removed with an empty message
  for (Entity e : {Entity::output, Entity::v_set_cmd, Entity::i_set_cmd, Entity::stop_release}) {
    std::memset(buf, 'x', sizeof buf);  // what a previous config left in the buffer
    buf[sizeof buf - 1] = '\0';
    const Plan p = plan(e, d, options(false), buf, sizeof buf);
    CHECK(p.action == Action::remove);
    CHECK_EQ(p.len, 0u);
    CHECK_EQ(buf, "");
  }
  // wanted and built: published with its length
  Plan p = plan(Entity::stop, d, options(false), buf, sizeof buf);
  CHECK(p.action == Action::publish);
  CHECK_EQ(p.len, std::strlen(buf));
  CHECK(p.len > 0);
  // wanted but not built (no root, no room): nothing at all, never an empty (removing) message
  Options none = options(true);
  none.root = nullptr;
  p = plan(Entity::v, d, none, buf, sizeof buf);
  CHECK(p.action == Action::skip);
  char tiny[64];
  p = plan(Entity::v, d, options(true), tiny, sizeof tiny);
  CHECK(p.action == Action::skip);
  CHECK_EQ(p.len, 0u);
}
