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
