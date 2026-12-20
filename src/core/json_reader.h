// A small JSON reader for the portable core: the text is split into tokens in memory the caller
// gives (no heap), then read by index. Used for automation programs (program.h); the firmware
// keeps cJSON for its API, but whatever the core must decide about a document (is this program
// valid?) is decided here, so it is tested on the PC.
//
//   JsonToken tok[512];
//   JsonDoc doc;
//   if (!doc.parse(text, len, tok, 512)) { doc.error() ... }
//   int steps = doc.find(0, "steps");            // token index, or -1
//   for (int k = doc.first(steps); k >= 0; k = doc.next(k)) { ... }   // array elements
//   for (int k = doc.first(0); k >= 0; k = doc.next_pair(k)) { key k, value k + 1 }   // object members
//
// Strict JSON (RFC 8259): one value at the top, no comments, no trailing commas, numbers in JSON
// syntax, strings with the standard escapes (\uXXXX, surrogate pairs included, becomes UTF-8 on
// reading). Nesting is limited to kMaxDepth, keys per object to kMaxKeys. Duplicate keys are refused, because which one would
// count is not defined.
#pragma once

#include <cstddef>
#include <cstdint>

namespace rdc {

enum class JsonType : uint8_t { object, array, string, number, boolean, null };
const char* json_type_name(JsonType t);  // "an object", "a list", "text", "a number", "true or false", "null"

struct JsonToken {
  JsonType type = JsonType::null;
  uint32_t start = 0;  // byte offsets into the text: strings without the quotes
  uint32_t end = 0;
  uint32_t size = 0;   // objects: members, arrays: elements
  uint32_t skip = 0;   // index of the first token after this value (and everything in it)
};

class JsonDoc {
 public:
  static constexpr int kMaxDepth = 24;  // a program's repeats nest 4 deep: 2 + 4 x 3 + 2 levels
  // Keys per object: the duplicate check compares each key with those before it, so this bounds
  // the work (a program's objects have at most 8 keys).
  static constexpr uint32_t kMaxKeys = 64;

  // Tokens for `text` (len bytes; it need not end in 0). False on a syntax error, too many tokens
  // or too deep a nesting: error() says what and where.
  bool parse(const char* text, size_t len, JsonToken* tokens, size_t max_tokens);
  const char* error() const { return error_; }
  size_t error_offset() const { return error_at_; }

  size_t count() const { return count_; }
  const JsonToken& tok(int k) const { return tokens_[k]; }
  JsonType type(int k) const { return tokens_[k].type; }

  // The value of `key` in the object at `obj`, or -1 (also when `obj` is not an object).
  int find(int obj, const char* key) const;
  // First element of an array, first key of an object; -1 when empty or not a container.
  int first(int container) const;
  // The next array element after element `k` of `container`... -1 at the end.
  int next(int k, int container) const;
  // The next key after the key `k` (its value is k + 1); -1 at the end.
  int next_pair(int k, int obj) const;

  // String token equals `s` (after unescaping).
  bool equals(int k, const char* s) const;
  // Unescaped string into out (always terminated). Returns false when it did not fit or `k` is
  // not a string.
  bool string(int k, char* out, size_t size) const;
  // A number token as a double (false for anything else).
  bool number(int k, double& out) const;
  bool boolean(int k, bool& out) const;

 private:
  bool fail(const char* what, size_t at);
  int add(JsonType t, size_t start, size_t end);
  bool parse_string(size_t& p, size_t& s, size_t& e);
  bool parse_number(size_t& p);
  bool parse_literal(size_t& p, const char* word);

  const char* text_ = nullptr;
  size_t len_ = 0;
  JsonToken* tokens_ = nullptr;
  size_t max_ = 0;
  size_t count_ = 0;
  char error_[96] = {};
  size_t error_at_ = 0;
};

}  // namespace rdc
