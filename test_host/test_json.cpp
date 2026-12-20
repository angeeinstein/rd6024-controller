// The JSON reader of the core (json_reader.h).
#include <cstring>
#include <string>

#include "json_reader.h"
#include "testing.h"

using namespace rdc;

namespace {

struct Doc {
  JsonToken tok[256];
  JsonDoc d;
  bool ok;
  explicit Doc(const char* text, size_t max = 256) { ok = d.parse(text, std::strlen(text), tok, max); }
};

}  // namespace

TEST(json_reads_objects_lists_and_values) {
  Doc j(R"({"a": 1.5, "b": [true, false, null, "x"], "c": {"d": -2e3}, "e": []})");
  REQUIRE(j.ok);
  CHECK_EQ(j.d.type(0), JsonType::object);
  CHECK_EQ(j.d.tok(0).size, 4u);
  double x = 0;
  CHECK(j.d.number(j.d.find(0, "a"), x));
  CHECK_NEAR(x, 1.5, 1e-12);
  const int b = j.d.find(0, "b");
  REQUIRE(b >= 0);
  CHECK_EQ(j.d.tok(b).size, 4u);
  int k = j.d.first(b);
  bool v = false;
  CHECK(j.d.boolean(k, v) && v);
  k = j.d.next(k, b);
  CHECK(j.d.boolean(k, v) && !v);
  k = j.d.next(k, b);
  CHECK_EQ(j.d.type(k), JsonType::null);
  k = j.d.next(k, b);
  CHECK(j.d.equals(k, "x"));
  CHECK_EQ(j.d.next(k, b), -1);
  const int c = j.d.find(0, "c");
  CHECK(j.d.number(j.d.find(c, "d"), x));
  CHECK_NEAR(x, -2000, 1e-9);
  CHECK_EQ(j.d.first(j.d.find(0, "e")), -1);
  CHECK_EQ(j.d.find(0, "zz"), -1);
  // Walking the members of the top object.
  int members = 0;
  for (int m = j.d.first(0); m >= 0; m = j.d.next_pair(m, 0)) ++members;
  CHECK_EQ(members, 4);
}

TEST(json_unescapes_text_to_utf8) {
  Doc j(R"({"s": "a\"b\\c\/d\n\u00e9\ud83d\ude00"})");
  REQUIRE(j.ok);
  char out[32];
  CHECK(j.d.string(j.d.find(0, "s"), out, sizeof out));
  CHECK_EQ(out, "a\"b\\c/d\n\xC3\xA9\xF0\x9F\x98\x80");
  char small[4];
  CHECK(!j.d.string(j.d.find(0, "s"), small, sizeof small));  // did not fit
}

TEST(json_refuses_what_is_not_strict_json) {
  const char* bad[] = {
      "",                 // nothing
      "{",                // open
      "{\"a\": 1,}",      // trailing comma
      "[1, 2,]",          // trailing comma
      "{\"a\" 1}",        // no colon
      "{a: 1}",           // key without quotes
      "[01]",             // leading zero
      "[1.]",             // no digits after the point
      "[.5]",             // no digit before
      "[1e]",             // no exponent digits
      "[\"a\tb\"]",       // a control character
      "[\"\\x\"]",        // unknown escape
      "[\"\\u12\"]",      // short \u
      "[tru]",            // not a literal
      "{} {}",            // more after the end
      "{\"a\": 1, \"a\": 2}",  // a key twice
      "// c\n{}",         // a comment
  };
  for (const char* text : bad) {
    Doc j(text);
    if (j.ok) std::printf("    accepted: %s\n", text);
    CHECK(!j.ok);
    CHECK(std::strlen(j.d.error()) > 0);
  }
}

TEST(json_limits_tokens_and_depth) {
  Doc few("[1, 2, 3, 4]", 3);
  CHECK(!few.ok);
  CHECK(std::strstr(few.d.error(), "Too many") != nullptr);
  char deep[80] = {};
  for (int k = 0; k < 30; ++k) deep[k] = '[';
  for (int k = 0; k < 30; ++k) deep[30 + k] = ']';
  Doc d(deep);
  CHECK(!d.ok);
  CHECK(std::strstr(d.d.error(), "deep") != nullptr);
}

TEST(json_numbers_with_exponents_and_signs) {
  Doc j("[-0, 0.25, 1E+2, 3e-1, 12345678901234567890]");
  REQUIRE(j.ok);
  const double want[] = {0, 0.25, 100, 0.3, 1.2345678901234567e19};
  int k = j.d.first(0);
  for (double w : want) {
    double x = -1;
    CHECK(j.d.number(k, x));
    CHECK_NEAR(x, w, std::fabs(w) * 1e-12);
    k = j.d.next(k, 0);
  }
}

TEST(json_refuses_more_than_64_keys_in_an_object) {
  std::string t = "{";
  for (int k = 0; k < 65; ++k) t += (k ? ",\"k" : "\"k") + std::to_string(k) + "\":0";
  t += "}";
  Doc d(t.c_str(), 256);
  CHECK(!d.ok);
  CHECK(std::strstr(d.d.error(), "more than 64 keys") != nullptr);
  std::string u = "{";
  for (int k = 0; k < 64; ++k) u += (k ? ",\"k" : "\"k") + std::to_string(k) + "\":0";
  u += "}";
  Doc e(u.c_str(), 256);
  CHECK(e.ok);
}

// ---- the depth guard before cJSON (json_depth.h) --------------------------------------------------

#include <string>

#include "json_depth.h"

TEST(the_depth_guard_counts_nesting_outside_strings) {
  auto depth = [](const std::string& s) { return rdc_json_depth(s.data(), s.size()); };
  CHECK_EQ(depth(""), 0u);
  CHECK_EQ(depth("12"), 0u);
  CHECK_EQ(depth("{}"), 1u);
  CHECK_EQ(depth(R"({"a": [1, {"b": [[]]}], "c": {}})"), 5u);
  // Brackets inside strings, also after escaped quotes and backslashes, do not count.
  CHECK_EQ(depth(R"({"a": "[[[[{{{{", "b": "\"[[[", "c": "\\", "d": [1]})"), 2u);
  // 200 '[' (the review's crash) and a deep object chain.
  CHECK_EQ(depth(std::string(200, '[')), 200u);
  std::string chain;
  for (int k = 0; k < 40; ++k) chain += "{\"a\":";
  chain += "1";
  for (int k = 0; k < 40; ++k) chain += "}";
  CHECK_EQ(depth(chain), 40u);
  CHECK(depth(chain) > RDC_JSON_MAX_DEPTH);
  // Unbalanced closers never go below zero; an unterminated string ends the count.
  CHECK_EQ(depth("]]]["), 1u);
  CHECK_EQ(depth("[\"[[["), 1u);
  CHECK_EQ(rdc_json_depth(nullptr, 5), 0u);
  // A real program nests far below the limit.
  const char* prog = R"({"steps": [{"repeat": {"times": 2, "steps": [{"repeat": {"times": 2, "steps": [
      {"repeat": {"times": 2, "steps": [{"repeat": {"times": 2, "steps": [{"hold": {"time_s": 1}}]}}]}}]}}]}}]})";
  CHECK(rdc_json_depth(prog, std::strlen(prog)) <= 20u);
}
