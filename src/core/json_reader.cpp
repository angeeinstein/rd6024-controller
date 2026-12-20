#include "json_reader.h"

#include <cstdlib>
#include <cstring>

#include "text_buf.h"

namespace rdc {

const char* json_type_name(JsonType t) {
  switch (t) {
    case JsonType::object: return "an object";
    case JsonType::array: return "a list";
    case JsonType::string: return "text";
    case JsonType::number: return "a number";
    case JsonType::boolean: return "true or false";
    case JsonType::null: return "null";
  }
  return "?";
}

namespace {

bool is_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }
bool is_digit(char c) { return c >= '0' && c <= '9'; }

int hex_value(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

bool hex4(const char* s, size_t avail, uint32_t& out) {
  if (avail < 4) return false;
  out = 0;
  for (int k = 0; k < 4; ++k) {
    const int h = hex_value(s[k]);
    if (h < 0) return false;
    out = out * 16 + static_cast<uint32_t>(h);
  }
  return true;
}

size_t utf8(uint32_t cp, char* out) {
  if (cp < 0x80) {
    out[0] = static_cast<char>(cp);
    return 1;
  }
  if (cp < 0x800) {
    out[0] = static_cast<char>(0xC0 | (cp >> 6));
    out[1] = static_cast<char>(0x80 | (cp & 0x3F));
    return 2;
  }
  if (cp < 0x10000) {
    out[0] = static_cast<char>(0xE0 | (cp >> 12));
    out[1] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out[2] = static_cast<char>(0x80 | (cp & 0x3F));
    return 3;
  }
  out[0] = static_cast<char>(0xF0 | (cp >> 18));
  out[1] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
  out[2] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
  out[3] = static_cast<char>(0x80 | (cp & 0x3F));
  return 4;
}

// The next decoded character of a string span (already checked by the parser) as UTF-8 bytes in
// out; advances i. Returns the byte count (0 at the end).
size_t decode_next(const char* s, size_t& i, size_t end, char* out) {
  if (i >= end) return 0;
  if (s[i] != '\\') {
    out[0] = s[i++];
    return 1;
  }
  const char e = s[i + 1];
  i += 2;
  switch (e) {
    case 'b': out[0] = '\b'; return 1;
    case 'f': out[0] = '\f'; return 1;
    case 'n': out[0] = '\n'; return 1;
    case 'r': out[0] = '\r'; return 1;
    case 't': out[0] = '\t'; return 1;
    case 'u': {
      uint32_t cp = 0;
      hex4(s + i, end - i, cp);
      i += 4;
      if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 <= end && s[i] == '\\' && s[i + 1] == 'u') {
        uint32_t lo = 0;
        if (hex4(s + i + 2, end - i - 2, lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
          cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
          i += 6;
        }
      }
      if (cp >= 0xD800 && cp <= 0xDFFF) cp = 0xFFFD;  // a lone surrogate
      return utf8(cp, out);
    }
    default: out[0] = e; return 1;  // \" \\ \/
  }
}

}  // namespace

bool JsonDoc::fail(const char* what, size_t at) {
  TextBuf(error_, sizeof error_).s(what).s(" (at byte ").i(static_cast<long long>(at)).s(")");
  error_at_ = at;
  return false;
}

int JsonDoc::add(JsonType t, size_t start, size_t end) {
  if (count_ >= max_) return -1;
  JsonToken& k = tokens_[count_];
  k = JsonToken();
  k.type = t;
  k.start = static_cast<uint32_t>(start);
  k.end = static_cast<uint32_t>(end);
  return static_cast<int>(count_++);
}

bool JsonDoc::parse_string(size_t& p, size_t& s, size_t& e) {
  // p is at the opening quote.
  s = ++p;
  while (p < len_) {
    const unsigned char c = static_cast<unsigned char>(text_[p]);
    if (c == '"') {
      e = p++;
      return true;
    }
    if (c < 0x20) return fail("A control character inside text", p);
    if (c == '\\') {
      if (p + 1 >= len_) break;
      const char x = text_[p + 1];
      if (x == 'u') {
        uint32_t cp = 0;
        if (!hex4(text_ + p + 2, len_ - (p + 2), cp)) return fail("A \\u escape needs four hex digits", p);
        p += 6;
        continue;
      }
      if (std::strchr("\"\\/bfnrt", x) == nullptr || x == '\0') return fail("An unknown escape in text", p);
      p += 2;
      continue;
    }
    ++p;
  }
  return fail("Text without its closing quote", s - 1);
}

bool JsonDoc::parse_number(size_t& p) {
  const size_t s = p;
  if (p < len_ && text_[p] == '-') ++p;
  if (p >= len_ || !is_digit(text_[p])) return fail("Not a number", s);
  if (text_[p] == '0') {
    ++p;
  } else {
    while (p < len_ && is_digit(text_[p])) ++p;
  }
  if (p < len_ && text_[p] == '.') {
    ++p;
    if (p >= len_ || !is_digit(text_[p])) return fail("A number needs digits after the point", s);
    while (p < len_ && is_digit(text_[p])) ++p;
  }
  if (p < len_ && (text_[p] == 'e' || text_[p] == 'E')) {
    ++p;
    if (p < len_ && (text_[p] == '+' || text_[p] == '-')) ++p;
    if (p >= len_ || !is_digit(text_[p])) return fail("A number needs digits in its exponent", s);
    while (p < len_ && is_digit(text_[p])) ++p;
  }
  return true;
}

bool JsonDoc::parse_literal(size_t& p, const char* word) {
  const size_t n = std::strlen(word);
  if (p + n > len_ || std::memcmp(text_ + p, word, n) != 0) return fail("Unexpected characters", p);
  p += n;
  return true;
}

bool JsonDoc::parse(const char* text, size_t len, JsonToken* tokens, size_t max_tokens) {
  text_ = text;
  len_ = len;
  tokens_ = tokens;
  max_ = max_tokens;
  count_ = 0;
  error_[0] = '\0';
  error_at_ = 0;
  if (text == nullptr || tokens == nullptr || max_tokens == 0) return fail("Nothing to read", 0);

  // An explicit stack instead of recursion: the containers that are open.
  int stack[kMaxDepth];
  int depth = 0;
  size_t p = 0;
  bool want_value = true;  // a value comes next (else: a comma or the end of a container)
  auto skip_ws = [&] {
    while (p < len_ && is_ws(text_[p])) ++p;
  };
  for (;;) {
    skip_ws();
    if (want_value) {
      if (p >= len_) return fail("The text ends too early", p);
      const char c = text_[p];
      int t = -1;
      if (c == '{' || c == '[') {
        if (depth >= kMaxDepth) return fail("Nested too deep", p);
        t = add(c == '{' ? JsonType::object : JsonType::array, p, p);
        if (t < 0) return fail("Too many values", p);
        stack[depth++] = t;
        ++p;
        skip_ws();
        if (p < len_ && text_[p] == (c == '{' ? '}' : ']')) {
          ++p;
          tokens_[t].end = static_cast<uint32_t>(p);
          tokens_[t].skip = static_cast<uint32_t>(count_);
          --depth;
          want_value = false;
        } else if (c == '{') {
          // The first key.
          if (p >= len_ || text_[p] != '"') return fail("A key in quotes expected", p);
          size_t s = 0, e = 0;
          if (!parse_string(p, s, e)) return false;
          const int key = add(JsonType::string, s, e);
          if (key < 0) return fail("Too many values", p);
          tokens_[key].skip = static_cast<uint32_t>(count_);
          skip_ws();
          if (p >= len_ || text_[p] != ':') return fail("A colon after the key expected", p);
          ++p;
          want_value = true;
        }
        continue;
      }
      if (c == '"') {
        size_t s = 0, e = 0;
        if (!parse_string(p, s, e)) return false;
        t = add(JsonType::string, s, e);
      } else if (c == '-' || is_digit(c)) {
        const size_t s = p;
        if (!parse_number(p)) return false;
        t = add(JsonType::number, s, p);
      } else if (c == 't' || c == 'f') {
        const size_t s = p;
        if (!parse_literal(p, c == 't' ? "true" : "false")) return false;
        t = add(JsonType::boolean, s, p);
      } else if (c == 'n') {
        const size_t s = p;
        if (!parse_literal(p, "null")) return false;
        t = add(JsonType::null, s, p);
      } else {
        return fail("A value expected", p);
      }
      if (t < 0) return fail("Too many values", p);
      tokens_[t].skip = static_cast<uint32_t>(count_);
      want_value = false;
      continue;
    }
    // After a value: count it in its container, then a comma, the container's end, or the end.
    if (depth == 0) {
      if (p != len_) return fail("More text after the end", p);
      return true;
    }
    const int top = stack[depth - 1];
    JsonToken& ct = tokens_[top];
    const bool obj = ct.type == JsonType::object;
    // The value just closed belongs to `top` (members of an object count once per key/value).
    ++ct.size;
    if (p >= len_) return fail("The text ends too early", p);
    if (text_[p] == ',') {
      ++p;
      if (obj && ct.size >= kMaxKeys) return fail("An object with more than 64 keys", p);
      if (obj) {
        skip_ws();
        if (p >= len_ || text_[p] != '"') return fail("A key in quotes expected", p);
        size_t s = 0, e = 0;
        if (!parse_string(p, s, e)) return false;
        const int key = add(JsonType::string, s, e);
        if (key < 0) return fail("Too many values", p);
        tokens_[key].skip = static_cast<uint32_t>(count_);
        // Duplicate keys are refused.
        for (int k = first(top); k >= 0 && k != key; k = static_cast<int>(tokens_[k + 1].skip)) {
          bool same = true;
          size_t i = tokens_[k].start, j = s;
          char a[4], b[4];
          for (;;) {
            const size_t na = decode_next(text_, i, tokens_[k].end, a);
            const size_t nb = decode_next(text_, j, e, b);
            if (na != nb || (na > 0 && std::memcmp(a, b, na) != 0)) {
              same = false;
              break;
            }
            if (na == 0) break;
          }
          if (same) return fail("A key appears twice", s);
        }
        skip_ws();
        if (p >= len_ || text_[p] != ':') return fail("A colon after the key expected", p);
        ++p;
      }
      want_value = true;
      continue;
    }
    if (text_[p] == (obj ? '}' : ']')) {
      ++p;
      ct.end = static_cast<uint32_t>(p);
      ct.skip = static_cast<uint32_t>(count_);
      --depth;
      continue;  // want_value stays false: the container is a value of its parent
    }
    return fail(obj ? "A comma or } expected" : "A comma or ] expected", p);
  }
}

int JsonDoc::first(int c) const {
  if (c < 0 || static_cast<size_t>(c) >= count_) return -1;
  const JsonToken& t = tokens_[c];
  if ((t.type != JsonType::object && t.type != JsonType::array) || t.size == 0) return -1;
  return c + 1;
}

int JsonDoc::next(int k, int container) const {
  const uint32_t n = tokens_[k].skip;
  return n < tokens_[container].skip ? static_cast<int>(n) : -1;
}

int JsonDoc::next_pair(int k, int obj) const {
  const uint32_t n = tokens_[k + 1].skip;
  return n < tokens_[obj].skip ? static_cast<int>(n) : -1;
}

int JsonDoc::find(int obj, const char* key) const {
  if (obj < 0 || static_cast<size_t>(obj) >= count_ || tokens_[obj].type != JsonType::object) return -1;
  for (int k = first(obj); k >= 0; k = next_pair(k, obj))
    if (equals(k, key)) return k + 1;
  return -1;
}

bool JsonDoc::equals(int k, const char* s) const {
  if (k < 0 || tokens_[k].type != JsonType::string || s == nullptr) return false;
  size_t i = tokens_[k].start;
  const size_t end = tokens_[k].end;
  char buf[4];
  for (;;) {
    const size_t n = decode_next(text_, i, end, buf);
    if (n == 0) return *s == '\0';
    if (std::strncmp(s, buf, n) != 0 || std::memchr(s, '\0', n) != nullptr) return false;
    s += n;
  }
}

bool JsonDoc::string(int k, char* out, size_t size) const {
  if (size == 0) return false;
  out[0] = '\0';
  if (k < 0 || tokens_[k].type != JsonType::string) return false;
  size_t i = tokens_[k].start, o = 0;
  const size_t end = tokens_[k].end;
  char buf[4];
  for (;;) {
    const size_t n = decode_next(text_, i, end, buf);
    if (n == 0) break;
    if (o + n >= size) {
      out[o] = '\0';
      return false;
    }
    std::memcpy(out + o, buf, n);
    o += n;
  }
  out[o] = '\0';
  return true;
}

bool JsonDoc::number(int k, double& out) const {
  if (k < 0 || tokens_[k].type != JsonType::number) return false;
  const size_t n = tokens_[k].end - tokens_[k].start;
  char buf[40];
  if (n == 0 || n >= sizeof buf) return false;
  std::memcpy(buf, text_ + tokens_[k].start, n);
  buf[n] = '\0';
  char* endp = nullptr;
  out = std::strtod(buf, &endp);
  return endp == buf + n;
}

bool JsonDoc::boolean(int k, bool& out) const {
  if (k < 0 || tokens_[k].type != JsonType::boolean) return false;
  out = text_[tokens_[k].start] == 't';
  return true;
}

}  // namespace rdc
