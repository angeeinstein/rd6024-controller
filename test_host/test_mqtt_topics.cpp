// The MQTT topic tree and the root rules (mqtt_topics.h).
#include <cstring>
#include <string>

#include "mqtt_topics.h"
#include "testing.h"

using namespace rdc;
using namespace rdc::mqtt;

namespace {

std::string refusal(const char* root) {
  char err[160];
  if (check_root(root, err, sizeof err)) return "";
  return err;
}

}  // namespace

TEST(default_root_and_client_id_are_lowercase) {
  char out[kRootMax + 1];
  CHECK(default_root("1A2B3C", out, sizeof out));
  CHECK_EQ(out, "rd6024/1a2b3c");
  char id[kClientIdMax + 1];
  CHECK(client_id("1A2B3C", id, sizeof id));
  CHECK_EQ(id, "rd6024-1a2b3c");
  CHECK(!default_root("", out, sizeof out));
  CHECK(!default_root("ab/cd", out, sizeof out));
  CHECK(!default_root("12345678901234567", out, sizeof out));  // 17 characters
  CHECK_EQ(out, "");
  char tiny[8];
  CHECK(!default_root("1a2b3c", tiny, sizeof tiny));
}

TEST(device_ids) {
  CHECK(device_id_ok("1a2b3c"));
  CHECK(device_id_ok("RDC-1A2B3C"));
  CHECK(device_id_ok("a_b"));
  CHECK(device_id_ok("1234567890123456"));
  CHECK(!device_id_ok(nullptr));
  CHECK(!device_id_ok(""));
  CHECK(!device_id_ok("a b"));
  CHECK(!device_id_ok("a+b"));
  CHECK(!device_id_ok("\xC3\xA4"));
}

TEST(topics_under_the_root) {
  char t[kTopicBuf];
  CHECK(topic("rd6024/1a2b3c", Topic::status, t, sizeof t));
  CHECK_EQ(t, "rd6024/1a2b3c/status");
  const struct {
    Topic t;
    const char* want;
  } all[] = {
      {Topic::state, "r/state"},           {Topic::charge, "r/charge"},
      {Topic::run, "r/run"},               {Topic::recording, "r/recording"},
      {Topic::event, "r/event"},           {Topic::set_output, "r/set/output"},
      {Topic::set_v_set, "r/set/v_set"},   {Topic::set_i_set, "r/set/i_set"},
      {Topic::set_stop, "r/set/stop"},     {Topic::set_stop_release, "r/set/stop_release"},
      {Topic::set_all, "r/set/+"},
  };
  for (const auto& a : all) {
    CHECK(topic("r", a.t, t, sizeof t));
    CHECK_EQ(t, a.want);
  }
  // The longest root with the longest suffix fits kTopicBuf exactly.
  const std::string root(kRootMax, 'x');
  CHECK(topic(root.c_str(), Topic::set_stop_release, t, sizeof t));
  CHECK_EQ(std::strlen(t), kTopicMax);
  char small[10];
  CHECK(!topic("rd6024/1a2b3c", Topic::state, small, sizeof small));
  CHECK_EQ(small, "");
}

TEST(root_rules_accept_ordinary_roots) {
  CHECK_EQ(refusal("rd6024/1a2b3c"), std::string(""));
  CHECK_EQ(refusal("lab/bench-2/psu_a"), std::string(""));
  CHECK_EQ(refusal("x"), std::string(""));
  CHECK_EQ(refusal(std::string(64, 'a').c_str()), std::string(""));
}

TEST(root_rules_refuse_with_a_sentence) {
  CHECK_EQ(refusal(""), std::string("The topic root is empty."));
  CHECK_EQ(refusal(nullptr), std::string("The topic root is empty."));
  CHECK_EQ(refusal(std::string(65, 'a').c_str()),
           std::string("The topic root is longer than 64 characters."));
  CHECK_EQ(refusal("lab/+/psu"), std::string("The topic root must not contain + or #: they are wildcards."));
  CHECK_EQ(refusal("lab/#"), std::string("The topic root must not contain + or #: they are wildcards."));
  CHECK_EQ(refusal("/lab"), std::string("The topic root must not start with /."));
  CHECK_EQ(refusal("lab/"), std::string("The topic root must not end with /."));
  CHECK_EQ(refusal("lab//psu"), std::string("The topic root must not contain an empty level (//)."));
  CHECK_EQ(refusal("$SYS/x"),
           std::string("The topic root must not start with $: such topics belong to the broker."));
  const std::string ascii =
      "The topic root may only use letters, digits and the signs of plain ASCII, without spaces.";
  CHECK_EQ(refusal("my lab"), ascii);
  CHECK_EQ(refusal("l\xC3\xA4" "b"), ascii);
  CHECK_EQ(refusal("lab\t"), ascii);
  // The discovery prefix uses the same rules with its own name.
  char err[160];
  CHECK(!check_root("/ha", err, sizeof err, "discovery prefix"));
  CHECK_EQ(err, "The discovery prefix must not start with /.");
}

namespace {

std::string broker_refusal(const char* url) {
  Broker b;
  char err[160];
  if (parse_broker(url, b, err, sizeof err)) return "";
  CHECK_EQ(b.host.data(), "");  // nothing half-filled on a refusal
  return err;
}

}  // namespace

