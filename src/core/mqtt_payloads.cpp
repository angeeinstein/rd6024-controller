#include "mqtt_payloads.h"

#include <cstring>

#include "crc32.h"
#include "json_writer.h"

namespace rdc::mqtt {

namespace {

size_t finish(JsonWriter& w, char* out, size_t size) {
  if (w.ok()) return w.length();
  if (out != nullptr && size > 0) out[0] = '\0';
  return 0;
}

std::optional<double> opt(std::optional<float> v) {
  if (!v) return std::nullopt;
  return static_cast<double>(*v);
}

// Whole seconds from milliseconds, rounded to the nearest (half up).
std::optional<double> secs(std::optional<int64_t> ms) {
  if (!ms) return std::nullopt;
  const int64_t v = *ms;
  return static_cast<double>(v >= 0 ? (v + 500) / 1000 : -((-v + 500) / 1000));
}

// A digest built from a few fields: each one adds its bytes and a separator.
class Digest {
 public:
  Digest& b(std::optional<bool> v) {
    const uint8_t x = v ? (*v ? 2 : 1) : 0;
    return bytes(&x, 1);
  }
  Digest& u(uint32_t v) { return bytes(&v, sizeof v); }
  Digest& f(std::optional<float> v) {
    const uint8_t has = v ? 1 : 0;
    bytes(&has, 1);
    if (v) bytes(&*v, sizeof(float));
    return *this;
  }
  Digest& i(std::optional<int> v) {
    const uint8_t has = v ? 1 : 0;
    bytes(&has, 1);
    if (v) bytes(&*v, sizeof(int));
    return *this;
  }
  Digest& s(const char* v) {
    if (v == nullptr) {
      const uint8_t x = 0xFF;  // not a byte of UTF-8 text: null differs from ""
      return bytes(&x, 1);
    }
    return bytes(v, std::strlen(v) + 1);
  }
  uint32_t value() const { return crc_; }

