#include "remote.h"

#include <cstring>

namespace rdc {

const char* remote_mode_name(RemoteMode m) {
  switch (m) {
    case RemoteMode::off: return "off";
    case RemoteMode::read: return "read";
    case RemoteMode::control: return "control";
  }
  return "off";
}

bool parse_remote_mode(const char* text, RemoteMode& out) {
  if (text == nullptr) return false;
  if (std::strcmp(text, "off") == 0) {
    out = RemoteMode::off;
  } else if (std::strcmp(text, "read") == 0) {
    out = RemoteMode::read;
  } else if (std::strcmp(text, "control") == 0) {
    out = RemoteMode::control;
  } else {
    return false;
  }
  return true;
}

RemoteResult RemoteResult::make(RemoteOutcome o, const char* sentence) {
  RemoteResult r;
  r.outcome = o;
  if (sentence != nullptr) {
    size_t k = 0;
    while (sentence[k] != '\0' && k + 1 < r.text.size()) {
      r.text[k] = sentence[k];
      ++k;
    }
    r.text[k] = '\0';
  }
  return r;
}

bool SettingsRequest::empty() const {
  for (const auto& v : value) {
    if (v) return false;
  }
  return true;
}

uint16_t settings_register_max(size_t index) {
  switch (index) {
    case 5: return 15;  // language
    case 6: return 5;   // backlight
    default: return 1;  // take ok, take out, boot power, buzzer, logo
  }
}

namespace {
int month_days(int y, int m) {
  static const int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) return 29;
  return kDays[m - 1];
}
}  // namespace

bool clock_valid(const ClockValue& c) {
  return c.year >= 2000 && c.year <= 2099 && c.month >= 1 && c.month <= 12 && c.day >= 1 &&
         c.day <= month_days(c.year, c.month) && c.hour <= 23 && c.minute <= 59 && c.second <= 59;
}

ClockValue clock_advance(const ClockValue& c, int64_t seconds) {
  if (!clock_valid(c) || seconds <= 0) return c;
  if (seconds > 400LL * 86400) seconds = 400LL * 86400;
  int64_t sec_of_day = c.hour * 3600LL + c.minute * 60LL + c.second + seconds;
  int64_t days = sec_of_day / 86400;
  sec_of_day %= 86400;
  ClockValue r = c;
  r.hour = static_cast<uint16_t>(sec_of_day / 3600);
  r.minute = static_cast<uint16_t>((sec_of_day / 60) % 60);
  r.second = static_cast<uint16_t>(sec_of_day % 60);
  int y = c.year, m = c.month, d = c.day;
  while (days > 0) {
    const int left = month_days(y, m) - d;  // days to the end of this month
    if (days <= left) {
      d += static_cast<int>(days);
      days = 0;
    } else {
      days -= left + 1;
      d = 1;
      if (++m > 12) {
        m = 1;
        ++y;
      }
    }
  }
  r.year = static_cast<uint16_t>(y);
  r.month = static_cast<uint16_t>(m);
  r.day = static_cast<uint16_t>(d);
  return r;
}

namespace {
constexpr size_t gi(GroupId g) { return static_cast<size_t>(g); }
}  // namespace

bool copy_fresh(const RegisterCopy& copy, GroupId group, int64_t now_ms) {
  if (!copy.link_ok) return false;
  const int64_t at = copy.read_ms[gi(group)];
  if (at < 0) return false;
  switch (group) {
    case GroupId::identity:
    case GroupId::calibration:
      return true;  // constant for one supply; read since the transport was set up
    case GroupId::status:
      return now_ms - at <= kCopyStatusMaxAgeMs;
    default:
      return now_ms - at <= kCopySlowMaxAgeMs;
  }
}

const Model* copy_model(const RegisterCopy& copy, int64_t now_ms) {
  if (!copy_fresh(copy, GroupId::identity, now_ms)) return nullptr;
  return model_for_id(copy.regs[reg::kId]);
}

std::optional<GroupId> copy_group_of(uint16_t r, const Model* model) {
  static constexpr GroupId kAll[] = {GroupId::identity, GroupId::temperature, GroupId::status,
                                     GroupId::battery,  GroupId::clock,       GroupId::calibration,
                                     GroupId::settings, GroupId::presets};
  for (GroupId g : kAll) {
    const Group grp = group(g, model);
    if (r >= grp.start && r < grp.start + grp.count) return g;
  }
  return std::nullopt;
}

void decode_fresh(const RegisterCopy& copy, int64_t now_ms, SupplyState& out, const Model** model_out) {
  out = SupplyState();
  const Model* model = copy_model(copy, now_ms);
  if (model_out != nullptr) *model_out = model;
  // Identity first (the model), then the status block (the current range of range models, which
  // the presets' currents need), then the rest.
  static constexpr GroupId kOrder[] = {GroupId::identity, GroupId::status,      GroupId::temperature,
                                       GroupId::battery,  GroupId::clock,       GroupId::calibration,
                                       GroupId::settings, GroupId::presets};
  for (GroupId g : kOrder) {
    if (!copy_fresh(copy, g, now_ms)) continue;
    const Group grp = group(g, model);
    if (grp.start + grp.count > kCopyRegs) continue;
    decode_block(model, grp.start, copy.regs.data() + grp.start, grp.count, out);
  }
}

}  // namespace rdc
