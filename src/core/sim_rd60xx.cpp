#include "sim_rd60xx.h"

#include <algorithm>
#include <cmath>

#include "tz_rule.h"

namespace rdc {

namespace {

uint16_t to_raw(float value, uint16_t divisor) {
  const long raw = std::lround(static_cast<double>(value) * divisor);
  if (raw < 0) return 0;
  if (raw > 0xFFFF) return 0xFFFF;
  return static_cast<uint16_t>(raw);
}

}  // namespace

OperatingPoint ResistiveLoad::solve(float v_set, float i_set, int64_t /*now_ms*/) {
  OperatingPoint p;
  if (ohms_ <= 0.0f) {  // a short: CC at the current limit, 0 V
    p.i = i_set;
    p.cc = true;
    return p;
  }
  const float i_load = v_set / ohms_;
  if (i_load > i_set) {
    p.v = i_set * ohms_;
    p.i = i_set;
    p.cc = true;
  } else {
    p.v = v_set;
    p.i = i_load;
  }
  return p;
}

SimRd60xx::SimRd60xx(const Model& model, uint16_t firmware, uint8_t address)
    : model_(model), address_(address) {
  auto& r = regs_;
  const Model& m = model_;
  r[0] = sim_id(m);
  r[1] = 0;
  r[2] = 12345;
  r[3] = firmware;
  r[5] = 25;
  r[7] = 77;
  r[8] = static_cast<uint16_t>(5 * m.v_div);
  r[9] = static_cast<uint16_t>(1 * m.i_div);  // as rd_sim: 1 A in the model's base divisor
  r[14] = static_cast<uint16_t>(65 * m.v_in_div);
  r[35] = 22;
  r[37] = 72;
  const uint16_t clock[6] = {2026, 1, 1, 0, 0, 0};
  for (int k = 0; k < 6; ++k) r[48 + k] = clock[k];
  const uint16_t settings[7] = {0, 0, 0, 1, 0, 0, 3};
  for (int k = 0; k < 7; ++k) r[66 + k] = settings[k];
  for (int n = 0; n < 10; ++n) {
    const int base = 80 + 4 * n;
    r[base] = static_cast<uint16_t>((n + 1) * m.v_div);
    r[base + 1] = m.i_div;
    r[base + 2] = static_cast<uint16_t>(62 * m.v_div);
    // int() in Python truncates; the products here are exact for every model in the table.
    r[base + 3] = static_cast<uint16_t>(static_cast<double>(m.i_max) * 1.05 * m.i_div);
  }
}

void SimRd60xx::update(int64_t now_ms) {
  auto& r = regs_;
  const Model& m = model_;
  // The clock runs on from what it was set to; one set to no real date stands still.
  if (clock_ms_ < 0) clock_ms_ = now_ms;
  if (const int64_t s = (now_ms - clock_ms_) / 1000; s > 0) {
    clock_ms_ += s * 1000;
    const uint16_t* c = &r[reg::kYear];
    if (const auto shown = clock_seconds(ClockValue{c[0], c[1], c[2], c[3], c[4], c[5]})) {
      const auto next = clock_registers(tz_local_time(TzRule{}, *shown + s));
      std::copy(next.begin(), next.end(), r.begin() + reg::kYear);
    }
  }
  const uint16_t idiv = current_divisor(m, r[20]).value_or(m.i_div);
  OperatingPoint p;
  LoadModel* load = load_ != nullptr ? load_ : &resistor_;
  if (r[18]) {
    const float v_set = static_cast<float>(r[8]) / m.v_div;
    const float i_set = static_cast<float>(r[9]) / idiv;
    p = load->solve(v_set, i_set, now_ms);
  }
  if (load->has_own_voltage()) {
    const float v_bat = r[18] ? p.v : load->idle_voltage(now_ms);
    r[reg::kBatteryMode] = 1;
    r[reg::kVBattery] = to_raw(v_bat, m.v_div);
  }
  if (const std::optional<float> t = load->probe_temp_c()) set_external_temp_c(*t);
  r[10] = to_raw(p.v, m.v_div);
  r[11] = to_raw(p.i, idiv);
  r[17] = p.cc ? 1 : 0;
  const long power = std::lround(static_cast<double>(p.v) * static_cast<double>(p.i) * m.p_div);
  const uint32_t pw = power < 0 ? 0u : static_cast<uint32_t>(power);
  r[12] = static_cast<uint16_t>((pw >> 16) & 0xFFFF);
  r[13] = static_cast<uint16_t>(pw & 0xFFFF);
  r[15] = (accessed_ && now_ms - last_access_ms_ < kKeypadReleaseMs) ? 1 : 0;
}

void SimRd60xx::set_external_temp_c(float c) {
  if (!std::isfinite(c)) return;
  const float f = c * 9.0f / 5.0f + 32.0f;
  regs_[reg::kExtTempCSign] = c < 0 ? 1 : 0;
  regs_[reg::kExtTempC] = to_raw(std::fabs(c), 1);
  regs_[reg::kExtTempFSign] = f < 0 ? 1 : 0;
  regs_[reg::kExtTempF] = to_raw(std::fabs(f), 1);
}

uint8_t SimRd60xx::write(uint16_t r, uint16_t value) {
  if (never_write(r)) {
    ++refused_writes_;
    last_refused_ = r;
    return 4;  // device failure, as rd_sim: a test notices it
  }
  if (r >= kRegisterCount) return 2;
  regs_[r] = value;
  ++accepted_writes_;
  if (r == reg::kPreset && value < 10) {
    // Preset recall: copy Mn to the setpoints and to M0 (the active values).
    const size_t base = reg::kPresetsFirst + 4u * value;
    regs_[8] = regs_[base];
    regs_[9] = regs_[base + 1];
    for (size_t k = 0; k < 4; ++k) regs_[reg::kPresetsFirst + k] = regs_[base + k];
  }
  return 0;
}

modbus::Frame SimRd60xx::exception(uint8_t function, uint8_t code) const {
  modbus::Frame f;
  f.push(address_);
  f.push(static_cast<uint8_t>(function | 0x80));
  f.push(code);
  f.append_crc();
  return f;
}

std::optional<modbus::Frame> SimRd60xx::handle(const uint8_t* frame, size_t len, int64_t now_ms) {
  using namespace modbus;
  if (frame == nullptr || !crc_ok(frame, len) || frame[0] != address_) return std::nullopt;
  const uint8_t function = frame[1];
  accessed_ = true;
  last_access_ms_ = now_ms;
  update(now_ms);
  ++answered_;

  if (function == kReadHolding) {
    if (len != 8) return exception(function, 3);
    const uint16_t start = get_u16(&frame[2]);
    const uint16_t count = get_u16(&frame[4]);
    if (count < 1 || count > kMaxReadCount || static_cast<size_t>(start) + count > kRegisterCount)
      return exception(function, 2);
    Frame out;
    out.push(address_);
    out.push(function);
    out.push(static_cast<uint8_t>(2 * count));
    for (uint16_t k = 0; k < count; ++k) out.push_u16(regs_[start + k]);
    out.append_crc();
    return out;
  }

  if (function == kWriteSingle) {
    if (len != 8) return exception(function, 3);
    const uint8_t code = write(get_u16(&frame[2]), get_u16(&frame[4]));
    if (code != 0) return exception(function, code);
    update(now_ms);
    Frame out;
    for (size_t k = 0; k < 8; ++k) out.push(frame[k]);  // the echo of the request
    return out;
  }

  if (function == kWriteMultiple) {
    if (refuse_write_multiple) return exception(function, 1);
    if (len < 9) return exception(function, 3);
    const uint16_t start = get_u16(&frame[2]);
    const uint16_t count = get_u16(&frame[4]);
    if (count < 1 || count > kMaxWriteCount || frame[6] != 2 * count || len != 9u + frame[6])
      return exception(function, 3);
    if (touches_never_write(start, count)) {
      ++refused_writes_;
      last_refused_ = start;
      return exception(function, 4);
    }
    for (uint16_t k = 0; k < count; ++k) {
      const uint8_t code = write(static_cast<uint16_t>(start + k), get_u16(&frame[7 + 2 * k]));
      if (code != 0) return exception(function, code);
    }
    update(now_ms);
    Frame out;
    for (size_t k = 0; k < 6; ++k) out.push(frame[k]);
    out.append_crc();
    return out;
  }

  return exception(function, 1);
}

}  // namespace rdc