TEST(broker_addresses_parse_with_default_ports) {
  Broker b;
  char err[160];
  CHECK(parse_broker("mqtt://192.168.1.10", b, err, sizeof err));
  CHECK(!b.tls);
  CHECK_EQ(b.host.data(), "192.168.1.10");
  CHECK_EQ(b.port, 1883);
  CHECK(parse_broker("mqtts://broker.example.com", b, err, sizeof err));
  CHECK(b.tls);
  CHECK_EQ(b.host.data(), "broker.example.com");
  CHECK_EQ(b.port, 8883);
  CHECK(parse_broker("mqtt://homeassistant.local:1884/", b, err, sizeof err));
  CHECK_EQ(b.host.data(), "homeassistant.local");
  CHECK_EQ(b.port, 1884);
  CHECK(parse_broker("mqtts://[fd00::1]:8884", b, err, sizeof err));
  CHECK_EQ(b.host.data(), "fd00::1");
  CHECK_EQ(b.port, 8884);
  CHECK(parse_broker("mqtt://my_broker:65535", b, err, sizeof err));
  CHECK_EQ(b.port, 65535);
}

TEST(broker_addresses_refuse_with_a_sentence) {
  CHECK_EQ(broker_refusal(""), std::string("The broker address is missing, such as mqtt://192.168.1.10."));
  CHECK_EQ(broker_refusal(nullptr), std::string("The broker address is missing, such as mqtt://192.168.1.10."));
  const std::string scheme =
      "The broker address must start with mqtt:// (plain) or mqtts:// (TLS), such as mqtt://192.168.1.10.";
  CHECK_EQ(broker_refusal("192.168.1.10"), scheme);
  CHECK_EQ(broker_refusal("tcp://192.168.1.10"), scheme);
  CHECK_EQ(broker_refusal("MQTT://x"), scheme);
  CHECK_EQ(broker_refusal("ws://x"), scheme);
  CHECK_EQ(broker_refusal("mqtt://user:pw@host"),
           std::string("Put the user name and the password in their own fields, not in the broker address."));
  CHECK_EQ(broker_refusal("mqtt://"),
           std::string("The broker address needs a host name or an IP address after the //."));
  CHECK_EQ(broker_refusal("mqtt://:1883"),
           std::string("The broker address needs a host name or an IP address after the //."));
  CHECK_EQ(broker_refusal("mqtt://my broker"),
           std::string("The broker's host name may only have letters, digits, dots, - and _ (no spaces)."));
  CHECK_EQ(broker_refusal("mqtt://h\xC3\xA4st"),
           std::string("The broker's host name may only have letters, digits, dots, - and _ (no spaces)."));
  const std::string port = "The broker port must be a number from 1 to 65535, such as mqtt://192.168.1.10:1883.";
  CHECK_EQ(broker_refusal("mqtt://host:"), port);
  CHECK_EQ(broker_refusal("mqtt://host:0"), port);
  CHECK_EQ(broker_refusal("mqtt://host:01883"), port);
  CHECK_EQ(broker_refusal("mqtt://host:65536"), port);
  CHECK_EQ(broker_refusal("mqtt://host:123456"), port);
  CHECK_EQ(broker_refusal("mqtt://host:18a3"), port);
  CHECK_EQ(broker_refusal("mqtt://host/mqtt"),
           std::string("The broker address must end after the host name and the port: no path."));
  CHECK_EQ(broker_refusal("mqtt://host:1883/x"),
           std::string("The broker address must end after the host name and the port: no path."));
  CHECK_EQ(broker_refusal("mqtt://[]"),
           std::string("An IPv6 address in the broker address must be in brackets, such as mqtt://[fd00::1]."));
  CHECK_EQ(broker_refusal("mqtt://[fd00::1"),
           std::string("An IPv6 address in the broker address must be in brackets, such as mqtt://[fd00::1]."));
  CHECK_EQ(broker_refusal(("mqtt://" + std::string(101, 'a')).c_str()),
           std::string("The broker's host name is longer than 100 characters."));
  CHECK_EQ(broker_refusal(("mqtt://" + std::string(122, 'a')).c_str()),
           std::string("The broker address is longer than 128 characters."));
}

TEST(user_and_password_rules) {
  char err[160];
  CHECK(check_user("", err, sizeof err));
  CHECK(check_user(nullptr, err, sizeof err));
  CHECK(check_user("homeassistant", err, sizeof err));
  CHECK(check_user(std::string(64, 'u').c_str(), err, sizeof err));
  CHECK(!check_user(std::string(65, 'u').c_str(), err, sizeof err));
  CHECK_EQ(err, "The MQTT user name may have at most 64 characters and no control characters.");
  CHECK(!check_user("a\nb", err, sizeof err));
  CHECK(check_password("p w \xC3\xA4!", err, sizeof err));  // spaces and UTF-8 are fine
  CHECK(!check_password(std::string(65, 'p').c_str(), err, sizeof err));
  CHECK_EQ(err, "The MQTT password may have at most 64 characters and no control characters.");
  CHECK(!check_password("a\x7F", err, sizeof err));
}
