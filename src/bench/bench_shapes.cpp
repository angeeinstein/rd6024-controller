#include "bench_shapes.h"

#include <cmath>
#include <cstring>

namespace rdc::bench {

namespace {

bool is(JsonVariantConst v, const char* word) {
  const char* s = v.as<const char*>();
  return s != nullptr && std::strcmp(s, word) == 0;
}

// The object under `key` becomes the whole answer. False: there is none (null or missing).
bool lift(JsonDocument& d, const char* key) {
  if (!d[key].is<JsonObjectConst>()) return false;
  JsonDocument inner(d.allocator());
  inner.set(d[key]);
  for (const char* beside : {"recording", "record_note"})  // of a start with a recording (recorder_annotate)
    if (std::strcmp(key, beside) != 0 && !d.as<JsonObjectConst>()[beside].isUnbound()) inner[beside] = d[beside];
  d = std::move(inner);
  return true;
}

void rename(JsonDocument& d, const char* from, const char* to) {
  if (d[from].isNull()) return;
  d[to] = d[from];
  d.remove(from);
}

// "elapsed_ms": 1234 -> "elapsed_s": 1.2
void seconds(JsonDocument& d, const char* ms, const char* s) {
  const JsonVariantConst v = d[ms];
  if (v.is<double>()) d[s] = std::round(v.as<double>() / 100.0) / 10.0;
  else d[s] = nullptr;
  d.remove(ms);
}

void entry(JsonObject recording) {
  recording["active"] = is(recording["state"], "recording");
  recording.remove("cover");  // 64 numbers for the small curve of the controller's own page
}

bool missing(JsonDocument& d, const char* key) { return d.as<JsonObjectConst>()[key].isUnbound(); }

void charge(JsonDocument& d) {
  if (missing(d, "charge")) return;  // not what this firmware sends: left as it is
  if (!lift(d, "charge")) {
    d.clear();
    d["active"] = false;
    d["text"] = "No charge since the controller started.";
    d["outcome"] = nullptr;
    return;
  }
  seconds(d, "elapsed_ms", "elapsed_s");
  seconds(d, "remaining_ms", "remaining_s");
  seconds(d, "phase_ms", "phase_s");
}

void run(JsonDocument& d, std::optional<float> progress) {
  if (missing(d, "run")) return;
  if (!lift(d, "run")) {
    d.clear();
    d["active"] = false;
    d["state"] = "idle";
    d["text"] = "No program and no constant power since the controller started.";
    return;
  }
  const bool done = is(d["outcome"], "done"), active = !done && !is(d["outcome"], "aborted");
  d["active"] = active;
  d["state"] = active ? "running" : done ? "done" : "aborted";
  JsonDocument step(d.allocator());
  step.set(d["step"]);
  if (step["index"].is<int>()) {
    d["step"] = step["index"].as<int>() + 1;  // counted from 1, as in the sentences
    d["steps"] = step["count"];
    d["step_kind"] = step["kind"];
    if (step["repeat"].size() > 0) d["repeat"] = step["repeat"];
  } else {
    d["step"] = nullptr;
    d["steps"] = nullptr;
  }
  if (active && progress) d["progress"] = std::round(static_cast<double>(*progress) * 1000.0) / 1000.0;
  else if (done) d["progress"] = 1;
  else d["progress"] = nullptr;
  seconds(d, "elapsed_ms", "elapsed_s");
  d["remaining_s"] = nullptr;  // only the longest time is known: max_duration_s
}

// The setpoint second and the current last: the panel then draws the current over the voltage.
void results(JsonDocument& d) {
  struct Column {
    const char *from, *name, *unit;
  };
  static const Column kOrder[] = {
      {"step", "step", nullptr}, {"v_set", "v_set", "V"},       {"i_set", "i_set", "A"},
      {"t_s", "time", "s"},      {"samples", "samples", nullptr}, {"cc", "cc", nullptr},
      {"at_stop", "at_stop", nullptr}, {"p", "p", "W"},         {"v", "v", "V"},
      {"i", "i", "A"}};
  constexpr size_t kCount = sizeof(kOrder) / sizeof(kOrder[0]);
  size_t at[kCount];
  const JsonArrayConst have = d["columns"];
  if (have.size() != kCount) return;  // not what this firmware sends: left as it is
  for (size_t k = 0; k < kCount; ++k) {
    at[k] = kCount;
    size_t n = 0;
    for (JsonVariantConst c : have) {
      if (is(c, kOrder[k].from)) at[k] = n;
      ++n;
    }
    if (at[k] == kCount) return;
  }
  JsonDocument out(d.allocator());
  out["name"] = d["run"]["name"];
  out["run"] = d["run"];
  JsonArray columns = out["columns"].to<JsonArray>();
  for (const Column& c : kOrder) {
    JsonObject o = columns.add<JsonObject>();
    o["name"] = c.name;
    if (c.unit != nullptr) o["unit"] = c.unit;
  }
  JsonArray rows = out["rows"].to<JsonArray>();
  for (JsonArrayConst row : d["rows"].as<JsonArrayConst>()) {
    JsonArray r = rows.add<JsonArray>();
    for (size_t k = 0; k < kCount; ++k) r.add(row[at[k]]);
  }
  d = std::move(out);
}

}  // namespace

bool has_shape(Op op) {
  switch (op) {
    case Op::programs:
    case Op::battery_history:
    case Op::recordings:
    case Op::recording_start:
    case Op::recording_stop:
    case Op::charge_get:
    case Op::charge_start:
    case Op::charge_check:
    case Op::run_get:
    case Op::run_start:
    case Op::run_check:
    case Op::run_results:
    case Op::program_create:
    case Op::program_update: return true;
    default: return false;
  }
}

void shape(Op op, JsonDocument& d, std::optional<float> progress) {
  switch (op) {
    case Op::programs:
      rename(d, "programs", "sequences");
      for (JsonObject p : d["sequences"].as<JsonArray>()) p.remove("notes");  // long; get_sequence has them
      return;
    case Op::battery_history: return rename(d, "sessions", "charges");
    case Op::recordings:
      for (JsonObject r : d["recordings"].as<JsonArray>()) entry(r);
      return;
    case Op::recording_start:
    case Op::recording_stop:
      if (missing(d, "recording")) return;
      if (lift(d, "recording")) return entry(d.as<JsonObject>());
      d.clear();
      d["active"] = false;
      d["text"] = "No recording was running.";
      return;
    case Op::charge_get:
    case Op::charge_start: return charge(d);
    case Op::run_get:
    case Op::run_start: return run(d, progress);
    case Op::charge_check:
    case Op::run_check: lift(d, "check"); return;
    case Op::program_create:
    case Op::program_update: lift(d, "info"); return;
    case Op::run_results: return results(d);
    default: return;
  }
}

}  // namespace rdc::bench
