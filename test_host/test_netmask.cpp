// The allowed-clients list (netmask.h) and the copy's freshness rules (remote.h).
#include <string>

#include "netmask.h"
#include "remote.h"
#include "testing.h"

using namespace rdc;

TEST(parses_addresses_and_networks) {
  NetEntry e;
  REQUIRE(parse_net_entry("10.0.0.5", e) == NetParse::ok);
  CHECK_EQ(e.addr, 0x0A000005u);
  CHECK_EQ(e.prefix, 32);
  REQUIRE(parse_net_entry("192.168.1.0/24", e) == NetParse::ok);
  CHECK_EQ(e.addr, 0xC0A80100u);
  CHECK_EQ(e.prefix, 24);
  REQUIRE(parse_net_entry("0.0.0.0/0", e) == NetParse::ok);
  CHECK_EQ(e.prefix, 0);
  char buf[24];
  CHECK_EQ(std::string(format_net_entry(e, buf, sizeof(buf))), std::string("0.0.0.0/0"));
  REQUIRE(parse_net_entry("255.255.255.255", e) == NetParse::ok);
  CHECK_EQ(std::string(format_net_entry(e, buf, sizeof(buf))), std::string("255.255.255.255"));
  REQUIRE(parse_net_entry("172.16.0.0/12", e) == NetParse::ok);
  CHECK_EQ(std::string(format_net_entry(e, buf, sizeof(buf))), std::string("172.16.0.0/12"));
  REQUIRE(parse_net_entry("10.0.0.5/32", e) == NetParse::ok);  // listed as the address alone
  CHECK_EQ(std::string(format_net_entry(e, buf, sizeof(buf))), std::string("10.0.0.5"));
}

TEST(host_bits_are_refused_never_cleared) {
  NetEntry e;
  CHECK(parse_net_entry("192.168.1.7/24", e) == NetParse::host_bits);
  char buf[160];
  CHECK_EQ(std::string(net_entry_sentence("192.168.1.7/24", NetParse::host_bits, e, buf, sizeof(buf))),
           std::string("192.168.1.7/24 is not the start of its network: write 192.168.1.0/24 for the network or "
                       "192.168.1.7 for this one address."));
  CHECK(parse_net_entry("10.0.0.1/0", e) == NetParse::host_bits);
  CHECK(parse_net_entry("10.0.0.128/25", e) == NetParse::ok);
  CHECK(parse_net_entry("10.0.0.129/25", e) == NetParse::host_bits);
}

TEST(refuses_anything_else) {
  NetEntry e;
  for (const char* bad : {"", "10.0.0", "10.0.0.256", "10.0.0.1/33", "10.0.0.1/", "a.b.c.d", " 10.0.0.1",
                          "10.0.0.1 ", "010.0.0.1", "10.0.0.1/024", "10..0.1", "10.0.0.1.2", "-1.0.0.0",
                          "::1", "fe80::1/64", "10.0.0.1/8/8", "1000.0.0.1", "10.0.0.1/-1"}) {
    CHECK(parse_net_entry(bad, e) == NetParse::invalid);
  }
  CHECK(parse_net_entry(nullptr, e) == NetParse::invalid);
  char buf[160];
  CHECK_EQ(std::string(net_entry_sentence("::1", NetParse::invalid, e, buf, sizeof(buf))),
           std::string("\"::1\" is not an IPv4 address or network (such as 192.168.1.20 or 192.168.1.0/24)."));
}

TEST(allow_list_matches_and_holds_eight) {
  AllowList l;
  CHECK(l.allows(0x01020304u));  // empty: everyone
  NetEntry e;
  parse_net_entry("192.168.1.0/24", e);
  CHECK(l.add(e));
  CHECK(l.contains(e));
  CHECK(!l.add(e));  // duplicate
  parse_net_entry("10.0.0.5", e);
  CHECK(l.add(e));
  CHECK(l.allows(0xC0A80114u));   // 192.168.1.20
  CHECK(!l.allows(0xC0A80214u));  // 192.168.2.20
  CHECK(l.allows(0x0A000005u));
  CHECK(!l.allows(0x0A000006u));
  for (uint32_t k = 0; k < 6; ++k) {
    NetEntry x;
    x.addr = 0x0B000000u + k;
    x.prefix = 32;
    CHECK(l.add(x));
  }
  NetEntry ninth;
  ninth.addr = 0x0C000000u;
  CHECK(!l.add(ninth));
  CHECK_EQ(l.size(), kAllowMax);
  char buf[16];
  CHECK_EQ(std::string(format_ipv4(0xC0A80114u, buf, sizeof(buf))), std::string("192.168.1.20"));
}

