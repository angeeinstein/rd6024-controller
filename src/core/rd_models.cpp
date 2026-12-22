#include "rd_models.h"

#include <cmath>
#include <cstdio>

namespace rdc {

namespace {

// (first id, last id, model). From ShayBox/Riden and riden-dongle; ranges cover variants.
// Same table as rdlib.MODELS.
constexpr Model kModels[] = {
    // name     first  last   v_div i_div  p_div v_max  i_max v_in  ranges      n
    {"RD6006", 60060, 60064, 100, 1000, 100, 60.0f, 6.0f, 100, {0, 0}, 0},
    {"RD6006P", 60065, 60065, 1000, 10000, 1000, 60.0f, 6.0f, 100, {0, 0}, 0},
    {"RK6006", 60066, 60066, 100, 1000, 100, 60.0f, 6.0f, 100, {0, 0}, 0},
    {"RD6012", 60120, 60124, 100, 100, 100, 60.0f, 12.0f, 100, {0, 0}, 0},
    {"RD6012P", 60125, 60129, 1000, 1000, 1000, 60.0f, 12.0f, 100, {10000, 1000}, 2},
    {"RD6018", 60180, 60184, 100, 100, 100, 60.0f, 18.0f, 100, {0, 0}, 0},
    {"RD6018P", 60185, 60189, 1000, 1000, 1000, 60.0f, 18.0f, 100, {0, 0}, 0},
    {"RD6024", 60240, 60244, 100, 100, 100, 60.0f, 24.0f, 100, {0, 0}, 0},
    {"RD6030", 60300, 60304, 100, 100, 100, 60.0f, 30.0f, 100, {0, 0}, 0},
};
constexpr size_t kModelCount = sizeof(kModels) / sizeof(kModels[0]);

char lower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

bool same_name(const char* a, const char* b) {
  while (*a && *b) {
    if (lower(*a) != lower(*b)) return false;
    ++a;
    ++b;
  }
  return *a == *b;
}

// A view of one register block that answers "is register r in it, and what is its value".
struct Block {
  uint16_t start;
  const uint16_t* regs;
  size_t count;
  bool has(uint16_t r) const { return r >= start && static_cast<size_t>(r - start) < count; }
  uint16_t at(uint16_t r) const { return regs[r - start]; }
  bool has_all(uint16_t first, uint16_t n) const {
    for (uint16_t k = 0; k < n; ++k)
      if (!has(static_cast<uint16_t>(first + k))) return false;
    return true;
  }
};

float signed_value(uint16_t sign, uint16_t value) {
  return sign ? -static_cast<float>(value) : static_cast<float>(value);
}

uint32_t u32(uint16_t hi, uint16_t lo) { return (static_cast<uint32_t>(hi) << 16) | lo; }

float scaled(uint32_t raw, uint16_t divisor) {
  return static_cast<float>(raw) / static_cast<float>(divisor);
}

}  // namespace

const Model* models() { return kModels; }
size_t model_count() { return kModelCount; }

const Model* model_for_id(uint16_t id) {
  for (const Model& m : kModels)
    if (id >= m.id_first && id <= m.id_last) return &m;
  return nullptr;
}

const Model* model_by_name(const char* name) {
  if (name == nullptr) return nullptr;
  for (const Model& m : kModels)
    if (same_name(m.name, name)) return &m;
  return nullptr;
}

uint16_t sim_id(const Model& model) {
  return same_name(model.name, "RD6024") ? static_cast<uint16_t>(model.id_first + 1) : model.id_first;
}

std::optional<uint16_t> current_divisor(const Model& model, std::optional<uint16_t> range) {
  if (!model.has_ranges()) return model.i_div;
  if (!range || *range >= model.range_count) return std::nullopt;
  return model.i_div_by_range[*range];
}

bool never_write(uint16_t r) {
  return (r >= reg::kCalibrationFirst && r <= reg::kCalibrationLast) || r == reg::kSystem;
}

bool touches_never_write(uint16_t start, size_t count) {
  for (size_t k = 0; k < count; ++k)
    if (never_write(static_cast<uint16_t>(start + k))) return true;
  return false;
}

const char* group_name(GroupId id) {
  switch (id) {
    case GroupId::identity: return "identity";
    case GroupId::temperature: return "temperature";
    case GroupId::status: return "status";
    case GroupId::battery: return "battery";
    case GroupId::clock: return "clock";
    case GroupId::calibration: return "calibration";
    case GroupId::settings: return "settings";
    case GroupId::presets: return "presets";
  }
  return "unknown";
}

Group group(GroupId id, const Model* model) {
  switch (id) {
    case GroupId::identity: return {id, group_name(id), 0, 4};
    case GroupId::temperature: return {id, group_name(id), 4, 4};
    case GroupId::status:
      return {id, group_name(id), 8, static_cast<uint16_t>(model && model->has_ranges() ? 13 : 11)};
    case GroupId::battery: return {id, group_name(id), 32, 10};
    case GroupId::clock: return {id, group_name(id), 48, 6};
    case GroupId::calibration: return {id, group_name(id), 55, 8};
    case GroupId::settings: return {id, group_name(id), 66, 7};
    case GroupId::presets: return {id, group_name(id), 80, 40};
  }
  return {id, "unknown", 0, 0};
}

void decode_block(const Model* model, uint16_t start, const uint16_t* regs, size_t count,
                  SupplyState& s) {
  if (regs == nullptr || count == 0) return;
  const Block b{start, regs, count};

  // Unscaled values.
  if (b.has(reg::kId)) s.model_id = b.at(reg::kId);
  if (b.has_all(reg::kSerialHi, 2)) s.serial = u32(b.at(reg::kSerialHi), b.at(reg::kSerialLo));
  if (b.has(reg::kFirmware)) s.firmware_raw = b.at(reg::kFirmware);
  if (b.has_all(reg::kIntTempCSign, 2))
    s.temp_int_c = signed_value(b.at(reg::kIntTempCSign), b.at(reg::kIntTempC));
  if (b.has(reg::kKeypadLock)) s.keypad_lock = b.at(reg::kKeypadLock) != 0;
  if (b.has(reg::kProtection)) {
    const uint16_t code = b.at(reg::kProtection);
    s.protection_code = code;
    s.protection = code == 0 ? Protection::none
                   : code == 1 ? Protection::ovp
                   : code == 2 ? Protection::ocp
                               : Protection::other;
  }
  if (b.has(reg::kCvCc)) s.mode = b.at(reg::kCvCc) ? OutputMode::cc : OutputMode::cv;
  if (b.has(reg::kOutput)) s.output = b.at(reg::kOutput) != 0;
  if (b.has(reg::kPreset)) s.preset = b.at(reg::kPreset);
  if (b.has(reg::kCurrentRange)) s.current_range = b.at(reg::kCurrentRange);
  if (b.has(reg::kBatteryMode)) s.battery_mode = b.at(reg::kBatteryMode) != 0;
  if (b.has_all(reg::kExtTempCSign, 2)) {
    // No probe plugged in reads -191 °C: that is "no reading", not a temperature.
    const float t = signed_value(b.at(reg::kExtTempCSign), b.at(reg::kExtTempC));
    if (t >= kProbeMinC && t <= kProbeMaxC)
      s.temp_ext_c = t;
    else
      s.temp_ext_c.reset();
  }
  if (b.has_all(reg::kAhHi, 2)) s.ah = scaled(u32(b.at(reg::kAhHi), b.at(reg::kAhLo)), 1000);
  if (b.has_all(reg::kWhHi, 2)) s.wh = scaled(u32(b.at(reg::kWhHi), b.at(reg::kWhLo)), 1000);
  if (b.has_all(reg::kYear, 6)) {
    ClockValue c;
    c.year = b.at(48);
    c.month = b.at(49);
    c.day = b.at(50);
    c.hour = b.at(51);
    c.minute = b.at(52);
    c.second = b.at(53);
    s.clock = c;
  }
  if (b.has_all(reg::kTakeOk, 7)) {
    SettingsValue v;
    v.take_ok = b.at(reg::kTakeOk);
    v.take_out = b.at(reg::kTakeOut);
    v.boot_power = b.at(reg::kBootPower);
    v.buzzer = b.at(reg::kBuzzer);
    v.logo = b.at(reg::kLogo);
    v.language = b.at(reg::kLanguage);
    v.backlight = b.at(reg::kBacklight);
    s.settings = v;
  }
  if (b.has_all(reg::kCalibrationFirst, 8)) {
    std::array<uint16_t, 8> cal{};
    for (uint16_t k = 0; k < 8; ++k) cal[k] = b.at(static_cast<uint16_t>(reg::kCalibrationFirst + k));
    s.calibration = cal;
  }

  // Scaled values need the model.
  if (model == nullptr) return;
  const uint16_t vd = model->v_div;
  // The range from this block if it has register 20, else the one already known.
  const std::optional<uint16_t> idiv = current_divisor(
      *model, b.has(reg::kCurrentRange) ? std::optional<uint16_t>(b.at(reg::kCurrentRange))
                                         : s.current_range);
  if (b.has(reg::kVSet)) s.v_set = scaled(b.at(reg::kVSet), vd);
  if (b.has(reg::kVOut)) s.v_out = scaled(b.at(reg::kVOut), vd);
  if (b.has(reg::kVBattery)) s.v_battery = scaled(b.at(reg::kVBattery), vd);
  if (idiv) {
    if (b.has(reg::kISet)) s.i_set = scaled(b.at(reg::kISet), *idiv);
    if (b.has(reg::kIOut)) s.i_out = scaled(b.at(reg::kIOut), *idiv);
  }
  if (b.has_all(reg::kPOutHi, 2))
    s.p_out = scaled(u32(b.at(reg::kPOutHi), b.at(reg::kPOutLo)), model->p_div);
  if (b.has(reg::kVIn)) s.v_in = scaled(b.at(reg::kVIn), model->v_in_div);
  for (uint16_t m = 0; m < 10; ++m) {
    const uint16_t base = static_cast<uint16_t>(reg::kPresetsFirst + 4 * m);
    if (!b.has_all(base, 4) || !idiv) continue;
    PresetValue p;
    p.v = scaled(b.at(base), vd);
    p.i = scaled(b.at(static_cast<uint16_t>(base + 1)), *idiv);
    p.ovp = scaled(b.at(static_cast<uint16_t>(base + 2)), vd);
    p.ocp = scaled(b.at(static_cast<uint16_t>(base + 3)), *idiv);
    s.presets[m] = p;
  }
}

const char* format_firmware(uint16_t raw, char* buf, size_t size) {
  if (buf == nullptr || size == 0) return buf;
  std::snprintf(buf, size, "%u.%02u", static_cast<unsigned>(raw / 100), static_cast<unsigned>(raw % 100));
  return buf;
}

const char* protection_name(Protection p) {
  switch (p) {
    case Protection::none: return "none";
    case Protection::ovp: return "OVP";
    case Protection::ocp: return "OCP";
    case Protection::other: return "other";
  }
  return "other";
}

const char* mode_name(OutputMode m) { return m == OutputMode::cc ? "CC" : "CV"; }

std::optional<uint16_t> encode_scaled(float value, uint16_t divisor) {
  if (!std::isfinite(value) || divisor == 0) return std::nullopt;
  const double raw = std::round(static_cast<double>(value) * divisor);
  if (raw < 0.0 || raw > 65535.0) return std::nullopt;
  return static_cast<uint16_t>(raw);
}

std::optional<uint16_t> encode_voltage(const Model& model, float volts) {
  return encode_scaled(volts, model.v_div);
}

std::optional<uint16_t> encode_current(const Model& model, float amps, std::optional<uint16_t> range) {
  const std::optional<uint16_t> div = current_divisor(model, range);
  if (!div) return std::nullopt;
  return encode_scaled(amps, *div);
}

std::array<uint16_t, 6> clock_registers(const ClockValue& c) {
  return {c.year, c.month, c.day, c.hour, c.minute, c.second};
}

}  // namespace rdc
