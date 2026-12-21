#include "modbus_view.h"

namespace rdc {
namespace modbus {

namespace {

void put_u16(Pdu& out, uint16_t v) {
  if (out.len + 2 <= out.bytes.size()) {
    out.bytes[out.len++] = static_cast<uint8_t>(v >> 8);
    out.bytes[out.len++] = static_cast<uint8_t>(v & 0xFF);
  }
}

uint8_t exception_for(RemoteOutcome o) {
  switch (o) {
    case RemoteOutcome::refused: return kExIllegalValue;
    case RemoteOutcome::conflict:
    case RemoteOutcome::busy: return kExBusy;
    case RemoteOutcome::link: return kExTargetFailed;
    case RemoteOutcome::ok: break;
  }
  return 0;
}

// The current divisor for the copy: range models need register 20 from a current status block.
std::optional<uint16_t> copy_i_div(const Model& model, const RegisterCopy& copy, int64_t now_ms) {
  if (!model.has_ranges()) return model.i_div;
  if (!copy_fresh(copy, GroupId::status, now_ms)) return std::nullopt;
  return current_divisor(model, copy.regs[reg::kCurrentRange]);
}

}  // namespace

void exception_pdu(uint8_t fn, uint8_t code, Pdu& out) {
  out.len = 0;
  out.bytes[out.len++] = static_cast<uint8_t>(fn | 0x80);
  out.bytes[out.len++] = code;
}

bool is_output_off_request(const uint8_t* pdu, size_t len) {
  if (pdu == nullptr) return false;
  if (len == 5 && pdu[0] == kWriteSingle) return get_u16(pdu + 1) == reg::kOutput && get_u16(pdu + 3) == 0;
  if (len == 8 && pdu[0] == kWriteMultiple) {
    return get_u16(pdu + 1) == reg::kOutput && get_u16(pdu + 3) == 1 && pdu[5] == 2 && get_u16(pdu + 6) == 0;
  }
  return false;
}

WriteTarget write_target(uint16_t r) {
  WriteTarget t;
  // The calibration and system registers are never written (CLAUDE.md), whatever the table says.
  if (never_write(r)) return t;
  if (r == reg::kVSet || r == reg::kISet || r == reg::kOutput) {
    t.kind = WriteKind::setpoints;
  } else if (r == reg::kPreset) {
    t.kind = WriteKind::recall;
  } else if (r >= reg::kYear && r <= reg::kYear + 5) {
    t.kind = WriteKind::clock;
  } else if (r >= reg::kTakeOk && r <= reg::kBacklight) {
    t.kind = WriteKind::settings;
  } else if (r == reg::kPresetsFirst + 2 || r == reg::kPresetsFirst + 3) {
    t.kind = WriteKind::protection;
  } else if (r >= reg::kPresetsFirst + 4 && r < reg::kPresetsFirst + 40) {
    t.kind = WriteKind::preset;
    t.preset = static_cast<uint8_t>((r - reg::kPresetsFirst) / 4);
  }
  return t;
}

void RegisterView::reset() {
  clock_ms_.fill(-1);
  preset_ms_.fill(-1);
  clock_memo_.forget();
}

RegisterView::Step RegisterView::fail(uint8_t fn, uint8_t code, Pdu& out) {
  ++exceptions_;
  exception_pdu(fn, code, out);
  return Step::reply;
}

RegisterView::Step RegisterView::handle(const uint8_t* pdu, size_t len, const RegisterCopy& copy, RemoteMode mode,
                                        RemoteSupply& supply, int64_t now_ms, Pdu& out) {
  out.len = 0;
  if (pdu == nullptr || len == 0) return fail(0, kExIllegalFunction, out);
  const uint8_t fn = pdu[0];
  if (mode == RemoteMode::off) return fail(fn, kExIllegalFunction, out);
  switch (fn) {
    case kReadHolding:
    case kReadInput: {
      if (len != 5) return fail(fn, kExIllegalValue, out);
      const uint16_t start = get_u16(pdu + 1);
      const uint16_t count = get_u16(pdu + 3);
      if (count == 0 || count > kMaxReadCount) return fail(fn, kExIllegalValue, out);
      if (static_cast<uint32_t>(start) + count > 0x10000u) return fail(fn, kExIllegalAddress, out);
      return read(fn, start, count, copy, now_ms, out);
    }
    case kWriteSingle: {
      if (len != 5) return fail(fn, kExIllegalValue, out);
      const uint16_t r = get_u16(pdu + 1);
      const uint16_t v = get_u16(pdu + 3);
      return write(fn, r, &v, 1, copy, mode, supply, now_ms, out);
    }
    case kWriteMultiple: {
      if (len < 6) return fail(fn, kExIllegalValue, out);
      const uint16_t start = get_u16(pdu + 1);
      const uint16_t count = get_u16(pdu + 3);
      const uint8_t bytes = pdu[5];
      if (count == 0 || count > kMaxWriteCount || bytes != 2 * count || len != 6u + bytes) {
        return fail(fn, kExIllegalValue, out);
      }
      if (static_cast<uint32_t>(start) + count > 0x10000u) return fail(fn, kExIllegalAddress, out);
      uint16_t values[kMaxWriteCount];
      for (size_t k = 0; k < count; ++k) values[k] = get_u16(pdu + 6 + 2 * k);
      return write(fn, start, values, count, copy, mode, supply, now_ms, out);
    }
    default:
      return fail(fn, kExIllegalFunction, out);
  }
}

RegisterView::Step RegisterView::read(uint8_t fn, uint16_t start, uint16_t count, const RegisterCopy& copy,
                                      int64_t now_ms, Pdu& out) {
  const Model* model = copy_model(copy, now_ms);
  // Without a current identity the status block's length is not known; 8..18 is in it either way.
  bool all_copied = static_cast<uint32_t>(start) + count <= kCopyRegs;
  for (uint32_t r = start; all_copied && r < static_cast<uint32_t>(start) + count; ++r) {
    if (!copy_group_of(static_cast<uint16_t>(r), model)) all_copied = false;
  }
  if (!all_copied) {
    fwd_fn_ = fn;
    fwd_start_ = start;
    fwd_count_ = count;
    return Step::forward;
  }
  for (uint32_t r = start; r < static_cast<uint32_t>(start) + count; ++r) {
    const std::optional<GroupId> g = copy_group_of(static_cast<uint16_t>(r), model);
    if (!g || !copy_fresh(copy, *g, now_ms)) return fail(fn, kExTargetFailed, out);
  }
  out.len = 0;
  out.bytes[out.len++] = fn;
  out.bytes[out.len++] = static_cast<uint8_t>(2 * count);
  for (uint32_t r = start; r < static_cast<uint32_t>(start) + count; ++r) put_u16(out, copy.regs[r]);
  return Step::reply;
}

void RegisterView::forwarded(const uint16_t* regs, size_t count, Pdu& out) {
  if (regs == nullptr || count != fwd_count_) {
    forward_failed(kExTargetFailed, out);
    return;
  }
  out.len = 0;
  out.bytes[out.len++] = fwd_fn_;
  out.bytes[out.len++] = static_cast<uint8_t>(2 * count);
  for (size_t k = 0; k < count; ++k) put_u16(out, regs[k]);
}

void RegisterView::forward_failed(uint8_t exception, Pdu& out) { fail(fwd_fn_, exception, out); }

bool RegisterView::staged(uint16_t r, int64_t now_ms, uint16_t& out) const {
  int64_t at = -1;
  uint16_t v = 0;
  if (r >= reg::kYear && r < reg::kYear + 6) {
    at = clock_ms_[r - reg::kYear];
    v = clock_val_[r - reg::kYear];
  } else if (r >= reg::kPresetsFirst + 4 && r < reg::kPresetsFirst + 40) {
    at = preset_ms_[r - reg::kPresetsFirst - 4];
    v = preset_val_[r - reg::kPresetsFirst - 4];
  }
  if (at >= 0 && now_ms - at <= kStageMaxAgeMs) {
    out = v;
    return true;
  }
  return false;
}

bool RegisterView::part(uint16_t r, const RegisterCopy& copy, GroupId group, int64_t now_ms, uint16_t& out) const {
  int64_t at = -1;
  uint16_t v = 0;
  if (r >= reg::kYear && r < reg::kYear + 6) {
    at = clock_ms_[r - reg::kYear];
    v = clock_val_[r - reg::kYear];
  } else if (r >= reg::kPresetsFirst + 4 && r < reg::kPresetsFirst + 40) {
    at = preset_ms_[r - reg::kPresetsFirst - 4];
    v = preset_val_[r - reg::kPresetsFirst - 4];
  }
  if (at >= 0 && now_ms - at <= kStageMaxAgeMs) {
    out = v;
    return true;
  }
  if (r < kCopyRegs && copy_fresh(copy, group, now_ms)) {
    out = copy.regs[r];
    return true;
  }
  return false;
}

RegisterView::Step RegisterView::write(uint8_t fn, uint16_t start, const uint16_t* values, size_t count,
                                       const RegisterCopy& copy, RemoteMode mode, RemoteSupply& supply,
                                       int64_t now_ms, Pdu& out) {
  // 1. Every register writable, and all of them one request.
  const WriteTarget first = write_target(start);
  for (size_t k = 0; k < count; ++k) {
    const WriteTarget t = write_target(static_cast<uint16_t>(start + k));
    if (t.kind == WriteKind::none || t.kind != first.kind || t.preset != first.preset) {
      return fail(fn, kExIllegalAddress, out);
    }
  }
  // 2. Values within the register's range.
  for (size_t k = 0; k < count; ++k) {
    const uint16_t r = static_cast<uint16_t>(start + k);
    const uint16_t v = values[k];
    if (r == reg::kOutput && v > 1) return fail(fn, kExIllegalValue, out);
    if (r == reg::kPreset && (v < 1 || v > 9)) return fail(fn, kExIllegalValue, out);
    if (first.kind == WriteKind::settings && v > settings_register_max(r - reg::kTakeOk)) {
      return fail(fn, kExIllegalValue, out);
    }
  }
  // 3. The mode: read only allows "output off" (register 18 = 0) alone.
  const bool output_off = count == 1 && start == reg::kOutput && values[0] == 0;
  if (mode != RemoteMode::control && !(mode == RemoteMode::read && output_off)) {
    return fail(fn, kExIllegalFunction, out);
  }

  // 4. The request.
  RemoteResult result;
  bool requested = true;
  switch (first.kind) {
    case WriteKind::setpoints: {
      Setpoints sp;
      const Model* model = nullptr;
      for (size_t k = 0; k < count; ++k) {
        const uint16_t r = static_cast<uint16_t>(start + k);
        if (r == reg::kOutput) {
          sp.on = values[k] != 0;
          continue;
        }
        if (model == nullptr) model = copy_model(copy, now_ms);
        if (model == nullptr) return fail(fn, kExTargetFailed, out);
        if (r == reg::kVSet) {
          sp.v_set = static_cast<float>(values[k]) / static_cast<float>(model->v_div);
        } else {
          const std::optional<uint16_t> div = copy_i_div(*model, copy, now_ms);
          if (!div) return fail(fn, kExTargetFailed, out);
          sp.i_set = static_cast<float>(values[k]) / static_cast<float>(*div);
        }
      }
      result = supply.set_output(sp);
      break;
    }
    case WriteKind::recall:
      result = supply.preset_recall(values[0]);
      break;
    case WriteKind::settings: {
      SettingsRequest s;
      for (size_t k = 0; k < count; ++k) s.value[start + k - reg::kTakeOk] = values[k];
      result = supply.settings_set(s);
      break;
    }
    case WriteKind::protection: {
      const Model* model = copy_model(copy, now_ms);
      if (model == nullptr) return fail(fn, kExTargetFailed, out);
      std::optional<float> ovp, ocp;
      for (size_t k = 0; k < count; ++k) {
        const uint16_t r = static_cast<uint16_t>(start + k);
        if (r == reg::kPresetsFirst + 2) {
          ovp = static_cast<float>(values[k]) / static_cast<float>(model->v_div);
        } else {
          const std::optional<uint16_t> div = copy_i_div(*model, copy, now_ms);
          if (!div) return fail(fn, kExTargetFailed, out);
          ocp = static_cast<float>(values[k]) / static_cast<float>(*div);
        }
      }
      result = supply.protection_set(ovp, ocp);
      break;
    }
    case WriteKind::clock:
    case WriteKind::preset: {
      const bool is_clock = first.kind == WriteKind::clock;
      const uint16_t base = is_clock ? reg::kYear : static_cast<uint16_t>(reg::kPresetsFirst + 4 * first.preset);
      const uint16_t last = static_cast<uint16_t>(base + (is_clock ? 5 : 3));
      const uint16_t end = static_cast<uint16_t>(start + count - 1);
      // Keep what was written; the request goes out when the last register is written.
      for (size_t k = 0; k < count; ++k) {
        const uint16_t r = static_cast<uint16_t>(start + k);
        if (is_clock) {
          clock_val_[r - reg::kYear] = values[k];
          clock_ms_[r - reg::kYear] = now_ms;
        } else {
          preset_val_[r - reg::kPresetsFirst - 4] = values[k];
          preset_ms_[r - reg::kPresetsFirst - 4] = now_ms;
        }
      }
      if (end != last) {
        requested = false;  // kept; answered as written
        break;
      }
      const GroupId group = is_clock ? GroupId::clock : GroupId::presets;
      uint16_t v[6] = {};
      if (is_clock) {
        // A part not written comes from the supply's clock as it stands now: this connection's
        // last clock write while the copy does not show it yet (a time written right after a
        // whole clock must not take the old date back; remote.h, ClockMemo), else the copy
        // advanced by its age (a copy a second old would otherwise set the clock a second back).
        std::optional<ClockValue> read;
        int64_t age = -1;
        if (copy_fresh(copy, GroupId::clock, now_ms)) {
          ClockValue c;
          c.year = copy.regs[48];
          c.month = copy.regs[49];
          c.day = copy.regs[50];
          c.hour = copy.regs[51];
          c.minute = copy.regs[52];
          c.second = copy.regs[53];
          read = c;
          age = now_ms - copy.read_ms[static_cast<size_t>(GroupId::clock)];
        }
        const std::optional<ClockValue> now_clock = clock_memo_.now(read, age, now_ms);
        for (uint16_t r = base; r <= last; ++r) {
          if (staged(r, now_ms, v[r - base])) continue;
          if (!now_clock) return fail(fn, kExTargetFailed, out);
          const uint16_t parts[6] = {now_clock->year, now_clock->month,  now_clock->day,
                                     now_clock->hour, now_clock->minute, now_clock->second};
          v[r - base] = parts[r - base];
        }
      } else {
        // A preset written a moment ago and not read back yet: the copy's values may be old.
        const bool unconfirmed = (copy.presets_unconfirmed & (1u << first.preset)) != 0;
        for (uint16_t r = base; r <= last; ++r) {
          if (staged(r, now_ms, v[r - base])) continue;
          if (unconfirmed || !part(r, copy, group, now_ms, v[r - base])) return fail(fn, kExTargetFailed, out);
        }
      }
      // The kept parts are used up, whatever the answer.
      for (uint16_t r = base; r <= last; ++r) {
        if (is_clock) {
          clock_ms_[r - reg::kYear] = -1;
        } else {
          preset_ms_[r - reg::kPresetsFirst - 4] = -1;
        }
      }
      if (is_clock) {
        ClockValue c;
        c.year = v[0];
        c.month = v[1];
        c.day = v[2];
        c.hour = v[3];
        c.minute = v[4];
        c.second = v[5];
        if (c.month < 1 || c.month > 12 || c.day < 1 || c.day > 31 || c.hour > 23 || c.minute > 59 ||
            c.second > 59 || c.year < 2000 || c.year > 2099) {
          return fail(fn, kExIllegalValue, out);
        }
        result = supply.clock_set(c);
        if (result.ok()) clock_memo_.wrote(c, now_ms);
      } else {
        const Model* model = copy_model(copy, now_ms);
        if (model == nullptr) return fail(fn, kExTargetFailed, out);
        const std::optional<uint16_t> div = copy_i_div(*model, copy, now_ms);
        if (!div) return fail(fn, kExTargetFailed, out);
        PresetValue p;
        p.v = static_cast<float>(v[0]) / static_cast<float>(model->v_div);
        p.i = static_cast<float>(v[1]) / static_cast<float>(*div);
        p.ovp = static_cast<float>(v[2]) / static_cast<float>(model->v_div);
        p.ocp = static_cast<float>(v[3]) / static_cast<float>(*div);
        result = supply.preset_put(first.preset, p);
      }
      break;
    }
    case WriteKind::none:
      return fail(fn, kExIllegalAddress, out);
  }
  if (requested && !result.ok()) return fail(fn, exception_for(result.outcome), out);

  // 5. The normal answer: function 6 echoes the request, function 16 gives start and count.
  out.len = 0;
  out.bytes[out.len++] = fn;
  put_u16(out, start);
  if (fn == kWriteSingle) {
    put_u16(out, values[0]);
  } else {
    put_u16(out, static_cast<uint16_t>(count));
  }
  return Step::reply;
}

}  // namespace modbus
}  // namespace rdc