TEST(copy_freshness_rules) {
  RegisterCopy c;
  c.link_ok = true;
  c.regs[0] = 60241;
  const int64_t now = 50000;
  CHECK(!copy_fresh(c, GroupId::status, now));  // never read
  c.read_ms[static_cast<size_t>(GroupId::status)] = now - kCopyStatusMaxAgeMs;
  CHECK(copy_fresh(c, GroupId::status, now));
  c.read_ms[static_cast<size_t>(GroupId::status)] = now - kCopyStatusMaxAgeMs - 1;
  CHECK(!copy_fresh(c, GroupId::status, now));
  c.read_ms[static_cast<size_t>(GroupId::clock)] = now - kCopySlowMaxAgeMs;
  CHECK(copy_fresh(c, GroupId::clock, now));
  c.read_ms[static_cast<size_t>(GroupId::identity)] = 0;  // long ago, still the same supply
  CHECK(copy_fresh(c, GroupId::identity, now));
  CHECK(copy_model(c, now) != nullptr);
  c.link_ok = false;
  CHECK(!copy_fresh(c, GroupId::identity, now));
  CHECK(copy_model(c, now) == nullptr);
  // 19 and 20 are in no group on an RD6024; 20 is on a range model.
  CHECK(!copy_group_of(19, model_by_name("RD6024")));
  CHECK(!copy_group_of(20, model_by_name("RD6024")));
  CHECK(copy_group_of(20, model_by_name("RD6012P")) == GroupId::status);
  CHECK(copy_group_of(55, nullptr) == GroupId::calibration);
  CHECK(!copy_group_of(256, nullptr));
}

TEST(decode_fresh_leaves_stale_groups_missing) {
  RegisterCopy c;
  c.link_ok = true;
  const int64_t now = 50000;
  c.regs[0] = 60241;
  c.regs[8] = 1200;
  c.regs[9] = 150;
  c.regs[5] = 30;
  c.read_ms[static_cast<size_t>(GroupId::identity)] = now - 100;
  c.read_ms[static_cast<size_t>(GroupId::status)] = now - 100;
  c.read_ms[static_cast<size_t>(GroupId::temperature)] = now - kCopySlowMaxAgeMs - 1;
  SupplyState st;
  const Model* m = nullptr;
  decode_fresh(c, now, st, &m);
  REQUIRE(m != nullptr);
  CHECK(st.v_set && *st.v_set == 12.0f);
  CHECK(st.i_set && *st.i_set == 1.5f);
  CHECK(!st.temp_int_c);  // stale: missing, not 30
  CHECK(!st.clock);
}

TEST(clock_advance_crosses_minutes_days_months_and_years) {
  ClockValue c;
  c.year = 2026;
  c.month = 12;
  c.day = 31;
  c.hour = 23;
  c.minute = 59;
  c.second = 58;
  ClockValue r = clock_advance(c, 3);
  CHECK_EQ(r.year, 2027);
  CHECK_EQ(r.month, 1);
  CHECK_EQ(r.day, 1);
  CHECK_EQ(r.hour, 0);
  CHECK_EQ(r.minute, 0);
  CHECK_EQ(r.second, 1);
  c.year = 2028;
  c.month = 2;
  c.day = 28;
  c.hour = 12;
  r = clock_advance(c, 86400);  // a leap year
  CHECK_EQ(r.month, 2);
  CHECK_EQ(r.day, 29);
  r = clock_advance(c, 2 * 86400);
  CHECK_EQ(r.month, 3);
  CHECK_EQ(r.day, 1);
  CHECK_EQ(clock_advance(c, 0).second, c.second);
  ClockValue bad;  // not a date: unchanged
  CHECK_EQ(clock_advance(bad, 100).second, 0);
  CHECK(!clock_valid(bad));
  CHECK(clock_valid(c));
}