 private:
  Digest& bytes(const void* p, size_t n) {
    crc_ = crc32(p, n, crc_);
    return *this;
  }
  uint32_t crc_ = 0;
};

}  // namespace

State state_from(const SupplyState& st, LinkState link, Source owner, bool stop_latched,
                 bool local, const Limits* limits_in_force) {
  State s;
  s.on = st.output;
  s.mode = st.mode;
  s.v_set = st.v_set;
  s.i_set = st.i_set;
  s.v = st.v_out;
  s.i = st.i_out;
  s.p = st.p_out;
  s.v_in = st.v_in;
  s.temp_int = st.temp_int_c;
  s.temp_ext = st.temp_ext_c;
  s.ah = st.ah;
  s.wh = st.wh;
  s.protection = st.protection;
  s.link = link;
  s.owner = owner;
  s.stop_latched = stop_latched;
  s.local = local;
  if (limits_in_force != nullptr) s.limits = *limits_in_force;
  return s;
}

size_t build_state(const State& s, char* out, size_t size) {
  JsonWriter w(out, size);
  w.begin_object();
  w.boolean("on", s.on);
  if (s.on && !*s.on) {
    w.str("mode", "OFF");
  } else if (s.on && s.mode) {
    w.str("mode", mode_name(*s.mode));
  } else {
    w.null("mode");
  }
  w.num("v_set", opt(s.v_set), 3);
  w.num("i_set", opt(s.i_set), 4);
  w.num("v", opt(s.v), 3);
  w.num("i", opt(s.i), 4);
  w.num("p", opt(s.p), 3);
  w.num("v_in", opt(s.v_in), 2);
  w.num("temp_int", opt(s.temp_int), 1);
  w.num("temp_ext", opt(s.temp_ext), 1);
  w.num("ah", opt(s.ah), 3);
  w.num("wh", opt(s.wh), 3);
  w.str("protection", s.protection ? protection_name(*s.protection) : nullptr);
  w.str("link", link_state_name(s.link));
  w.str("owner", source_name(s.owner));
  w.boolean("stop_latched", s.stop_latched);
  w.boolean("local", s.local);
  w.begin_object("limits");
  if (s.limits) {
    w.num("v_max", static_cast<double>(s.limits->v_max), 3);
    w.num("i_max", static_cast<double>(s.limits->i_max), 4);
    w.num("p_max", static_cast<double>(s.limits->p_max), 2);
  } else {
    w.null("v_max").null("i_max").null("p_max");
  }
  w.end();
  w.end();
  return finish(w, out, size);
}

uint32_t state_major(const State& s) {
  Digest d;
  d.b(s.on);
  d.u(s.mode ? static_cast<uint32_t>(*s.mode) + 1 : 0);
  d.u(s.protection ? static_cast<uint32_t>(*s.protection) + 1 : 0);
  d.u(static_cast<uint32_t>(s.link));
  d.u(static_cast<uint32_t>(s.owner));
  d.b(s.stop_latched).b(s.local);
  if (s.limits) {
    d.f(s.limits->v_max).f(s.limits->i_max).f(s.limits->p_max);
  } else {
    d.f(std::nullopt);
  }
  return d.value();
}

size_t build_charge(const Charge& c, char* out, size_t size) {
  JsonWriter w(out, size);
  w.begin_object();
  w.boolean("active", c.present && c.active);
  if (!c.present) {
    for (const char* k : {"outcome", "phase", "phase_name", "battery", "profile", "reason", "text",
                          "soc_pct", "v", "i", "temp", "ah", "wh", "elapsed_s", "remaining_s"}) {
      w.null(k);
    }
    w.end();
    return finish(w, out, size);
  }
  w.str("outcome", c.outcome);
  w.str("phase", c.phase);
  w.str("phase_name", c.phase_name);
  w.str("battery", c.battery);
  w.str("profile", c.profile);
  w.str("reason", c.reason);
  w.str("text", c.text);
  w.num("soc_pct", c.soc ? std::optional<double>(static_cast<double>(*c.soc) * 100.0) : std::nullopt, 1);
  w.num("v", opt(c.v), 3);
  w.num("i", opt(c.i), 4);
  w.num("temp", opt(c.temp), 1);
  w.num("ah", opt(c.ah), 3);
  w.num("wh", opt(c.wh), 3);
  w.num("elapsed_s", secs(c.elapsed_ms), 0);
  w.num("remaining_s", secs(c.remaining_ms), 0);
  w.end();
  return finish(w, out, size);
}

uint32_t charge_major(const Charge& c) {
  Digest d;
  d.b(c.present).b(c.active).s(c.outcome).s(c.phase).s(c.reason).s(c.battery);
  return d.value();
}

size_t build_run(const Run& r, char* out, size_t size) {
  JsonWriter w(out, size);
  w.begin_object();
  w.boolean("active", r.present && r.active);
  if (!r.present) {
    for (const char* k : {"id", "kind", "name", "outcome", "end", "text", "step", "steps",
                          "step_kind", "target_w", "v_set", "i_set", "v", "i", "p", "ah", "wh",
                          "elapsed_s"}) {
      w.null(k);
    }
    w.end();
    return finish(w, out, size);
  }
  if (r.id) {
    w.uinteger("id", *r.id);
  } else {
    w.null("id");
  }
  w.str("kind", r.kind);
  w.str("name", r.name);
  w.str("outcome", r.outcome);
  w.str("end", r.end);
  w.str("text", r.text);
  if (r.step) {
    w.integer("step", *r.step);
  } else {
    w.null("step");
  }
  if (r.steps) {
    w.integer("steps", *r.steps);
  } else {
    w.null("steps");
  }
  w.str("step_kind", r.step_kind);
  w.num("target_w", opt(r.target_w), 2);
  w.num("v_set", opt(r.v_set), 3);
  w.num("i_set", opt(r.i_set), 4);
  w.num("v", opt(r.v), 3);
  w.num("i", opt(r.i), 4);
  w.num("p", opt(r.p), 3);
  w.num("ah", opt(r.ah), 3);
  w.num("wh", opt(r.wh), 3);
  w.num("elapsed_s", secs(r.elapsed_ms), 0);
  w.end();
  return finish(w, out, size);
}

uint32_t run_major(const Run& r) {
  Digest d;
  d.b(r.present).b(r.active).u(r.id ? *r.id : 0).s(r.outcome).s(r.end).i(r.step);
  return d.value();
}

size_t build_recording(const Recording& r, char* out, size_t size) {
  JsonWriter w(out, size);
  if (!r.active) {
    w.null(nullptr);
    return finish(w, out, size);
  }
  w.begin_object();
  w.str("id", r.id);
  w.str("name", r.name);
  w.str("source", r.source);
  w.num("elapsed_s", r.elapsed_s, 1);
  w.uinteger("bytes", r.bytes);
  if (r.left_s) {
    w.integer("left_s", *r.left_s);
  } else {
    w.null("left_s");
  }
  w.num("step_s", static_cast<double>(r.step_s), 3);
  w.end();
  return finish(w, out, size);
}

uint32_t recording_major(const Recording& r) {
  Digest d;
  d.b(r.active).s(r.active ? r.id : nullptr);
  return d.value();
}

size_t build_event(const Event& e, const char* utc, char* out, size_t size) {
  JsonWriter w(out, size);
  w.begin_object();
  w.uinteger("id", e.id);
  w.integer("t_ms", e.t_ms);
  w.str("utc", (utc != nullptr && utc[0] != '\0') ? utc : nullptr);
  w.str("level", event_level_name(e.level));
  w.str("name", e.name.data());
  w.str("text", e.text.data());
  w.end();
  return finish(w, out, size);
}

uint32_t payload_digest(const char* payload, size_t len) { return crc32(payload, len); }

bool PublishTimer::due(int64_t now_ms, uint32_t digest, uint32_t major) const {
  if (!have_) return true;
  if (now_ms < last_ms_) return true;  // the clock went back: do not wait for it
  if (major != major_) return true;
  const int64_t since = now_ms - last_ms_;
  if (digest != digest_ && since >= rule_.min_interval_ms) return true;
  if (rule_.max_interval_ms > 0 && since >= rule_.max_interval_ms) return true;
  return false;
}

void PublishTimer::published(int64_t now_ms, uint32_t digest, uint32_t major) {
  have_ = true;
  last_ms_ = now_ms;
  digest_ = digest;
  major_ = major;
}

int64_t PublishTimer::next_check_ms(int64_t now_ms, uint32_t digest, uint32_t major) const {
  if (due(now_ms, digest, major)) return now_ms;
  int64_t next = INT64_MAX;
  if (digest != digest_) next = last_ms_ + rule_.min_interval_ms;
  if (rule_.max_interval_ms > 0 && last_ms_ + rule_.max_interval_ms < next) {
    next = last_ms_ + rule_.max_interval_ms;
  }
  return next;
}

}  // namespace rdc::mqtt
