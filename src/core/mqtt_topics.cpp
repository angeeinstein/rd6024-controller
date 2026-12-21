#include "mqtt_topics.h"

#include <cstring>

#include "text_buf.h"

namespace rdc::mqtt {

namespace {

bool id_char(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
         c == '_';
}

char lower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

bool prefixed_id(const char* prefix, const char* device_id, char* out, size_t size) {
  if (out == nullptr || size == 0) return false;
  out[0] = '\0';
  if (!device_id_ok(device_id)) return false;
  const size_t p = std::strlen(prefix);
  const size_t n = std::strlen(device_id);
  if (p + n + 1 > size) return false;
  std::memcpy(out, prefix, p);
  for (size_t k = 0; k < n; ++k) out[p + k] = lower(device_id[k]);
  out[p + n] = '\0';
  return true;
}

void say(char* err, size_t size, const char* a, const char* what, const char* b) {
  if (err == nullptr || size == 0) return;
  TextBuf t(err, size);
  t.s(a).s(what).s(b);
}

}  // namespace

const char* topic_suffix(Topic t) {
  switch (t) {
    case Topic::status: return "status";
    case Topic::state: return "state";
    case Topic::charge: return "charge";
    case Topic::run: return "run";
    case Topic::recording: return "recording";
    case Topic::event: return "event";
    case Topic::set_output: return "set/output";
    case Topic::set_v_set: return "set/v_set";
    case Topic::set_i_set: return "set/i_set";
    case Topic::set_stop: return "set/stop";
    case Topic::set_stop_release: return "set/stop_release";
    case Topic::set_all: return "set/+";
  }
  return "status";
}

bool device_id_ok(const char* device_id) {
  if (device_id == nullptr || device_id[0] == '\0') return false;
  size_t n = 0;
  for (; device_id[n] != '\0'; ++n) {
    if (n >= kDeviceIdMax || !id_char(device_id[n])) return false;
  }
  return true;
}

bool default_root(const char* device_id, char* out, size_t size) {
  return prefixed_id("rd6024/", device_id, out, size);
}

bool client_id(const char* device_id, char* out, size_t size) {
  return prefixed_id("rd6024-", device_id, out, size);
}

bool check_root(const char* root, char* err, size_t err_size, const char* what) {
  if (err != nullptr && err_size > 0) err[0] = '\0';
  if (what == nullptr) what = "topic root";
  if (root == nullptr || root[0] == '\0') {
    say(err, err_size, "The ", what, " is empty.");
    return false;
  }
  const size_t n = std::strlen(root);
  if (n > kRootMax) {
    say(err, err_size, "The ", what, " is longer than 64 characters.");
    return false;
  }
  for (size_t k = 0; k < n; ++k) {
    if (root[k] == '+' || root[k] == '#') {
      say(err, err_size, "The ", what, " must not contain + or #: they are wildcards.");
      return false;
    }
  }
  for (size_t k = 0; k < n; ++k) {
    const unsigned char c = static_cast<unsigned char>(root[k]);
    if (c <= 0x20 || c >= 0x7F) {
      say(err, err_size, "The ", what,
          " may only use letters, digits and the signs of plain ASCII, without spaces.");
      return false;
    }
  }
  if (root[0] == '/') {
    say(err, err_size, "The ", what, " must not start with /.");
    return false;
  }
  if (root[n - 1] == '/') {
    say(err, err_size, "The ", what, " must not end with /.");
    return false;
  }
  if (std::strstr(root, "//") != nullptr) {
    say(err, err_size, "The ", what, " must not contain an empty level (//).");
    return false;
  }
  if (root[0] == '$') {
    say(err, err_size, "The ", what, " must not start with $: such topics belong to the broker.");
    return false;
  }
  return true;
}

bool topic(const char* root, Topic t, char* out, size_t size) {
  if (out == nullptr || size == 0) return false;
  out[0] = '\0';
  if (root == nullptr) return false;
  const char* suffix = topic_suffix(t);
  const size_t r = std::strlen(root);
  const size_t s = std::strlen(suffix);
  if (r + 1 + s + 1 > size) return false;
  std::memcpy(out, root, r);
  out[r] = '/';
  std::memcpy(out + r + 1, suffix, s);
  out[r + 1 + s] = '\0';
  return true;
}

namespace {

void say1(char* err, size_t size, const char* text) {
  if (err == nullptr || size == 0) return;
  TextBuf t(err, size);
  t.s(text);
}

bool host_char(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
         c == '-' || c == '_';
}

bool ipv6_char(char c) {
  return (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') || (c >= '0' && c <= '9') || c == ':' ||
         c == '.';
}

bool no_controls(const char* s, size_t max) {
  size_t n = 0;
  for (; s[n] != '\0'; ++n) {
    if (n >= max) return false;
    const unsigned char c = static_cast<unsigned char>(s[n]);
    if (c < 0x20 || c == 0x7F) return false;
  }
  return true;
}

}  // namespace

bool parse_broker(const char* url, Broker& out, char* err, size_t err_size) {
  out = Broker{};
  if (err != nullptr && err_size > 0) err[0] = '\0';
  if (url == nullptr || url[0] == '\0') {
    say1(err, err_size, "The broker address is missing, such as mqtt://192.168.1.10.");
    return false;
  }
  const size_t len = std::strlen(url);
  if (len > kBrokerMax) {
    say1(err, err_size, "The broker address is longer than 128 characters.");
    return false;
  }
  const char* p = nullptr;
  if (std::strncmp(url, "mqtt://", 7) == 0) {
    p = url + 7;
  } else if (std::strncmp(url, "mqtts://", 8) == 0) {
    p = url + 8;
    out.tls = true;
  } else {
    say1(err, err_size,
         "The broker address must start with mqtt:// (plain) or mqtts:// (TLS), such as "
         "mqtt://192.168.1.10.");
    return false;
  }
  if (std::strchr(p, '@') != nullptr) {
    say1(err, err_size,
         "Put the user name and the password in their own fields, not in the broker address.");
    return false;
  }
  // The host: up to ':' or '/', or an IPv6 address in brackets.
  const char* h = p;
  const char* h_end = nullptr;
  const char* rest = nullptr;
  if (*p == '[') {
    h = p + 1;
    const char* close = std::strchr(h, ']');
    if (close == nullptr || close == h) {
      say1(err, err_size, "An IPv6 address in the broker address must be in brackets, such as mqtt://[fd00::1].");
      return false;
    }
    for (const char* c = h; c < close; ++c) {
      if (!ipv6_char(*c)) {
        say1(err, err_size, "An IPv6 address in the broker address must be in brackets, such as mqtt://[fd00::1].");
        return false;
      }
    }
    h_end = close;
    rest = close + 1;
  } else {
    const char* c = p;
    while (*c != '\0' && *c != ':' && *c != '/') ++c;
    h_end = c;
    rest = c;
    if (h_end == h) {
      say1(err, err_size, "The broker address needs a host name or an IP address after the //.");
      return false;
    }
    for (const char* k = h; k < h_end; ++k) {
      if (!host_char(*k)) {
        say1(err, err_size,
             "The broker's host name may only have letters, digits, dots, - and _ (no spaces).");
        return false;
      }
    }
  }
  const size_t hn = static_cast<size_t>(h_end - h);
  if (hn > kBrokerHostMax) {
    say1(err, err_size, "The broker's host name is longer than 100 characters.");
    return false;
  }
  std::memcpy(out.host.data(), h, hn);
  out.host[hn] = '\0';
  out.port = out.tls ? 8883 : 1883;
  if (*rest == ':') {
    ++rest;
    uint32_t port = 0;
    size_t digits = 0;
    while (*rest >= '0' && *rest <= '9') {
      if (digits == 0 && *rest == '0') digits = 6;  // no leading zero: refused below
      port = port * 10 + static_cast<uint32_t>(*rest - '0');
      ++rest;
      if (++digits > 5) break;
    }
    if (digits == 0 || digits > 5 || port == 0 || port > 65535 || (*rest != '\0' && *rest != '/')) {
      out = Broker{};
      say1(err, err_size, "The broker port must be a number from 1 to 65535, such as mqtt://192.168.1.10:1883.");
      return false;
    }
    out.port = static_cast<uint16_t>(port);
  }
  if (*rest == '/') ++rest;
  if (*rest != '\0') {
    out = Broker{};
    say1(err, err_size, "The broker address must end after the host name and the port: no path.");
    return false;
  }
  return true;
}

bool check_user(const char* user, char* err, size_t err_size) {
  if (err != nullptr && err_size > 0) err[0] = '\0';
  if (user == nullptr || no_controls(user, kUserMax)) return true;
  say1(err, err_size, "The MQTT user name may have at most 64 characters and no control characters.");
  return false;
}

bool check_password(const char* password, char* err, size_t err_size) {
  if (err != nullptr && err_size > 0) err[0] = '\0';
  if (password == nullptr || no_controls(password, kPasswordMax)) return true;
  say1(err, err_size, "The MQTT password may have at most 64 characters and no control characters.");
  return false;
}

}  // namespace rdc::mqtt
