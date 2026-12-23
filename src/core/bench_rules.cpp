#include "bench_rules.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "text_buf.h"

namespace rdc::bench {

namespace {

bool refuse(char* err, size_t size, const char* text) {
  if (err != nullptr && size > 0) TextBuf(err, size).s(text);
  return false;
}

bool starts(const char* s, const char* prefix) {
  return std::strncmp(s, prefix, std::strlen(prefix)) == 0;
}

bool host_char(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
         c == '-' || c == '_';
}

bool hex_char(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

}  // namespace

bool normalize_hub(const char* typed, char* out, size_t size, char* err, size_t err_size) {
  if (out == nullptr || size == 0) return false;
  out[0] = '\0';
  if (typed == nullptr || typed[0] == '\0') {
    return refuse(err, err_size, "The Benchlink address is missing, such as wss://benchlink.example.com.");
  }
  for (const char* p = typed; *p != '\0'; ++p) {
    if (*p <= ' ' || *p > '~') {
      return refuse(err, err_size, "The Benchlink address may not have spaces or special characters.");
    }
  }
  const char* scheme = "wss://";
  const char* rest = typed;
  if (starts(typed, "wss://")) {
    rest = typed + 6;
  } else if (starts(typed, "https://")) {
    rest = typed + 8;
  } else if (starts(typed, "ws://")) {
    scheme = "ws://";
    rest = typed + 5;
  } else if (starts(typed, "http://")) {
    scheme = "ws://";
    rest = typed + 7;
  } else if (std::strstr(typed, "://") != nullptr) {
    return refuse(err, err_size, "The Benchlink address must start with wss:// or https://.");
  }
  if (std::strchr(rest, '@') != nullptr || std::strchr(rest, '?') != nullptr ||
      std::strchr(rest, '#') != nullptr) {
    return refuse(err, err_size,
                  "The Benchlink address must be only the address: the device ID and the key have their "
                  "own fields.");
  }
  // The host.
  const char* p = rest;
  if (*p == '[') {
    ++p;
    const char* first = p;
    while (hex_char(*p) || *p == ':' || *p == '.') ++p;
    if (p == first || *p != ']') {
      return refuse(err, err_size, "An IPv6 address must be in brackets, such as ws://[fd00::1].");
    }
    ++p;
  } else {
    while (host_char(*p)) ++p;
    if (p == rest) {
      return refuse(err, err_size, "The Benchlink address needs a host name, such as benchlink.example.com.");
    }
  }
  if (*p == ':') {
    ++p;
    uint32_t port = 0;
    const char* first = p;
    while (*p >= '0' && *p <= '9' && p - first < 6) port = port * 10 + static_cast<uint32_t>(*p++ - '0');
    if (p == first || port == 0 || port > 65535 || (*p != '\0' && *p != '/')) {
      return refuse(err, err_size, "The port in the Benchlink address must be a number from 1 to 65535.");
    }
  }
  if (*p != '\0' && *p != '/') {
    return refuse(err, err_size, "The host name in the Benchlink address may only have letters, digits, dots, - and _.");
  }
  size_t n = std::strlen(rest);
  while (n > 0 && rest[n - 1] == '/') --n;  // "https://host/" is the host
  const size_t s = std::strlen(scheme);
  if (s + n > kHubMax || s + n >= size) {
    return refuse(err, err_size, "The Benchlink address is longer than 200 characters.");
  }
  std::memcpy(out, scheme, s);
  std::memcpy(out + s, rest, n);
  out[s + n] = '\0';
  return true;
}

bool hub_is_plain(const char* hub) { return hub != nullptr && starts(hub, "ws://"); }

bool check_device_id(const char* id, char* err, size_t err_size) {
  const size_t n = id != nullptr ? std::strlen(id) : 0;
  bool ok = n >= 1 && n <= kDeviceMax;
  for (size_t k = 0; ok && k < n; ++k) {
    const char c = id[k];
    ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || (k > 0 && (c == '_' || c == '-'));
  }
  return ok || refuse(err, err_size,
                      "The device ID has 1 to 64 lowercase letters, digits, _ and -, exactly as in the "
                      "Benchlink dashboard.");
}

bool check_key(const char* key, char* err, size_t err_size) {
  const size_t n = key != nullptr ? std::strlen(key) : 0;
  bool ok = n >= 8 && n <= kKeyMax;
  for (size_t k = 0; ok && k < n; ++k) ok = key[k] > ' ' && key[k] <= '~';
  return ok || refuse(err, err_size,
                      "The device key has 8 to 128 characters without spaces. Copy it from the Benchlink "
                      "dashboard.");
}

bool parse_pair_code(const char* typed, char out[kPairCodeLen + 1], char* err, size_t err_size) {
  size_t n = 0;
  bool ok = true;
  for (const char* p = typed; *p != '\0' && ok; ++p) {
    if (*p == ' ' || *p == '-') continue;
    ok = *p >= '0' && *p <= '9' && n < kPairCodeLen;
    if (ok) out[n++] = *p;
  }
  out[n] = '\0';
  if (ok && n == kPairCodeLen) return true;
  out[0] = '\0';
  return refuse(err, err_size, "The code has 8 digits, such as 1234 5678.");
}

bool check_off_after(uint32_t seconds, char* err, size_t err_size) {
  return seconds == 0 || (seconds >= kOffAfterMinS && seconds <= kOffAfterMaxS) ||
         refuse(err, err_size, "The time until the output is switched off must be 10 s to 24 h, or empty for never.");
}

void AwayRule::configure(int64_t now_ms, bool enabled, uint32_t off_after_s) {
  const int64_t after = static_cast<int64_t>(off_after_s) * 1000;
  const bool on = enabled && off_after_s > 0;
  if (on == on_ && after == after_ms_) return;
  on_ = on;
  after_ms_ = after;
  since_ms_ = now_ms;
  fired_ = false;
}

bool AwayRule::due(int64_t now_ms, bool connected) {
  if (connected) {
    since_ms_ = now_ms;
    fired_ = false;
    return false;
  }
  return on_ && !fired_ && now_ms - since_ms_ >= after_ms_;
}

AwayOff::Act AwayOff::step(int64_t now_ms, bool connected, const Supply& s) {
  if (!rule_.due(now_ms, connected || s.local)) {
    due_ms_ = asked_ms_ = -1;
    told_ = false;
    return Act::none;
  }
  if (due_ms_ < 0) due_ms_ = now_ms;
  if (s.answers && s.off && !s.engine && s.settled) {
    const bool ours = asked_ms_ >= 0;
    rule_.done();
    return ours ? Act::confirmed : Act::none;  // it was off already: nothing to tell
  }
  if (!told_ && now_ms - due_ms_ >= kRetryMs) {
    told_ = true;
    return Act::alarm;
  }
  // Without an answering supply an "off" would only be lost: it is given as soon as it answers.
  if (!s.answers || (asked_ms_ >= 0 && now_ms - asked_ms_ < kRetryMs)) return Act::none;
  asked_ms_ = now_ms;
  return Act::switch_off;
}

void TripLatch::on_status(std::optional<Protection> now, std::optional<bool> on, bool settled) {
  if (!now) return;
  if (*now != Protection::none) {
    latched_ = *now;
  } else if (on && (*on || (resetting_ && settled))) {
    latched_ = Protection::none;
  }
  if (settled) resetting_ = false;
}

bool WaitRule::step(int64_t now_ms, std::optional<float> v) {
  const bool ok = v && std::isfinite(*v) && (!above || *v > *above) && (!below || *v < *below);
  if (!ok) {
    since_ms_ = -1;
    return false;
  }
  if (now_ms - last_ms_ > kGapMs) since_ms_ = -1;
  last_ms_ = now_ms;
  if (since_ms_ >= 0 && within) {
    const float lo = std::min(lo_, *v), hi = std::max(hi_, *v);
    // One step of the reading is a little more than that as a float: 12.01 - 12.00 > 0.01.
    if (hi - lo > *within * 1.001f + 1e-5f) since_ms_ = -1;
    lo_ = lo;
    hi_ = hi;
  }
  if (since_ms_ < 0) {
    since_ms_ = now_ms;
    lo_ = hi_ = *v;
  }
  return now_ms - since_ms_ >= for_ms;
}

}  // namespace rdc::bench
