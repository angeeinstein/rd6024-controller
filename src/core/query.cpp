#include "query.h"

#include <cmath>
#include <cstdlib>
#include <cstring>

namespace rdc {

namespace {

int hex(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

}  // namespace

QueryStatus query_get(const char* query, const char* key, char* out, size_t size) {
  if (out != nullptr && size > 0) out[0] = '\0';
  if (query == nullptr || key == nullptr || out == nullptr || size == 0) return QueryStatus::absent;
  const size_t kl = std::strlen(key);
  for (const char* p = query; *p != '\0';) {
    const char* end = std::strchr(p, '&');
    const size_t n = end != nullptr ? static_cast<size_t>(end - p) : std::strlen(p);
    if (n > kl && std::strncmp(p, key, kl) == 0 && p[kl] == '=') {
      size_t o = 0;
      for (size_t i = kl + 1; i < n; ++i) {
        char c = p[i];
        if (c == '+') {
          c = ' ';
        } else if (c == '%' && i + 2 < n && hex(p[i + 1]) >= 0 && hex(p[i + 2]) >= 0) {
          c = static_cast<char>(hex(p[i + 1]) * 16 + hex(p[i + 2]));
          i += 2;
        }
        if (o + 1 >= size) {
          out[0] = '\0';
          return QueryStatus::too_long;
        }
        out[o++] = c;
      }
      out[o] = '\0';
      return QueryStatus::ok;
    }
    if (n == kl && std::strncmp(p, key, kl) == 0) return QueryStatus::absent;  // "key" without "="
    if (end == nullptr) break;
    p = end + 1;
  }
  return QueryStatus::absent;
}

QueryStatus query_number(const char* query, const char* key, double lo, double hi, double& out) {
  char v[40];
  const QueryStatus s = query_get(query, key, v, sizeof v);
  if (s != QueryStatus::ok) return s;
  char* end = nullptr;
  const double d = std::strtod(v, &end);
  if (end == v || *end != '\0' || !std::isfinite(d) || d < lo || d > hi) return QueryStatus::bad;
  out = d;
  return QueryStatus::ok;
}

}  // namespace rdc
