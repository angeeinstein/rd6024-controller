#include "mqtt_commands.h"

#include <cmath>
#include <cstdlib>
#include <cstring>

#include "text_buf.h"

namespace rdc::mqtt {

namespace {

enum class Which : uint8_t { output, v_set, i_set, stop, stop_release, unknown };

struct Named {
  const char* suffix;
  Which which;
};
constexpr Named kCommands[] = {
    {"output", Which::output}, {"v_set", Which::v_set},
    {"i_set", Which::i_set},   {"stop", Which::stop},
    {"stop_release", Which::stop_release},
};

bool equals(const char* a, size_t alen, const char* b) {
  const size_t n = std::strlen(b);
  return alen == n && std::memcmp(a, b, n) == 0;
}

CommandResult refuse(const char* a, const char* b = nullptr, const char* c = nullptr) {
  CommandResult r;
  r.status = CommandStatus::refused;
  TextBuf t(r.message.data(), r.message.size());
  t.s(a);
  if (b != nullptr) t.s(b);
  if (c != nullptr) t.s(c);
  return r;
}

CommandResult accept(CommandKind kind, float value = 0) {
  CommandResult r;
  r.status = CommandStatus::accepted;
  r.command.kind = kind;
  r.command.value = value;
  return r;
}

// JSON number syntax: -?(0|[1-9][0-9]*)(\.[0-9]+)?([eE][+-]?[0-9]+)?
bool json_number_syntax(const char* s, size_t n) {
  size_t k = 0;
  if (k < n && s[k] == '-') ++k;
  if (k >= n) return false;
  if (s[k] == '0') {
    ++k;
  } else if (s[k] >= '1' && s[k] <= '9') {
    while (k < n && s[k] >= '0' && s[k] <= '9') ++k;
  } else {
    return false;
  }
  if (k < n && s[k] == '.') {
    ++k;
    const size_t d = k;
    while (k < n && s[k] >= '0' && s[k] <= '9') ++k;
    if (k == d) return false;
  }
  if (k < n && (s[k] == 'e' || s[k] == 'E')) {
    ++k;
    if (k < n && (s[k] == '+' || s[k] == '-')) ++k;
    const size_t d = k;
    while (k < n && s[k] >= '0' && s[k] <= '9') ++k;
    if (k == d) return false;
  }
  return k == n;
}

CommandResult parse_number(CommandKind kind, const char* what, const char* p, size_t len) {
  if (len == 0) return refuse("set/", what, " needs a number; the message was empty.");
  if (len > kCommandPayloadMax) {
    return refuse("set/", what, " needs a plain number; the message is too long to be one.");
  }
  if (!json_number_syntax(p, len)) {
    return refuse("set/", what,
                  " needs a plain number such as 12.5 (a point for decimals, no unit, no spaces).");
  }
  char buf[kCommandPayloadMax + 1];
  std::memcpy(buf, p, len);
  buf[len] = '\0';
  char* end = nullptr;
  const double v = std::strtod(buf, &end);
  if (end != buf + len || !std::isfinite(v) || std::fabs(v) > 1e6) {
    return refuse("set/", what, " needs a number within the supply's range.");
  }
  if (v < 0) return refuse("set/", what, " cannot be negative.");
  return accept(kind, static_cast<float>(v == 0 ? 0.0 : v));  // -0 becomes 0
}

}  // namespace

const char* command_name(CommandKind k) {
  switch (k) {
    case CommandKind::output_on: return "output ON";
    case CommandKind::output_off: return "output OFF";
    case CommandKind::v_set: return "v_set";
    case CommandKind::i_set: return "i_set";
    case CommandKind::stop: return "stop";
    case CommandKind::stop_release: return "stop_release";
  }
  return "stop";
}

CommandResult parse_command(const char* root, const char* topic, size_t topic_len,
                            const void* payload, size_t len, bool retained, bool commands_on) {
  if (root == nullptr || topic == nullptr) return CommandResult{};
  const size_t rlen = std::strlen(root);
  static const char kSet[] = "/set/";
  const size_t slen = sizeof kSet - 1;
  if (rlen == 0 || topic_len <= rlen + slen || std::memcmp(topic, root, rlen) != 0 ||
      std::memcmp(topic + rlen, kSet, slen) != 0) {
    return CommandResult{};  // not ours
  }
  const char* name = topic + rlen + slen;
  const size_t nlen = topic_len - rlen - slen;
  Which which = Which::unknown;
  for (const Named& c : kCommands) {
    if (equals(name, nlen, c.suffix)) which = c.which;
  }
  const char* p = static_cast<const char*>(payload);
  if (p == nullptr) len = 0;

  // STOP first: it always works, whatever the payload, the retain flag or the settings.
  if (which == Which::stop) return accept(CommandKind::stop);

  if (which == Which::unknown) {
    return refuse("Unknown MQTT command topic: the commands are set/output, set/v_set, set/i_set, "
                  "set/stop and set/stop_release.");
  }

  if (which == Which::output) {
    if (equals(p, len, "OFF")) return accept(CommandKind::output_off);  // always safe
    if (!equals(p, len, "ON")) {
      return refuse("set/output takes ON or OFF (in capitals).");
    }
  } else if (which == Which::stop_release) {
    if (!equals(p, len, "PRESS")) return refuse("set/stop_release takes PRESS.");
  }

  // Everything from here could make the supply do more: the settings and the retain flag count.
  if (!commands_on) {
    return refuse("MQTT commands are off: only set/output OFF and set/stop are accepted. An admin "
                  "can turn them on in the MQTT settings.");
  }
  const char* label = which == Which::output         ? "output ON"
                      : which == Which::v_set        ? "v_set"
                      : which == Which::i_set        ? "i_set"
                                                     : "stop_release";
  if (retained) {
    return refuse("Ignored a retained ", label,
                  " command: a stored command is never run when the controller connects. Publish "
                  "commands without the retain flag.");
  }
  switch (which) {
    case Which::output: return accept(CommandKind::output_on);
    case Which::stop_release: return accept(CommandKind::stop_release);
    case Which::v_set: return parse_number(CommandKind::v_set, "v_set", p, len);
    case Which::i_set: return parse_number(CommandKind::i_set, "i_set", p, len);
    default: break;
  }
  return refuse("Unknown MQTT command.");
}

CommandResult check_age(const CommandResult& r, int64_t age_ms) {
  if (!r.ok() || age_ms <= kCommandMaxAgeMs) return r;
  const CommandKind k = r.command.kind;
  if (k == CommandKind::output_off || k == CommandKind::stop) return r;
  CommandResult out = refuse("Ignored a late ", command_name(k),
                             " command: it waited more than 2 s to run, so it may no longer be "
                             "meant. Send it again.");
  out.command = r.command;
  return out;
}

CommandResult check_stop_order(const CommandResult& r, bool stopped_since) {
  if (!r.ok() || !stopped_since) return r;
  const CommandKind k = r.command.kind;
  if (k == CommandKind::output_off || k == CommandKind::stop) return r;
  CommandResult out = refuse("Ignored a ", command_name(k),
                             " command that arrived before a STOP: STOP always wins. Send it "
                             "again if it is still meant.");
  out.command = r.command;
  return out;
}

Setpoints to_setpoints(const Command& c) {
  Setpoints s;
  switch (c.kind) {
    case CommandKind::output_on: s.on = true; break;
    case CommandKind::output_off: s.on = false; break;
    case CommandKind::v_set: s.v_set = c.value; break;
    case CommandKind::i_set: s.i_set = c.value; break;
    case CommandKind::stop:
    case CommandKind::stop_release: break;
  }
  return s;
}

}  // namespace rdc::mqtt
