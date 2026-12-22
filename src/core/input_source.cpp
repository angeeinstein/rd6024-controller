#include "input_source.h"

#include <cmath>
#include <cstring>
#include <initializer_list>

#include "text_buf.h"

namespace rdc {

const char* input_kind_name(InputKind k) {
  switch (k) {
    case InputKind::manual: return "manual";
    case InputKind::usb_pd: return "usb_pd";
    case InputKind::none: break;
  }
  return "none";
}

std::optional<InputKind> input_kind_from(const char* name) {
  if (name == nullptr) return std::nullopt;
  for (const InputKind k : {InputKind::none, InputKind::manual, InputKind::usb_pd})
    if (std::strcmp(name, input_kind_name(k)) == 0) return k;
  return std::nullopt;
}

bool InputConfig::valid(char* why, size_t len) const {
  TextBuf b(why, len);
  if (kind == InputKind::manual && !(std::isfinite(source_w) && source_w >= kMinW && source_w <= kMaxW)) {
    b.s("The power of the source must be from ").n(kMinW).s(" to ").n(kMaxW).s(" W.");
    return false;
  }
  if (!(std::isfinite(usable_pct) && usable_pct >= kMinPct && usable_pct <= kMaxPct)) {
    b.s("The usable share must be from ").n(kMinPct).s(" to ").n(kMaxPct).s(" %.");
    return false;
  }
  return true;
}

void InputSource::configure(int64_t now_ms, const InputConfig& c) {
  const bool again = c.kind != cfg_.kind;
  cfg_ = c;
  if (!again) return;  // another share only: what the chip said stays true
  dev_ = PdDevice();
  start_ms_ = now_ms;
  last_answer_ms_ = -1;
  in_use_.reset();
  higher_.reset();
}

void InputSource::on_chip(int64_t now_ms, const PdDevice& dev, const std::optional<PdContract>& c) {
  if (cfg_.kind != InputKind::usb_pd || !c) return;
  // After a silence the old value is no longer in force, so there is nothing to compare with.
  const bool silent = last_answer_ms_ < 0 || now_ms - last_answer_ms_ > kHoldMs;
  dev_ = dev;
  last_answer_ms_ = now_ms;
  const float p = c->power_w();
  if (silent || !in_use_ || p <= in_use_->power_w()) {
    in_use_ = c;
    higher_.reset();
    return;
  }
  // The clock starts again when the offer drops, not when it rises once more.
  if (!higher_ || p < higher_->power_w()) higher_since_ms_ = now_ms;
  higher_ = c;
  if (now_ms - higher_since_ms_ >= kRaiseMs) {
    in_use_ = c;
    higher_.reset();
  }
}

InputSource::State InputSource::state(int64_t now_ms) const {
  State s;
  s.active = cfg_.kind != InputKind::none;
  if (cfg_.kind == InputKind::manual) s.source_w = cfg_.source_w;
  if (cfg_.kind == InputKind::usb_pd) {
    const int64_t since = last_answer_ms_ >= 0 ? last_answer_ms_ : start_ms_;
    const bool silent = now_ms - since > kHoldMs;
    if (in_use_ && in_use_->attached && !silent) {
      s.source_w = in_use_->power_w();
    } else if (in_use_ || silent) {
      s.source_w = kFallbackW;
      s.fallback = true;
    }
  }
  if (s.source_w) s.budget_w = *s.source_w * cfg_.usable_pct / 100.0f;
  return s;
}

void InputSource::text(int64_t now_ms, char* out, size_t len) const {
  TextBuf b(out, len);
  if (cfg_.kind == InputKind::manual) b.s("set by hand");
  if (cfg_.kind != InputKind::usb_pd) return;
  const State s = state(now_ms);
  if (!s.source_w) {
    b.s("looking for the USB-C chip");
  } else if (s.fallback) {
    const bool silent = now_ms - (last_answer_ms_ >= 0 ? last_answer_ms_ : start_ms_) > kHoldMs;
    b.s(silent ? "the USB-C chip does not answer, " : "no source at the USB-C chip, ").n(kFallbackW).s(" W assumed");
  } else {
    b.s(in_use_->pd ? "USB-C PD " : "USB-C without PD ").n(in_use_->v).s(" V ").n(in_use_->i).s(" A");
  }
}

}  // namespace rdc
