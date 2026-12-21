// A small JSON writer for the portable core: builds one document in a buffer the caller gives (no
// heap). Used for the MQTT payloads, the Home Assistant discovery configs and the webhook body.
//
//   char buf[512];
//   JsonWriter w(buf, sizeof buf);
//   w.begin_object();
//   w.num("v", reading, 3);          // std::nullopt or not finite -> null (never 0)
//   w.str("name", name);             // nullptr -> null
//   w.begin_object("limits"); ... w.end();
//   w.end();
//   if (!w.ok()) { ... did not fit ... }
//
// Text is escaped as RFC 8259 requires (", \, control characters). Bytes that are not valid UTF-8
// become U+FFFD, so the document is always valid JSON for a strict reader (Home Assistant's
// Python json.loads refuses invalid UTF-8). Numbers are rounded to the given decimals and written
// without trailing zeros ("12", "12.5", "0.125"); -0 is written as 0.
//
// After an overflow or a misuse (a key in a list, a value without a key in an object, too deep,
// end() without begin) ok() is false and the text is cut; the caller treats it as not built.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

namespace rdc {

class JsonWriter {
 public:
  static constexpr int kMaxDepth = 8;

  JsonWriter(char* buf, size_t size);

  // Containers: `key` names the member inside an object; nullptr inside a list and at the top.
  JsonWriter& begin_object(const char* key = nullptr);
  JsonWriter& begin_array(const char* key = nullptr);
  JsonWriter& end();  // closes the innermost container

  JsonWriter& str(const char* key, const char* value);  // nullptr -> null
  // `value` of `len` bytes (it need not end in 0).
  JsonWriter& str_n(const char* key, const char* value, size_t len);
  // Rounded to `decimals` (0..6). nullopt, NaN and inf -> null.
  JsonWriter& num(const char* key, std::optional<double> value, int decimals);
  JsonWriter& integer(const char* key, long long value);
  JsonWriter& uinteger(const char* key, unsigned long long value);
  JsonWriter& boolean(const char* key, std::optional<bool> value);  // nullopt -> null
  JsonWriter& null(const char* key);

  bool ok() const { return ok_ && depth_ == 0; }
  bool failed() const { return !ok_; }
  size_t length() const { return len_; }
  const char* c_str() const { return buf_; }

 private:
  bool member(const char* key);  // writes the comma and the key; false on misuse
  void put(char c);
  void puts(const char* s);
  void put_escaped(const char* s, size_t len);
  void put_number(double value, int decimals);
  void put_uint(unsigned long long v);

  char* buf_;
  size_t size_;
  size_t len_ = 0;
  bool ok_ = true;
  int depth_ = 0;
  bool is_object_[kMaxDepth] = {};
  bool has_member_[kMaxDepth] = {};
  bool top_written_ = false;
};

}  // namespace rdc
