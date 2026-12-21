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

}  // namespace rdc::mqtt
