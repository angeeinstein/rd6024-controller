#include "json_writer.h"

#include <cmath>
#include <cstring>

#include "guard.h"  // format_number

namespace rdc {

namespace {

// Length of the valid UTF-8 sequence at s[0..len), or 0 when it is not valid (RFC 3629: no
// overlong forms, no surrogates, nothing above U+10FFFF).
size_t utf8_seq(const unsigned char* s, size_t len) {
  const unsigned char c = s[0];
  if (c < 0x80) return 1;
  size_t n = 0;
  unsigned char lo = 0x80, hi = 0xBF;  // allowed range of the second byte
  if (c >= 0xC2 && c <= 0xDF) {
    n = 2;
  } else if (c >= 0xE0 && c <= 0xEF) {
    n = 3;
    if (c == 0xE0) lo = 0xA0;
    if (c == 0xED) hi = 0x9F;
  } else if (c >= 0xF0 && c <= 0xF4) {
    n = 4;
    if (c == 0xF0) lo = 0x90;
    if (c == 0xF4) hi = 0x8F;
  } else {
    return 0;
  }
  if (len < n) return 0;
  if (s[1] < lo || s[1] > hi) return 0;
  for (size_t k = 2; k < n; ++k) {
    if ((s[k] & 0xC0) != 0x80) return 0;
  }
  return n;
}

}  // namespace

JsonWriter::JsonWriter(char* buf, size_t size) : buf_(buf), size_(size) {
  if (buf_ == nullptr || size_ == 0) {
    ok_ = false;
    size_ = 0;
    return;
  }
  buf_[0] = '\0';
}

void JsonWriter::put(char c) {
  if (!ok_) return;
  if (len_ + 1 >= size_) {
    ok_ = false;
    return;
  }
  buf_[len_++] = c;
  buf_[len_] = '\0';
}

void JsonWriter::puts(const char* s) {
  while (ok_ && *s) put(*s++);
}

void JsonWriter::put_escaped(const char* s, size_t len) {
  static const char kHex[] = "0123456789abcdef";
  put('"');
  const unsigned char* u = reinterpret_cast<const unsigned char*>(s);
  size_t k = 0;
  while (ok_ && k < len) {
    const unsigned char c = u[k];
    if (c == '"' || c == '\\') {
      put('\\');
      put(static_cast<char>(c));
      ++k;
    } else if (c < 0x20) {
      put('\\');
      switch (c) {
        case '\n': put('n'); break;
        case '\r': put('r'); break;
        case '\t': put('t'); break;
        case '\b': put('b'); break;
        case '\f': put('f'); break;
        default:
          puts("u00");
          put(kHex[c >> 4]);
          put(kHex[c & 0xF]);
      }
      ++k;
    } else if (c < 0x80) {
      put(static_cast<char>(c));
      ++k;
    } else {
      const size_t n = utf8_seq(u + k, len - k);
      if (n == 0) {
        puts("\\ufffd");
        ++k;
      } else {
        for (size_t j = 0; j < n; ++j) put(static_cast<char>(u[k + j]));
        k += n;
      }
    }
  }
  put('"');
}

void JsonWriter::put_number(double value, int decimals) {
  if (decimals < 0) decimals = 0;
  if (decimals > 6) decimals = 6;
  long long scale = 1;
  for (int d = 0; d < decimals; ++d) scale *= 10;
  const double x = value * static_cast<double>(scale);
  if (!(x > -9e15 && x < 9e15)) {
    // Too large to round through a long long: the short form of format_number ("1.235e+20"),
    // which is a valid JSON number.
    char tmp[32];
    format_number(static_cast<float>(value), tmp, sizeof tmp);
    puts(tmp);
    return;
  }
  long long r = std::llround(x);
  if (r < 0) {
    put('-');
    r = -r;
  }
  put_uint(static_cast<unsigned long long>(r / scale));
  long long frac = r % scale;
  if (frac == 0) return;
  int width = decimals;
  while (frac % 10 == 0) {  // drop trailing zeros
    frac /= 10;
    --width;
  }
  put('.');
  for (int d = width - 1; d >= 0; --d) {
    long long p = 1;
    for (int j = 0; j < d; ++j) p *= 10;
    put(static_cast<char>('0' + (frac / p) % 10));
  }
}

bool JsonWriter::member(const char* key) {
  if (!ok_) return false;
  if (depth_ == 0) {
    if (key != nullptr || top_written_) {
      ok_ = false;
      return false;
    }
    top_written_ = true;
    return true;
  }
  const int d = depth_ - 1;
  if (is_object_[d] != (key != nullptr)) {
    ok_ = false;  // a key in a list, or a value without a key in an object
    return false;
  }
  if (has_member_[d]) put(',');
  has_member_[d] = true;
  if (key != nullptr) {
    put_escaped(key, std::strlen(key));
    put(':');
  }
  return ok_;
}

JsonWriter& JsonWriter::begin_object(const char* key) {
  if (!member(key)) return *this;
  if (depth_ >= kMaxDepth) {
    ok_ = false;
    return *this;
  }
  is_object_[depth_] = true;
  has_member_[depth_] = false;
  ++depth_;
  put('{');
  return *this;
}

JsonWriter& JsonWriter::begin_array(const char* key) {
  if (!member(key)) return *this;
  if (depth_ >= kMaxDepth) {
    ok_ = false;
    return *this;
  }
  is_object_[depth_] = false;
  has_member_[depth_] = false;
  ++depth_;
  put('[');
  return *this;
}

JsonWriter& JsonWriter::end() {
  if (!ok_) return *this;
  if (depth_ == 0) {
    ok_ = false;
    return *this;
  }
  --depth_;
  put(is_object_[depth_] ? '}' : ']');
  return *this;
}

JsonWriter& JsonWriter::str(const char* key, const char* value) {
  if (value == nullptr) return null(key);
  return str_n(key, value, std::strlen(value));
}

JsonWriter& JsonWriter::str_n(const char* key, const char* value, size_t len) {
  if (value == nullptr) return null(key);
  if (member(key)) put_escaped(value, len);
  return *this;
}

JsonWriter& JsonWriter::num(const char* key, std::optional<double> value, int decimals) {
  if (!value || !std::isfinite(*value)) return null(key);
  if (member(key)) put_number(*value, decimals);
  return *this;
}

void JsonWriter::put_uint(unsigned long long v) {
  char digits[24];
  size_t n = 0;
  do {
    digits[n++] = static_cast<char>('0' + v % 10);
    v /= 10;
  } while (v > 0);
  while (n > 0) put(digits[--n]);
}

JsonWriter& JsonWriter::integer(const char* key, long long value) {
  if (!member(key)) return *this;
  if (value < 0) {
    put('-');
    // -(value + 1) + 1 avoids the overflow of -LLONG_MIN.
    put_uint(static_cast<unsigned long long>(-(value + 1)) + 1u);
  } else {
    put_uint(static_cast<unsigned long long>(value));
  }
  return *this;
}

JsonWriter& JsonWriter::uinteger(const char* key, unsigned long long value) {
  if (member(key)) put_uint(value);
  return *this;
}

JsonWriter& JsonWriter::boolean(const char* key, std::optional<bool> value) {
  if (!value) return null(key);
  if (member(key)) puts(*value ? "true" : "false");
  return *this;
}

JsonWriter& JsonWriter::null(const char* key) {
  if (member(key)) puts("null");
  return *this;
}

}  // namespace rdc
