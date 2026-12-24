#include "bench_device.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "bench_shapes.h"

namespace rdc::bench {

using benchlink::Access;
using benchlink::ActionBuilder;
using benchlink::Level;

namespace {

constexpr int64_t kViewMs = 200;       // the supply answers 8 to 9 times a second
constexpr int64_t kSettleMs = 2000;    // a setting written and read back: normally 0.2 to 0.4 s
constexpr int64_t kStopMs = 2000;      // a STOP confirmed by the supply: normally within 0.5 s
constexpr uint32_t kStopAnswerMs = 2500;  // the library's own end of that wait
constexpr int64_t kUpdateMs = 25000;   // the hub waits 30 s for an answer
constexpr size_t kInlineMax = 40000;   // a longer JSON goes in pieces, as text

// The arguments as the JSON body of docs/spec/api.md.
class Body {
 public:
  explicit Body(const benchlink::Args& a) : args_(a.raw()) {}
  Body& take(const char* arg, const char* key) { return put(doc_.as<JsonObject>(), arg, key); }
  Body& take(const char* arg) { return take(arg, arg); }
  Body& option(const char* arg) { return put(object("options"), arg, arg); }
  JsonObject object(const char* key) {
    JsonObject o = doc_[key].as<JsonObject>();
    return o.isNull() ? doc_[key].to<JsonObject>() : o;
  }
  JsonDocument& doc() { return doc_; }
  std::string str() const {
    std::string s;
    if (doc_.overflowed()) return "{";  // out of memory: refused as unreadable, not run without a field
    serializeJson(doc_, s);
    return doc_.isNull() ? "{}" : s;
  }

 private:
  Body& put(JsonObject to, const char* arg, const char* key) {
    if (!args_[arg].isNull()) {
      if (to.isNull()) to = doc_.to<JsonObject>();
      to[key] = args_[arg];
    }
    return *this;
  }
  JsonObjectConst args_;
  JsonDocument doc_;
};

// The library takes the listed words in any case; the controller knows them in lowercase.
std::string lower(const char* s) {
  std::string out = s != nullptr ? s : "";
  for (char& c : out)
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  return out;
}

// "out1.v,out1.i": it becomes part of a query, so nothing but channel names.
bool channels_ok(const std::string& s) {
  for (char c : s)
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == ',')) return false;
  return true;
}

void add_query(std::string& q, const char* key, const std::string& value) {
  q += q.empty() ? "" : "&";
  q += key;
  q += "=";
  q += value;
}

void add_query(std::string& q, const benchlink::Args& a, const char* key) {
  if (!a.has(key)) return;
  char b[32];
  snprintf(b, sizeof(b), "%.10g", a.number(key));
  add_query(q, key, b);
}

void put(JsonObject o, const char* key, const std::optional<float>& v, int decimals = 4) {
  if (!v || !std::isfinite(*v)) {
    o[key] = nullptr;
    return;
  }
  const double f = std::pow(10.0, decimals);
  o[key] = std::round(static_cast<double>(*v) * f) / f;
}

double or_nan(const std::optional<float>& v) { return v ? static_cast<double>(*v) : NAN; }
double or_nan(const std::optional<bool>& v) { return v ? (*v ? 1.0 : 0.0) : NAN; }

const char* protection_words(Protection p) {
  switch (p) {
    case Protection::ovp: return "over-voltage protection (OVP)";
    case Protection::ocp: return "over-current protection (OCP)";
    default: return "supply's protection";
  }
}

// The protection that keeps the output off: as the supply reports it, or not reset yet.
Protection trip_of(const View& v) {
  return v.state.protection && *v.state.protection != Protection::none ? *v.state.protection : v.trip;
}
bool tripped(const View& v) { return trip_of(v) != Protection::none; }

// These wait for the presets too: they change them, or the OVP and OCP in force.
bool changes_presets(Op op) { return op == Op::preset_put || op == Op::protection_set; }

constexpr const char* kNoAnswer = "The supply does not answer now. Try again when it does (get_status).";

}  // namespace

bool is_quick(Op op) { return op < Op::limits_set; }

const char* op_name(Op op) {
  static const char* const kNames[] = {
      "set_output", "stop_release", "protection_reset", "protection_set", "preset_recall", "auto_off_get",
      "auto_off_set", "auto_off_clear", "limits_get", "charge_get", "charge_stop", "run_get", "run_stop",
      "info", "health", "presets_get", "supply_settings", "update_check", "update_result", "update_install",
      "limits_set", "preset_put", "profiles", "batteries", "battery_create", "battery_update",
      "battery_delete", "battery_history", "charge_check", "charge_start", "programs", "program_get",
      "program_create", "program_update",
      "program_delete", "run_check", "run_start", "run_results", "recordings", "recording_start",
      "recording_stop", "recording_marker", "recording_delete", "recording_data", "recording_csv",
      "history_recent", "history_long"};
  static_assert(sizeof(kNames) / sizeof(kNames[0]) == static_cast<size_t>(Op::history_long) + 1, "one name per Op");
  return kNames[static_cast<size_t>(op)];
}

bool Text::append(const char* data, size_t len) {
  if (len_ + len + 1 > cap_) {
    size_t cap = cap_ < 1024 ? 1024 : cap_ * 2;
    while (cap < len_ + len + 1) cap *= 2;
    char* p = static_cast<char*>(std::realloc(p_, cap));
    if (p == nullptr) return false;
    p_ = p;
    cap_ = cap;
  }
  std::memcpy(p_ + len_, data, len);
  len_ += len;
  p_[len_] = '\0';
  return true;
}

void Text::adopt(char* malloced) {
  std::free(p_);
  p_ = malloced;
  len_ = malloced != nullptr ? std::strlen(malloced) : 0;
  cap_ = malloced != nullptr ? len_ + 1 : 0;
}

BenchDevice::BenchDevice(benchlink::Platform& platform, Backend& backend, const Identity& id, const Ratings& ratings)
    : be_(backend), rat_(ratings), net_(platform), mem_(platform), dev_(platform), local_url_(id.local_url) {
  char about[480];
  char lost[120];
  if (id.off_after_s == 0) {
    snprintf(lost, sizeof(lost), "the output, a charge and a program go on (they are supervised in the controller)");
  } else {
    snprintf(lost, sizeof(lost), "the output is switched off after %lu s", static_cast<unsigned long>(id.off_after_s));
  }
  snprintf(about, sizeof(about),
           "Bench power supply %s with a controller that charges batteries, runs programs and records. Every "
           "setpoint is checked against the limits set by the owner. After a STOP or a tripped protection the output "
           "stays off until release_stop or reset_protection. When the connection to Benchlink is lost, %s.",
           rat_.model[0] != '\0' ? rat_.model.data() : "(Riden RD60xx)", lost);
  dev_.hub(id.hub)
      .device(id.device_id, id.key)
      .describe("power_supply", about)
      .vendor("Riden")
      .model(rat_.model[0] != '\0' ? rat_.model.data() : "RD60xx")
      .version("rd6024-controller/" + id.firmware)
      .trait("power_output/1")
      .trait("limits/1")
      .trait("telemetry/1")
      .trait("battery_charger/1")
      .trait("sequencer/1")
      .trait("recorder/1")
      .localUrl(id.local_url)
      .onEmergencyStop(
          [this](Reply& r) {
            be_.stop(r.by().name());  // first, whatever follows
            Open* o = open_slot();
            if (o == nullptr) return r.error("STOP is given and stays active. Whether the output is off could not be watched: ask with get_status.");
            o->wait = Wait::stop;
            o->until_ms = now() + kStopMs;
            o->reply = r;
            r.defer();
          },
          kStopAnswerMs);
  add_output();
  add_output_settings();
  add_limits();
  add_charging();
  add_batteries();
  add_programs();
  add_program_runs();
  add_waiting();
  add_recording();
  add_recording_data();
  add_controller();
  add_channels();
}

// ---- output ------------------------------------------------------------------------------------

void BenchDevice::add_output() {
  dev_.action("get_status",
              "The output (on or off, setpoints, measured voltage, current and power, CV or CC), a tripped protection, "
              "OVP and OCP, the limits, and what keeps the output from being changed. null means not known; only "
              "protection and locked are null when there is nothing. simulated: true means that no real supply is "
              "controlled.")
      .ui("Output", "readout")
      .order(0)
      .handler([this](Args&, Reply& r) {
        refresh(true);
        status_json(r.json());
      });
  dev_.action("set_output",
              "Set the voltage and/or the current limit and/or switch the output. Refused above the limits "
              "(get_limits), while a charge or a program controls the output, and while a STOP or a tripped protection "
              "is active. Switching off (enabled: false alone) always works, and ends a running charge or program. The "
              "measured values in the answer are from the moment of the change: look again after a second.")
      .mutating()
      .ui("Output")
      .order(1)
      .number("voltage_v", 0, rat_.v_max, "V", "Voltage setpoint")
      .widget("slider")
      .step(0.01)
      .channel("out1.v_set")
      .number("current_a", 0, rat_.i_max, "A", "Current limit")
      .widget("slider")
      .step(0.01)
      .channel("out1.i_set")
      .boolean("enabled", "Output on or off")
      .widget("toggle")
      .channel("out1.on")
      .handler([this](Args& a, Reply& r) {
        if (!a.has("voltage_v") && !a.has("current_a") && !a.has("enabled")) {
          r.error("Give voltage_v, current_a and/or enabled.");
          return;
        }
        const bool on = a.boolean("enabled", false);
        const bool off_only = a.has("enabled") && !on && !a.has("voltage_v") && !a.has("current_a");
        if (!off_only && blocked(r, on)) return;
        Request q;
        q.op = Op::set_output;
        q.body = Body(a).take("voltage_v", "v_set").take("current_a", "i_set").take("enabled", "on").str();
        const uint32_t failures = be_.write_failures();
        Answer x;
        quick(r, q, x);
        if (x.status != 200) return respond(q.op, r, x);
        std::optional<bool> want;
        if (a.has("enabled")) want = on;
        wait_settled(r, q.op, failures, "", want, off_only);
      });
  dev_.action("release_stop",
              "Release a STOP, so the output can be used again. The output stays off: switching it on is a separate "
              "set_output. Only when the user asked for it, and when the reason for the STOP is gone.")
      .mutating()
      .access(Access::Explicit)
      .confirm()
      .ui("Protection")
      .order(0)
      .handler([this](Args&, Reply& r) {
        refresh(true);
        if (!view_.state.stop_latched) {
          r.text("No STOP was active.");
          status_json(r.json());
          return;
        }
        if (view_.state.local) return r.error("Local mode is on: the controller does not read the supply, so it is not known whether the output is off. The STOP stays active.");
        // Released only while the output is known to be off: afterwards nothing else keeps it off.
        if (view_.state.link != LinkState::ok || !view_.state.on)
          return r.error("The supply does not answer, so it is not known whether the output is off. The STOP stays active.");
        if (*view_.state.on) return r.error("The output still reads on. The STOP stays active: look at the supply.");
        if (!be_.settled(false))  // this "off" may have been read before the STOP reached the supply
          return r.error("The supply has not confirmed the STOP yet, so it stays active. Try again in a moment.");
        Request q;
        q.op = Op::stop_release;
        Answer a;
        quick(r, q, a);
        if (a.status != 200) return respond(q.op, r, a);
        wait_settled(r, q.op, 0);
      });
  dev_.action("reset_protection",
              "Clear a tripped protection (OVP, OCP or over-temperature). The output stays off: switching it on is a "
              "separate set_output. Only when the user asked for it, and when the cause is found.")
      .mutating()
      .access(Access::Explicit)
      .confirm()
      .ui("Protection")
      .order(1)
      .handler([this](Args&, Reply& r) {
        refresh(true);
        if (view_.state.link != LinkState::ok) return r.error(kNoAnswer);
        if (!tripped(view_)) {  // a reset switches the output off: not for nothing
          r.text("No protection has tripped. Nothing was changed.");
          status_json(r.json());
          return;
        }
        std::string t = std::string("The ") + protection_words(trip_of(view_)) + " is reset. The output stays off.";
        const uint32_t failures = be_.write_failures();
        Request q;
        q.op = Op::protection_reset;
        Answer a;
        quick(r, q, a);
        if (a.status != 200) return respond(q.op, r, a);
        wait_settled(r, q.op, failures, std::move(t));
      });
}

void BenchDevice::add_output_settings() {
  dev_.action("set_protection",
              "Set the supply's own over-voltage and over-current protection (OVP, OCP). They switch the output off by "
              "themselves. OVP must be at least the voltage setpoint, OCP at least the current limit.")
      .mutating()
      .ui("Protection")
      .order(2)
      .number("ovp_v", 0, rat_.ovp_max, "V", "Over-voltage protection")
      .number("ocp_a", 0, rat_.ocp_max, "A", "Over-current protection")
      .handler([this](Args& a, Reply& r) {
        if (!a.has("ovp_v") && !a.has("ocp_a")) {
          r.error("Give ovp_v and/or ocp_a.");
          return;
        }
        Request q;
        q.op = Op::protection_set;
        q.body = Body(a).take("ovp_v", "ovp").take("ocp_a", "ocp").str();
        run(r, std::move(q));
      });
  dev_.action("get_presets", "The supply's nine presets M1 to M9: voltage, current, OVP, OCP and name.")
      .ui("Presets")
      .order(0)
      .handler([this](Args&, Reply& r) {
        Request q;
        q.op = Op::presets_get;
        run(r, std::move(q));
      });
  dev_.action("save_preset", "Store a preset in the supply. It does not change the output.")
      .mutating()
      .ui("Presets")
      .order(1)
      .integer("n", 1, 9, nullptr, "Preset number (M1 to M9)")
      .required()
      .number("voltage_v", 0, rat_.v_max, "V")
      .required()
      .number("current_a", 0, rat_.i_max, "A")
      .required()
      .number("ovp_v", 0, rat_.ovp_max, "V", "Over-voltage protection")
      .required()
      .number("ocp_a", 0, rat_.ocp_max, "A", "Over-current protection")
      .required()
      .string("name", 24, "A name for the preset")
      .handler([this](Args& a, Reply& r) {
        Request q;
        q.op = Op::preset_put;
        refresh(true);
        if (view_.state.link != LinkState::ok) return r.error(kNoAnswer);
        q.n = static_cast<int>(a.integer("n"));
        q.body = Body(a).take("voltage_v", "v").take("current_a", "i").take("ovp_v", "ovp").take("ocp_a", "ocp").take("name").str();
        run(r, std::move(q));
      });
  dev_.action("recall_preset",
              "Take over a stored preset: voltage, current, OVP and OCP. When the supply is set to \"output on at a "
              "recall\" (take_out), this also switches the output on.")
      .mutating()
      .ui("Presets")
      .order(2)
      .integer("n", 1, 9, nullptr, "Preset number (M1 to M9)")
      .required()
      .handler([this](Args& a, Reply& r) {
        if (blocked(r, true)) return;
        Request q;
        q.op = Op::preset_recall;
        q.n = static_cast<int>(a.integer("n"));
        run(r, std::move(q));
      });
  dev_.action("get_auto_off", "The conditions that switch the output off by themselves in manual use, and how far they are.")
      .ui("Auto-off")
      .order(0)
      .handler([this](Args&, Reply& r) {
        Request q;
        q.op = Op::auto_off_get;
        run(r, std::move(q));
      });
  dev_.action("set_auto_off",
              "Switch the output off by itself when one of the given conditions is met (manual use). The given ones "
              "replace the previous ones. enabled: false removes them all.")
      .mutating()
      .ui("Auto-off")
      .order(1)
      .boolean("enabled", "false: no automatic switch-off")
      .required()
      .number("on_for_s", 1, 31536000, "s", "After this time on")
      .number("i_below_a", 0, rat_.i_max, "A", "When the current stays below this")
      .number("i_below_for_s", 0, 86400, "s", "For how long it must stay below")
      .number("ah_above", 0, 100000, "Ah", "After this charge")
      .number("wh_above", 0, 1000000, "Wh", "After this energy")
      .number("v_above", 0, rat_.v_max, "V", "When the voltage is above this")
      .number("temp_above_c", -40, 125, "\xC2\xB0" "C", "When the temperature probe is above this")
      .string("at_utc", 32, "At this moment, such as 2026-12-18T10:00:00Z")
      .handler([this](Args& a, Reply& r) {
        Request q;
        q.op = a.boolean("enabled") ? Op::auto_off_set : Op::auto_off_clear;
        q.body = Body(a).take("on_for_s").take("i_below_a").take("i_below_for_s").take("ah_above").take("wh_above").take("v_above").take("temp_above_c").take("at_utc").str();
        run(r, std::move(q));
      });
}

// ---- limits ------------------------------------------------------------------------------------

void BenchDevice::add_limits() {
  dev_.action("get_limits", "The limits enforced on every setpoint, and the supply's ratings.")
      .ui("Limits")
      .order(0)
      .handler([this](Args&, Reply& r) {
        Request q;
        q.op = Op::limits_get;
        run(r, std::move(q));
      });
  dev_.action("set_limits",
              "Change the limits. Only when the user asked for exactly this change. Setpoints above new, lower limits "
              "are lowered to them, and a charge or program that no longer fits ends.")
      .mutating()
      .access(Access::Explicit)
      .confirm()
      .ui("Limits")
      .order(1)
      .number("v_max", 0.1, rat_.v_max, "V", "Voltage limit")
      .number("i_max", 0.01, rat_.i_max, "A", "Current limit")
      .number("p_max", 1, rat_.v_max * rat_.i_max, "W", "Power limit (voltage x current)")
      .handler([this](Args& a, Reply& r) {
        if (!a.has("v_max") && !a.has("i_max") && !a.has("p_max")) {
          r.error("Give v_max, i_max and/or p_max.");
          return;
        }
        Request q;
        q.op = Op::limits_set;
        q.body = Body(a).take("v_max").take("i_max").take("p_max").str();
        run(r, std::move(q));
      });
}

// ---- charging ----------------------------------------------------------------------------------

namespace {

// check_charge and start_charge take the same arguments, so what was checked is what starts.
void charge_args(ActionBuilder& b, float i_max) {
  b.string("battery_id", 11, "The battery, as list_batteries gives it (b3)")
      .required()
      .optionsFrom("list_batteries", "batteries")
      .choice("terminal", {"battery", "output"},
              "Where the battery is connected: the green battery terminal, or the red output terminal (packs with a BMS)")
      .required()
      .number("current_a", 0.001, i_max, "A", "Charge current. Without it, the charge profile decides")
      .string("finish_by_utc", 32, "Be done at this time instead, such as 2026-12-18T10:00:00Z")
      .boolean("storage", "Charge only to the storage voltage")
      .boolean("equalize", "Lead batteries: equalize")
      .boolean("maintain", "Keep the battery charged afterwards, where its profile has that (default: true)")
      .boolean("record", "Record the charge (without it: yes)");
}

std::string charge_body(const benchlink::Args& a) {
  Body b(a);
  b.take("battery_id");
  b.option("current_a").option("finish_by_utc").option("storage").option("equalize").option("maintain");
  b.object("options")["terminal"] = lower(a.string("terminal"));
  if (a.has("record") && !a.boolean("record")) b.object("options")["record"] = false;
  return b.str();
}

}  // namespace

void BenchDevice::add_charging() {
  dev_.action("list_charge_profiles", "The charge profiles built in: chemistry, voltages per cell and the profile_id that save_battery takes.")
      .ui("Charging")
      .order(0)
      .handler([this](Args&, Reply& r) {
        Request q;
        q.op = Op::profiles;
        run(r, std::move(q));
      });
  ActionBuilder check = dev_.action("check_charge",
                                    "Check a charge without starting it: measures the battery and says what would "
                                    "happen, or why it may not start. The output must be off.");
  check.ui("Charging").order(2);
  charge_args(check, rat_.i_max);
  check.handler([this](Args& a, Reply& r) {
    Request q;
    q.op = Op::charge_check;
    q.body = charge_body(a);
    run(r, std::move(q));
  });
  ActionBuilder start = dev_.action("start_charge",
                                    "Charge a battery from the library. Call check_charge with the same arguments "
                                    "first, tell the user what it says, and start only when they asked for it. A wrong "
                                    "battery or cell count is a fire hazard.");
  start.mutating().access(Access::Explicit).confirm().checkAction("check_charge").ui("Charging").order(3);
  charge_args(start, rat_.i_max);
  start.handler([this](Args& a, Reply& r) {
    if (blocked(r, true)) return;
    Request q;
    q.op = Op::charge_start;
    q.body = charge_body(a);
    run(r, std::move(q));
  });
  dev_.action("get_charge_status", "The running charge, or the last one: phase, voltage, current, charge, energy, time left and how it ended.")
      .ui("Charging")
      .order(4)
      .handler([this](Args&, Reply& r) {
        Request q;
        q.op = Op::charge_get;
        run(r, std::move(q));
      });
  dev_.action("stop_charge", "End the running charge with the output off. Unlike emergency_stop, nothing has to be released afterwards.")
      .mutating()
      .ui("Charging")
      .order(5)
      .handler([this](Args&, Reply& r) {
        stop_running(r, Op::charge_stop);
      });
}

void BenchDevice::add_batteries() {
  dev_.action("list_batteries", "The batteries in the controller's library, with their IDs.")
      .ui("Charging")
      .order(1)
      .handler([this](Args&, Reply& r) {
        Request q;
        q.op = Op::batteries;
        run(r, std::move(q));
      });
  dev_.action("save_battery",
              "Add a battery to the library, or change one (with battery_id; only the given fields change). The chemistry, "
              "the number of cells and the capacity decide how it is charged: take them from its label, never guess.")
      .mutating()
      .access(Access::Explicit)
      .confirm()
      .ui("Batteries")
      .order(0)
      .string("battery_id", 11, "The battery to change; without it a new one is added")
      .optionsFrom("list_batteries", "batteries")
      .string("name", 31)
      .string("profile_id", 47, "The charge profile, as list_charge_profiles gives it")
      .optionsFrom("list_charge_profiles", "profiles", "profile_id")
      .integer("cells", 1, 64, nullptr, "Cells in series")
      .number("capacity_ah", 0.001, 10000, "Ah")
      .number("max_charge_a", 0, 1000, "A", "Highest charge current; 0: the profile decides")
      .boolean("has_bms", "The pack has a battery management system")
      .boolean("temp_probe", "The supply's temperature probe is on this battery")
      .string("notes", 200)
      .handler([this](Args& a, Reply& r) {
        Body b(a);
        b.take("name").take("profile_id").take("cells").take("capacity_ah").take("has_bms").take("temp_probe").take("notes");
        if (a.has("max_charge_a")) {
          if (a.number("max_charge_a") > 0) b.take("max_charge_a");
          else b.doc()["max_charge_a"] = nullptr;
        }
        Request q;
        q.op = a.has("battery_id") ? Op::battery_update : Op::battery_create;
        q.id = a.string("battery_id");
        q.body = b.str();
        run(r, std::move(q));
      });
  dev_.action("delete_battery", "Remove a battery and its history from the library.")
      .mutating()
      .access(Access::Explicit)
      .confirm()
      .ui("Batteries")
      .order(1)
      .string("battery_id", 11)
      .required()
      .optionsFrom("list_batteries", "batteries")
      .handler([this](Args& a, Reply& r) {
        Request q;
        q.op = Op::battery_delete;
        q.id = a.string("battery_id");
        run(r, std::move(q));
      });
  dev_.action("get_charge_history", "The last charges of a battery (at most 50): capacity, energy, duration, resistance and how they ended.")
      .ui("Batteries")
      .order(2)
      .string("battery_id", 11)
      .required()
      .optionsFrom("list_batteries", "batteries")
      .handler([this](Args& a, Reply& r) {
        Request q;
        q.op = Op::battery_history;
        q.id = a.string("battery_id");
        run(r, std::move(q));
      });
}

// ---- programs ----------------------------------------------------------------------------------

namespace {

#define BENCH_CONDITIONS(about) \
  R"({"type":"array","description":")" about R"(","items":{"type":"object","required":["what"],"properties":{"what":{"type":"string","enum":["v","i","p","temp","temp_int","ah","wh","mode"]},"above":{"type":"number"},"below":{"type":"number"},"is":{"type":"string","enum":["cc","cv"],"description":"for mode"},"for_s":{"type":"number","minimum":0,"maximum":86400,"description":"held this long"}}}})"

// The form of a program (docs/spec/automation.md "Program format"), for whoever writes one. The
// controller's own check decides (validate_program), and names every problem.
constexpr const char* kProgramSchema =
    R"({"type":"object","description":"Units: V, A, W, s, degrees C, Ah, Wh","required":["format","name","max_duration_s","steps"],"properties":{)"
    R"("format":{"type":"integer","enum":[1]},"name":{"type":"string","maxLength":63},"notes":{"type":"string"},)"
    R"("max_duration_s":{"type":"number","minimum":1,"maximum":2592000,"description":"Ends the run at the latest then; longer than all steps together"},)"
    R"("end":{"type":"string","enum":["off","hold"],"description":"hold: the output stays on at the end. Without it: off"},)"
    R"("abort_if":)" BENCH_CONDITIONS("Any of them ends the run early, output off") R"(,)"
    R"("stop_if":)" BENCH_CONDITIONS("Any of them ends the run as done") R"(,)"
    R"("steps":{"type":"array","minItems":1,"maxItems":256,"description":"Each step is an object with exactly one of these fields","items":{"type":"object","properties":{)"
    R"("set":{"type":"object","description":"at once; step 1 needs v and i","properties":{"v":{"type":"number"},"i":{"type":"number"},"on":{"type":"boolean"}}},)"
    R"("ramp":{"type":"object","description":"to v or i, with rate (per s) or time_s","properties":{"v":{"type":"number"},"i":{"type":"number"},"rate":{"type":"number"},"time_s":{"type":"number"}}},)"
    R"("hold":{"type":"object","required":["time_s"],"properties":{"time_s":{"type":"number"}}},)"
    R"("wait_until":{"type":"object","required":["what","timeout_s"],"description":"a condition as in abort_if","properties":{"what":{"type":"string"},"above":{"type":"number"},"below":{"type":"number"},"is":{"type":"string"},"for_s":{"type":"number"},"timeout_s":{"type":"number"},"on_timeout":{"type":"string","enum":["abort","next"]}}},)"
    R"("repeat":{"type":"object","required":["times","steps"],"properties":{"times":{"type":"integer","minimum":1,"maximum":10000},"steps":{"type":"array","description":"steps as here, up to 4 deep","items":{"type":"object"}}}},)"
    R"("measure":{"type":"object","description":"a row of the results","properties":{"settle_s":{"type":"number"},"samples":{"type":"integer","minimum":1,"maximum":50}}}}}}}})";
constexpr const char* kProgramHere = R"({"type":"object","description":"A whole program instead, in the form that save_sequence describes. It is not stored"})";
constexpr const char* kAbortIf = BENCH_CONDITIONS("Any of them ends it early, output off");

}  // namespace

// The body {"program_id": ...} or {"program": {...}}, with `more` in it. The program goes from the message
// straight into the text: a copy as a JsonDocument needs about 2 KB of stack for each loop in it, and how
// deep it goes is checked only later. Returns what is wrong, or nullptr.
const char* BenchDevice::program_of(Args& a, const JsonDocument& more, std::string& body) {
  if (a.has("sequence_id") == a.has("program")) return "Give either sequence_id (a stored program) or program (a whole one).";
  if (more.overflowed()) return "The controller has no memory for this now. Try again in a moment.";
  body = a.has("program") ? "{\"program\":" : "{\"program_id\":";
  std::string part;
  serializeJson(a.raw()[a.has("program") ? "program" : "sequence_id"], part);
  body += part;
  for (JsonPairConst p : more.as<JsonObjectConst>()) {
    serializeJson(p.value(), part);
    body += std::string(",\"") + p.key().c_str() + "\":" + part;
  }
  body += "}";
  return nullptr;
}

void BenchDevice::add_programs() {
  dev_.action("list_sequences", "The stored programs (sequences) and the built-in examples, with their IDs, steps and duration.")
      .ui("Programs")
      .order(0)
      .handler([this](Args&, Reply& r) {
        Request q;
        q.op = Op::programs;
        run(r, std::move(q));
      });
  dev_.action("get_sequence", "A stored program with all its steps.")
      .ui("Programs")
      .order(1)
      .string("sequence_id", 47, "As list_sequences gives it (p3)")
      .required()
      .optionsFrom("list_sequences", "sequences")
      .handler([this](Args& a, Reply& r) {
        Request q;
        q.op = Op::program_get;
        q.id = a.string("sequence_id");
        run(r, std::move(q));
      });
  dev_.action("save_sequence",
              "Store a program, or replace a stored one (with sequence_id). It is checked first and does not run. The built-in "
              "examples (get_sequence) show the form. Step 1 must set v and i.")
      .mutating()
      .ui("Programs")
      .order(8)
      .object("program", kProgramSchema)
      .required()
      .string("sequence_id", 47, "The stored program to replace; without it a new one is added")
      .handler([this](Args& a, Reply& r) {
        Request q;
        q.op = a.has("sequence_id") ? Op::program_update : Op::program_create;
        q.id = a.string("sequence_id");
        serializeJson(a.object("program"), q.body);
        run(r, std::move(q));
      });
  dev_.action("delete_sequence", "Delete a stored program. The built-in examples stay.")
      .mutating()
      .confirm()
      .ui("Programs")
      .order(9)
      .string("sequence_id", 47)
      .required()
      .optionsFrom("list_sequences", "sequences")
      .handler([this](Args& a, Reply& r) {
        Request q;
        q.op = Op::program_delete;
        q.id = a.string("sequence_id");
        run(r, std::move(q));
      });
  dev_.action("check_sequence", "Check a stored program (sequence_id) or one given here (program) without running it: its highest voltage, current "
                                "and power, its duration, or why it cannot run.")
      .ui("Programs")
      .order(2)
      .string("sequence_id", 47, "A stored program, as list_sequences gives it (p3)")
      .optionsFrom("list_sequences", "sequences")
      .object("program", kProgramHere)
      .handler([this](Args& a, Reply& r) {
        Request q;
        if (const char* wrong = program_of(a, JsonDocument(), q.body)) {  // in the form of a check: it cannot run
          r.text(wrong);
          JsonObject j = r.json();
          j["ok"] = false;
          j["message"] = wrong;
          return r.send();
        }
        q.op = Op::run_check;
        run(r, std::move(q));
      });
  dev_.action("get_sequence_status", "The running program or constant power, or the last one: step, time, measured values and how it ended.")
      .ui("Programs")
      .order(5)
      .handler([this](Args&, Reply& r) {
        Request q;
        q.op = Op::run_get;
        run(r, std::move(q));
      });
  dev_.action("get_sequence_results", "The readings taken by the measuring steps of the running or last program (a sweep's curve), as columns and rows.")
      .ui("Programs")
      .order(6)
      .handler([this](Args&, Reply& r) {
        Request q;
        q.op = Op::run_results;
        run(r, std::move(q));
      });
}

void BenchDevice::add_program_runs() {
  dev_.action("run_sequence",
              "Run a stored program (sequence_id) or one given here (program). It controls the output until it ends. The answer comes at the start: follow it with "
              "get_sequence_status or wait_until. The output must be off.")
      .mutating()
      .checkAction("check_sequence")
      .ui("Programs")
      .order(3)
      .string("sequence_id", 47, "A stored program, as list_sequences gives it (p3)")
      .optionsFrom("list_sequences", "sequences")
      .object("program", kProgramHere)
      .string("revision", 8, "The revision from check_sequence: refused when the program was changed since")
      .boolean("record", "Record it, one value a second")
      .handler([this](Args& a, Reply& r) {
        if (blocked(r, true)) return;
        JsonDocument more;
        if (a.has("revision") && a.has("sequence_id")) more["revision"] = a.string("revision");
        if (a.boolean("record")) more["record"].to<JsonObject>();
        Request q;
        if (const char* wrong = program_of(a, more, q.body)) return r.error(wrong);
        q.op = Op::run_start;
        run(r, std::move(q));
      });
  dev_.action("run_constant_power",
              "Hold the power of a load constant by adjusting the voltage or the current. It controls the output until "
              "it ends. The output must be off.")
      .mutating()
      .ui("Programs")
      .order(4)
      .number("target_w", 0.001, rat_.v_max * rat_.i_max, "W", "The power to hold")
      .required()
      .number("v_max", 0, rat_.v_max, "V", "Never above this voltage")
      .required()
      .number("i_max", 0, rat_.i_max, "A", "Never above this current")
      .required()
      .choice("adjust", {"v", "i"}, "Adjust the voltage (v) or the current (i)")
      .number("start", 0, rat_.v_max, nullptr, "The value to start from, in V or A")
      .number("duration_s", 0, 31536000, "s", "0: until it is stopped")
      .number("tolerance", 0, 1, nullptr, "0.01 is 1 %")
      .array("abort_if", kAbortIf)
      .string("name", 47)
      .boolean("record", "Record it, one value a second")
      .handler([this](Args& a, Reply& r) {
        if (blocked(r, true)) return;
        Body b(a);
        JsonObject p = b.object("power");
        for (const char* k : {"target_w", "v_max", "i_max", "start", "duration_s", "tolerance", "abort_if", "name"})
          if (a.has(k)) p[k] = a.raw()[k];
        if (a.has("adjust")) p["adjust"] = lower(a.string("adjust"));
        if (a.boolean("record")) b.object("record");
        if (b.doc().overflowed()) return r.error("The controller has no memory for this now. Try again in a moment.");
        Request q;
        q.op = Op::run_start;
        q.body = b.str();
        run(r, std::move(q));
      });
  dev_.action("stop_sequence", "End the running program or constant power with the output off. Unlike emergency_stop, nothing has to be released afterwards.")
      .mutating()
      .ui("Programs")
      .order(7)
      .handler([this](Args&, Reply& r) {
        stop_running(r, Op::run_stop);
      });
}

// ---- waiting -----------------------------------------------------------------------------------

namespace {

// As in Until, in the same order; the names of the readings are those of get_status.
constexpr const char* kUntil[] = {"charge_end", "program_end", "output_off", "voltage_v", "current_a", "power_w", "battery_v", "temp_probe_c"};

}  // namespace

void BenchDevice::add_waiting() {
  dev_.action("wait_until",
              "Wait until the charge or the program has ended, the output is off, or a reading is above or below a value or "
              "steady. It changes nothing, and other actions go on meanwhile. Give the call a timeout_ms of at least "
              "timeout_s x 1000 + 10000. When the time is over it answers with reached: false, and can be called again.")
      .concurrent()
      .ui("Waiting")
      .order(0)
      .choice("what", {kUntil[0], kUntil[1], kUntil[2], kUntil[3], kUntil[4], kUntil[5], kUntil[6], kUntil[7]}, "What to wait for")
      .required()
      .number("above", "A reading: until it is above this")
      .number("below", "A reading: until it is below this")
      .number("within", "A reading: until it is steady, so its highest and lowest value over for_s are at most this far apart")
      .number("for_s", 0, 120, "s", "It must hold this long. Without it: at once, or 5 s with within")
      .number("timeout_s", 1, 280, "s", "Wait at most this long. Without it: 60")
      .handler([this](Args& a, Reply& r) { start_waiting(a, r); });
}

void BenchDevice::start_waiting(Args& a, Reply& r) {
  const std::string what = lower(a.string("what"));
  Until until = Until::charge_end;
  for (size_t k = 0; k < sizeof(kUntil) / sizeof(kUntil[0]); ++k)
    if (what == kUntil[k]) until = static_cast<Until>(k);
  const bool reading = until >= Until::voltage_v;
  const bool wish = a.has("above") || a.has("below") || a.has("within");
  if (reading && !wish) return r.error("Give above, below and/or within for a reading.");
  if (!reading && (wish || a.has("for_s"))) return r.error("above, below, within and for_s are for a reading, such as current_a.");
  if (a.has("within") && !(a.number("within") > 0)) return r.error("within must be above 0.");
  Open* o = open_slot();
  if (o == nullptr) return r.error("The controller is busy. Try again in a moment.");
  refresh(true);
  o->wait = Wait::until;
  o->until = until;
  if (a.has("above")) o->rule.above = static_cast<float>(a.number("above"));
  if (a.has("below")) o->rule.below = static_cast<float>(a.number("below"));
  if (a.has("within")) o->rule.within = static_cast<float>(a.number("within"));
  const double for_s = a.number("for_s", a.has("within") ? 5 : 0), timeout_s = a.number("timeout_s", 60);
  o->rule.for_ms = static_cast<int64_t>(for_s * 1000);
  o->since_ms = now();
  o->until_ms = now() + static_cast<int64_t>(timeout_s * 1000);
  o->stopped = view_.state.stop_latched;
  o->tripped = tripped(view_);
  if (a.has("within") && for_s <= 0) {
    *o = Open();
    return r.error("Give for_s with within: over this time the reading must be steady.");
  }
  if (for_s >= timeout_s) {
    *o = Open();
    return r.error("timeout_s must be longer than for_s.");
  }
  o->reply = r;
  r.defer();
  step_waiting(*o, true);
}

void BenchDevice::step_waiting(Open& o, bool first) {
  const mqtt::State& s = view_.state;
  const bool live = s.link == LinkState::ok;
  std::optional<float> v;
  switch (o.until) {
    case Until::charge_end:
      if (!view_.charge_active) return finish_waiting(o, true, first ? "No charge is running." : "The charge has ended.");
      break;
    case Until::program_end:
      if (!view_.run_active) return finish_waiting(o, true, first ? "No program and no constant power is running." : "The program has ended.");
      break;
    case Until::output_off:
      if (live && s.on && !*s.on) return finish_waiting(o, true, "The output is off.");
      break;
    case Until::voltage_v: v = s.v; break;
    case Until::current_a: v = s.i; break;
    case Until::power_w: v = s.p; break;
    case Until::battery_v: v = view_.v_bat; break;
    case Until::temp_probe_c: v = s.temp_ext; break;
  }
  if (o.until >= Until::voltage_v) {
    if (s.stop_latched && !o.stopped) return finish_waiting(o, false, "STOP was pressed: the waiting ends.");
    if (tripped(view_) && !o.tripped) return finish_waiting(o, false, std::string("The ") + protection_words(trip_of(view_)) + " tripped: the waiting ends.");
    if (o.rule.step(now(), live ? v : std::nullopt)) return finish_waiting(o, true, "Reached.");
  }
  if (now() < o.until_ms) return;
  finish_waiting(o, false, live ? "Not reached in this time." : "Not reached in this time: the supply does not answer.");
}

void BenchDevice::finish_waiting(Open& open, bool reached, std::string text) {
  Open o = open;
  open = Open();
  Reply r = o.reply;
  JsonDocument d(&mem_);
  const bool charge = o.until == Until::charge_end;
  if (charge || o.until == Until::program_end) {
    Request q;
    q.op = charge ? Op::charge_get : Op::run_get;
    Answer a;
    be_.quick(q, a);
    if (a.status == 200 && !deserializeJson(d, a.json.data(), a.json.size(), DeserializationOption::NestingLimit(40))) {
      shaped(q.op, d);
      const bool any = d["active"].as<bool>() || !d["outcome"].isNull();  // else: "none since the start"
      if (any && d["text"].is<const char*>()) text += std::string(" ") + d["text"].as<const char*>();
    }
  }
  r.text(text);
  JsonObject j = r.json();
  j["reached"] = reached;
  j["waited_s"] = std::round(static_cast<double>(now() - o.since_ms) / 100.0) / 10.0;
  j["message"] = text;
  if (charge || o.until == Until::program_end) j[charge ? "charge" : "sequence"] = d;
  else status_json(j["status"].to<JsonObject>());
  r.send();
}

// ---- recording ---------------------------------------------------------------------------------

void BenchDevice::add_recording() {
  dev_.action("list_recordings", "The recordings on the controller, and the space left.")
      .ui("Recording")
      .order(0)
      .handler([this](Args&, Reply& r) {
        Request q;
        q.op = Op::recordings;
        run(r, std::move(q));
      });
  dev_.action("start_recording", "Record the readings to the controller's memory.")
      .mutating()
      .ui("Recording")
      .order(1)
      .string("name", 48)
      .string("channels", 100, "Such as out1.v,out1.i,temp.ext. Without it: voltage, current, power and output")
      .integer("step_s", 0, 60, "s", "0: every reading; or 1, 2, 5, 10, 30, 60")
      .number("max_duration_s", 1, 31536000, "s", "End after this time")
      .handler([this](Args& a, Reply& r) {
        Body b(a);
        b.take("name").take("step_s").take("max_duration_s");
        if (a.has("channels")) {
          const std::string c = a.string("channels");
          if (!channels_ok(c)) {
            r.error("channels must be names such as out1.v,out1.i, separated by commas.");
            return;
          }
          JsonArray list = b.doc()["channels"].to<JsonArray>();
          for (size_t from = 0; from <= c.size();) {
            size_t to = c.find(',', from);
            if (to == std::string::npos) to = c.size();
            if (to > from) list.add(c.substr(from, to - from));
            from = to + 1;
          }
        }
        Request q;
        q.op = Op::recording_start;
        q.body = b.str();
        run(r, std::move(q));
      });
  dev_.action("stop_recording", "End the running recording.")
      .mutating()
      .ui("Recording")
      .order(2)
      .handler([this](Args&, Reply& r) {
        Request q;
        q.op = Op::recording_stop;
        run(r, std::move(q));
      });
  dev_.action("add_marker", "Add a note to a recording: now to the running one, or at a time of a finished one.")
      .mutating()
      .ui("Recording")
      .order(3)
      .string("recording_id", 11, "As list_recordings gives it (r12)")
      .required()
      .optionsFrom("list_recordings", "recordings")
      .string("text", 200)
      .required()
      .number("t_s", 0, 1e9, "s", "Time since the start of the recording. Without it: now")
      .handler([this](Args& a, Reply& r) {
        Request q;
        q.op = Op::recording_marker;
        q.id = a.string("recording_id");
        q.body = Body(a).take("text").take("t_s").str();
        run(r, std::move(q));
      });
  dev_.action("delete_recording", "Delete a recording from the controller.")
      .mutating()
      .access(Access::Explicit)
      .confirm()
      .ui("Recording")
      .order(9)
      .string("recording_id", 11)
      .required()
      .optionsFrom("list_recordings", "recordings")
      .handler([this](Args& a, Reply& r) {
        Request q;
        q.op = Op::recording_delete;
        q.id = a.string("recording_id");
        run(r, std::move(q));
      });
}

void BenchDevice::add_recording_data() {
  dev_.action("get_recording_data",
              "The values of a recording as numbers, with its markers. With more readings than max_points, each point is "
              "the minimum, maximum and mean of several. A recording that still runs comes up to now; asked again within 4 s, "
              "its newest seconds may be missing.")
      .ui("Recording")
      .order(4)
      .string("recording_id", 11)
      .required()
      .optionsFrom("list_recordings", "recordings")
      .string("channels", 100, "Such as out1.v,out1.i. Without it: all")
      .number("from_s", 0, 1e9, "s", "From this time since the start")
      .number("to_s", 0, 1e9, "s")
      .integer("max_points", 1, 2000, nullptr, "Without it: 500")
      .handler([this](Args& a, Reply& r) {
        Request q;
        q.op = Op::recording_data;
        q.id = a.string("recording_id");
        const std::string c = a.string("channels");
        if (!channels_ok(c)) {
          r.error("channels must be names such as out1.v,out1.i, separated by commas.");
          return;
        }
        if (!c.empty()) add_query(q.query, "channels", c);
        add_query(q.query, a, "from_s");
        add_query(q.query, a, "to_s");
        add_query(q.query, "max_points", std::to_string(a.integer("max_points", 500)));
        run(r, std::move(q));
      });
  dev_.action("get_recording_csv", "A recording as a CSV file (comma, decimal point, UTC). For a long one, give from_s and to_s.")
      .ui("Recording")
      .order(5)
      .string("recording_id", 11)
      .required()
      .optionsFrom("list_recordings", "recordings")
      .number("from_s", 0, 1e9, "s", "From this time since the start")
      .number("to_s", 0, 1e9, "s")
      .handler([this](Args& a, Reply& r) {
        Request q;
        q.op = Op::recording_csv;
        q.id = a.string("recording_id");
        add_query(q.query, "bom", "false");
        add_query(q.query, a, "from_s");
        add_query(q.query, a, "to_s");
        run(r, std::move(q));
      });
  dev_.action("get_history",
              "What the supply did lately, also without a recording: up to 10 minutes in detail, beyond that as minimum, "
              "maximum and mean over at least a minute.")
      .ui("Recording")
      .order(6)
      .integer("minutes", 1, 525600, "min", "How far back. Without it: 10")
      .integer("max_points", 1, 2000, nullptr, "Without it: 300")
      .handler([this](Args& a, Reply& r) {
        Request q;
        q.n = static_cast<int>(a.integer("minutes", 10));
        q.op = q.n <= 10 ? Op::history_recent : Op::history_long;
        add_query(q.query, "max_points", std::to_string(a.integer("max_points", 300)));
        run(r, std::move(q));
      });
}

// ---- supply and controller -----------------------------------------------------------------------

void BenchDevice::add_controller() {
  dev_.action("get_info", "The supply (model, serial number, firmware, settings, clock, connection quality) and the controller (version, address). simulated: true means that no real supply is controlled.")
      .ui("Supply")
      .order(0)
      .handler([this](Args&, Reply& r) {
        Request q;
        q.op = Op::info;
        run(r, std::move(q));
      });
  dev_.action("set_supply_settings",
              "The supply's own settings. boot_power switches the output on by itself at power-up, and take_out at every "
              "preset recall: only when the user asked for exactly that.")
      .mutating()
      .access(Access::Explicit)
      .confirm()
      .ui("Supply")
      .order(1)
      .integer("backlight", 0, 5, nullptr, "Display brightness")
      .boolean("buzzer", "Key beeps")
      .boolean("boot_power", "Output on at power-up")
      .boolean("take_ok", "Ask for OK at a preset recall")
      .boolean("take_out", "Output on at a preset recall")
      .boolean("logo", "Show the logo at power-up")
      .handler([this](Args& a, Reply& r) {
        if (a.raw().size() == 0) {
          r.error("Give at least one setting.");
          return;
        }
        Request q;
        q.op = Op::supply_settings;
        q.body = Body(a).take("backlight").take("buzzer").take("boot_power").take("take_ok").take("take_out").take("logo").str();
        run(r, std::move(q));
      });
  dev_.action("get_health", "The controller's health: uptime, restarts, memory, tasks and the last crash.")
      .ui("Controller")
      .order(0)
      .handler([this](Args&, Reply& r) {
        Request q;
        q.op = Op::health;
        run(r, std::move(q));
      });
  dev_.action("check_update", "Look for a newer controller firmware.")
      .access(Access::Dashboard)
      .ui("Controller")
      .order(1)
      .handler([this](Args&, Reply& r) {
        Request q;
        q.op = Op::update_check;
        Answer a;
        quick(r, q, a);
        if (a.status != 200) return respond(q.op, r, a);
        if (Open* o = open_slot()) {
          o->wait = Wait::update;
          o->op = Op::update_result;
          o->until_ms = now() + kUpdateMs;
          o->reply = r;
          r.defer();
        } else {
          r.error("The controller is busy. Try again in a moment.");
        }
      });
  dev_.action("install_update", "Install the version that check_update found; the controller then restarts. Refused while the output is on.")
      .mutating()
      .access(Access::Dashboard)
      .confirm()
      .ui("Controller")
      .order(2)
      .string("version", 23, "As check_update showed it, such as 0.1.7")
      .required()
      .handler([this](Args& a, Reply& r) {
        Request q;
        q.op = Op::update_install;
        q.id = a.string("version");
        run(r, std::move(q));
      });
}

// ---- live values ---------------------------------------------------------------------------------

void BenchDevice::channel(const char* name, const char* unit, const char* label, std::function<double(const View&)> get) {
  dev_.telemetry(name, unit, label).every(1000, [this, get = std::move(get)] {
    // Without an answering supply the last readings are old: unknown, not frozen.
    return view_.state.link == LinkState::ok ? get(view_) : NAN;
  });
}

void BenchDevice::add_channels() {
  channel("out1.v", "V", "Voltage", [](const View& v) { return or_nan(v.state.v); });
  channel("out1.i", "A", "Current", [](const View& v) { return or_nan(v.state.i); });
  channel("out1.p", "W", "Power", [](const View& v) { return or_nan(v.state.p); });
  channel("out1.on", nullptr, "Output on", [](const View& v) { return or_nan(v.state.on); });
  channel("out1.v_set", "V", "Voltage setpoint", [](const View& v) { return or_nan(v.state.v_set); });
  channel("out1.i_set", "A", "Current limit", [](const View& v) { return or_nan(v.state.i_set); });
  channel("out1.cc", nullptr, "Constant current", [](const View& v) {
    if (!v.state.on || (*v.state.on && !v.state.mode)) return static_cast<double>(NAN);
    return *v.state.on && *v.state.mode == OutputMode::cc ? 1.0 : 0.0;
  });
  channel("in.v", "V", "Input voltage", [](const View& v) { return or_nan(v.state.v_in); });
  channel("temp.int", "\xC2\xB0" "C", "Temperature inside", [](const View& v) { return or_nan(v.state.temp_int); });
  channel("temp.ext", "\xC2\xB0" "C", "Temperature probe", [](const View& v) { return or_nan(v.state.temp_ext); });
  channel("bat.v", "V", "Battery terminal", [](const View& v) { return or_nan(v.v_bat); });
  channel("bat.ah", "Ah", "Charge", [](const View& v) { return or_nan(v.state.ah); });
  channel("bat.wh", "Wh", "Energy", [](const View& v) { return or_nan(v.state.wh); });
  channel("charge.soc", "%", "State of charge", [](const View& v) { return v.charge_active ? or_nan(v.soc) * 100 : NAN; });
  channel("run.progress", "%", "Program", [](const View& v) { return v.run_active ? or_nan(v.run_progress) * 100 : NAN; });
}

// ---- requests ------------------------------------------------------------------------------------

void BenchDevice::refresh(bool now) {
  if (!now && viewed_ms_ >= 0 && this->now() - viewed_ms_ < kViewMs) return;
  viewed_ms_ = this->now();
  be_.view(view_);
  auto track = [this](bool active, int64_t& since) { since = !active ? -1 : since < 0 ? this->now() : since; };
  track(view_.state.stop_latched, stop_since_ms_);
  track(tripped(view_), trip_since_ms_);
}

std::string BenchDevice::for_how_long(int64_t since_ms) const {
  const long s = static_cast<long>((now() - since_ms) / 1000);
  char b[48];
  if (since_ms < 0 || s < 1) return "";
  if (s < 120) snprintf(b, sizeof(b), " for %ld s", s);
  else if (s < 7200) snprintf(b, sizeof(b), " for %ld min", s / 60);
  else snprintf(b, sizeof(b), " for %ld h", s / 3600);
  return b;
}

// A STOP or a tripped protection is released only by its own action, never on the way (the owner's
// rule): everything that would use the output is refused with what is active.
bool BenchDevice::blocked(Reply& r, bool switches_on) {
  refresh(true);
  if (view_.state.stop_latched) {
    r.error("STOP has been active" + for_how_long(stop_since_ms_) + ": the output stays off until it is released (release_stop).");
    return true;
  }
  if (switches_on && tripped(view_)) {
    r.error(std::string("The ") + protection_words(trip_of(view_)) + " has been tripped" + for_how_long(trip_since_ms_) +
            ": the output stays off until it is reset (reset_protection).");
    return true;
  }
  return false;
}

// The answer in Benchlink's form, with what only the state knows.
void BenchDevice::shaped(Op op, JsonDocument& d) {
  shape(op, d, view_.run_active ? view_.run_progress : std::nullopt);
  if (op == Op::charge_get && view_.charge_waiting) {  // the API has no charge yet
    d["active"] = true;
    d["text"] = "A charge from before the restart waits to resume, until the time and fresh readings are there.";
  }
}

void BenchDevice::quick(Reply& r, Request& q, Answer& a) {
  q.by = r.by().name();
  be_.quick(q, a);
}

std::string who(const std::string& by) {
  std::string name;
  for (char c : by)
    if (static_cast<unsigned char>(c) >= 0x20 && c != 0x7f) name += c;
  char cut[33];
  copy_text(cut, sizeof(cut), name.c_str());
  return cut[0] != '\0' ? std::string("Benchlink (") + cut + ")" : "Benchlink";
}

const char* deed(const Request& q) {
  switch (q.op) {
    case Op::set_output:
      return q.body.find("\"on\":true") != std::string::npos    ? "output switched on"
             : q.body.find("\"on\":false") != std::string::npos ? "output switched off"
                                                                : nullptr;  // a setpoint alone: too many of them
    case Op::protection_set: return "protection settings changed";
    case Op::limits_set: return "limits changed";
    case Op::preset_put: return "preset stored";
    case Op::preset_recall: return "preset loaded";
    case Op::supply_settings: return "settings of the supply changed";
    case Op::auto_off_set: return "automatic off set";
    case Op::auto_off_clear: return "automatic off removed";
    case Op::battery_create: return "battery added";
    case Op::battery_update: return "battery changed";
    case Op::battery_delete: return "battery deleted";
    case Op::charge_start: return "charge started";
    case Op::program_create: return "program added";
    case Op::program_update: return "program changed";
    case Op::program_delete: return "program deleted";
    case Op::run_start: return "program or constant power started";
    case Op::recording_start: return "recording started";
    case Op::recording_stop: return "recording stopped";
    case Op::recording_delete: return "recording deleted";
    default: return nullptr;
  }
}

BenchDevice::Open* BenchDevice::open_slot() {
  for (Open& o : open_) {
    if (o.wait == Wait::none || !o.reply.active()) {
      o = Open();
      return &o;
    }
  }
  return nullptr;
}

void BenchDevice::run(Reply& r, Request&& q) {
  const Op op = q.op;
  if (is_quick(op)) {
    Answer a;
    const uint32_t failures = be_.write_failures();
    quick(r, q, a);
    const bool settles = op == Op::protection_set || op == Op::preset_recall || op == Op::supply_settings;
    if (a.status != 200 || !settles) return respond(op, r, a);
    wait_settled(r, op, failures);
    return;
  }
  Open* o = open_slot();
  if (o == nullptr) {
    r.error("The controller is busy. Try again in a moment.");
    return;
  }
  o->ticket = next_ticket_++;
  o->failures = be_.write_failures();
  if (op == Op::limits_set) {
    refresh(true);
    o->v_set = view_.state.v_set;
    o->i_set = view_.state.i_set;
  }
  q.by = r.by().name();
  if (!be_.start(o->ticket, std::move(q))) {
    r.error("The controller is busy with another request. Try again in a moment.");
    return;
  }
  o->wait = Wait::work;
  o->op = op;
  o->reply = r;
  r.defer();
}

// The answer comes once the supply has the setting (it is read back), so the values in it are the
// supply's and not only what was asked for.
void BenchDevice::wait_settled(Reply& r, Op op, uint32_t failures, std::string text, std::optional<bool> on, bool off_only) {
  Open* o = open_slot();
  if (o == nullptr) {
    r.error("The setting was given, but the controller is too busy to confirm it. Ask with get_status.");
    return;
  }
  o->wait = Wait::settle;
  o->op = op;
  o->until_ms = now() + kSettleMs;
  o->failures = failures;
  o->mark = be_.settled_mark();
  o->text = std::move(text);
  o->on = on;
  o->off_only = off_only;
  o->reply = r;
  r.defer();
}

void BenchDevice::done(uint32_t ticket, Answer&& a) {
  for (Open& o : open_) {
    if (o.wait != Wait::work || o.ticket != ticket) continue;
    if (!o.reply.active()) {  // stopped or cancelled meanwhile: nobody waits for it
      o = Open();
      return;
    }
    if ((o.op == Op::limits_set || o.op == Op::preset_put) && a.status == 200) {
      o.wait = Wait::settle;  // a lowered setpoint or the preset goes to the supply first
      o.until_ms = now() + kSettleMs;
      o.mark = be_.settled_mark();
      return;
    }
    Reply r = o.reply;
    const Op op = o.op;
    o = Open();  // before the answer: sending a long one takes requests in between
    respond(op, r, a);
    return;
  }
}

// The end of a charge or a program on request. It says "the output is off" only once the supply does.
void BenchDevice::stop_running(Reply& r, Op op) {
  refresh(true);
  const bool charge = op == Op::charge_stop;
  const bool was = charge ? view_.charge_active : view_.run_active;
  const char* text = charge && view_.charge_waiting ? "The charge that was waiting to resume is ended. The output is off." : "";
  Request q;
  q.op = op;
  Answer a;
  quick(r, q, a);  // always: it also cancels a start that is still waiting for its readings
  if (a.status != 200) return respond(op, r, a);
  if (was) return wait_settled(r, op, 0, text);
  r.text(charge ? "No charge was running." : "No program and no constant power was running.");
  status_json(r.json());
}

void BenchDevice::finish_settled(Open& open, bool in_time) {
  Open o = open;
  open = Open();
  refresh(true);
  Reply r = o.reply;
  const mqtt::State& s = view_.state;
  // What the state says counts only when it was read after the change, from a supply that answers.
  const bool sure = in_time && s.link == LinkState::ok;
  const bool off = sure && s.on && !*s.on;
  const std::string not_off = sure && s.on ? "the output still reads on. Use emergency_stop."
                                           : "the supply has not confirmed that the output is off.";
  std::string say = o.text;
  switch (o.op) {
    case Op::limits_set: return answer_limits(r, o, sure);
    case Op::charge_stop:
    case Op::run_stop:
      if (off && !o.text.empty()) {
        r.text(o.text);
        JsonObject j = r.json();  // as get_charge_status: there is no charge to describe
        j["active"] = false;
        j["text"] = o.text;
        return r.send();
      }
      if (off) {  // its last state, with the sentence of its end
        Request q;
        q.op = o.op == Op::charge_stop ? Op::charge_get : Op::run_get;
        Answer a;
        be_.quick(q, a);
        return respond(q.op, r, a);
      }
      say = "The stop was given, but " + not_off;
      break;
    case Op::stop_release:
      say = off ? "STOP is released. The output stays off." : "STOP is released, but " + not_off;
      break;
    case Op::protection_reset:
      if (sure && tripped(view_)) return r.error("The protection is still tripped: its cause is still there.");
      if (!off) say = "The reset was given, but " + not_off;
      break;
    default:
      if (o.op == Op::set_output && o.on && !*o.on) {  // off: only the output itself counts
        if (!off) say = "The \"off\" was given, but " + not_off;
        else if (!o.off_only && be_.write_failures() != o.failures) return r.error("The output is off, but the supply did not take the voltage or current. Look at get_status.");
        break;
      }
      if (be_.write_failures() != o.failures) {
        return r.error(s.stop_latched ? "STOP was pressed before the supply had the setting: it was not made."
                                      : "The supply did not take the setting. Look at get_status and the events.");
      }
      if (off && o.on && *o.on) {
        return r.error(tripped(view_) ? std::string("The output was switched on, and the ") + protection_words(trip_of(view_)) + " tripped at once."
                                      : std::string("The output is off again. Look at the events."));
      }
      if (!sure) say = "Given, but the supply has not confirmed it yet: these values may be old.";
      else if (o.op == Op::preset_put) say = "The preset is stored in the supply.";
  }
  if (!say.empty()) r.text(say);
  JsonObject j = r.json();
  status_json(j);
  if (o.op == Op::protection_reset) j["message"] = say;
  r.send();
}

// STOP has been active since the request came in. What is reported here is only whether the supply says
// that the output is off.
void BenchDevice::finish_stop(Open& open, bool in_time) {
  Reply r = open.reply;
  open = Open();
  refresh(true);
  const mqtt::State& s = view_.state;
  if (in_time && s.link == LinkState::ok && s.on && !*s.on) {
    r.text("STOP: the output is off, confirmed by the supply. It stays off until the STOP is released.");
    r.send();
    return;
  }
  r.error(s.link != LinkState::ok ? "STOP is active, but the supply does not answer: it is not known whether the output is off. Switch it off at the supply."
          : s.on && *s.on         ? "STOP is active, but the output still reads on. The controller goes on trying. Switch it off at the supply."
                                  : "STOP is active, but the supply has not confirmed yet that the output is off. Look at get_status.");
}

// The new limits are in force and saved at this point, whatever became of the setpoints.
void BenchDevice::answer_limits(Reply& r, const Open& o, bool sure) {
  Request q;
  q.op = Op::limits_get;
  Answer a;
  be_.quick(q, a);
  JsonDocument d;
  if (a.status != 200 || deserializeJson(d, a.json.data(), a.json.size())) {
    r.error("The limits are changed, but could not be read back. Ask with get_limits.");
    return;
  }
  JsonObject lowered = d["setpoints_lowered"].to<JsonObject>();
  const mqtt::State& s = view_.state;
  if (o.v_set && s.v_set && *s.v_set < *o.v_set) put(lowered, "v_set", s.v_set);
  if (o.i_set && s.i_set && *s.i_set < *o.i_set) put(lowered, "i_set", s.i_set);
  auto above = [](const std::optional<float>& set, JsonVariantConst max) {
    return set && max.is<double>() && static_cast<double>(*set) > max.as<double>() + 0.0005;
  };
  const JsonVariantConst p_max = d["p_max"];
  const bool power = s.v_set && s.i_set && p_max.is<double>() && static_cast<double>(*s.v_set) * static_cast<double>(*s.i_set) > p_max.as<double>() + 0.05;
  if (!sure) {
    r.text("The limits are changed. If a setpoint had to be lowered for them, the supply has not confirmed that: look at get_status.");
  } else if (above(s.v_set, d["v_max"]) || above(s.i_set, d["i_max"]) || power) {
    r.text("The limits are changed, but the supply still has a setpoint above them. Lower it with set_output, or switch the output off.");
  }
  r.jsonValue().set(d);
  r.send();
}

void BenchDevice::respond(Op op, Reply& r, Answer& a) {
  if (a.status == 200 && !a.csv && a.json.size() > 0 && has_shape(op)) {
    JsonDocument d(&mem_);
    if (const DeserializationError e = deserializeJson(d, a.json.data(), a.json.size(), DeserializationOption::NestingLimit(40))) {
      return r.error(e == DeserializationError::NoMemory ? "The controller has no memory for this answer now. Try again in a moment."
                                                         : "The controller could not read its own answer. Please report this with the action's name.");
    }
    refresh(true);  // the progress of a program that has just started or ended
    shaped(op, d);
    std::string say = d["text"] | (d["message"] | "");
    if (d["record_note"].is<const char*>()) say += std::string(say.empty() ? "" : " ") + d["record_note"].as<const char*>();
    if (op == Op::program_create || op == Op::program_update) r.text(std::string("Stored as ") + (d["id"] | "?") + ".");
    else if (!say.empty()) r.text(say);
    r.jsonValue().set(d);
    return r.send();
  }
  // The sentence of the answer: the check's, the charge's, the program's.
  JsonDocument filter, some;
  filter["error"] = true;
  filter["problems"] = true;
  filter["check"]["message"] = true;
  filter["check"]["problems"] = true;
  for (const char* k : {"charge", "run", "recording", "auto_off"}) filter[k]["text"] = true;
  const bool json = !a.csv && a.json.size() > 0;
  if (json && op != Op::recording_data && op != Op::program_get)
    deserializeJson(some, a.json.data(), a.json.size(), DeserializationOption::Filter(filter),
                    DeserializationOption::NestingLimit(40));
  if (a.status != 200) {
    std::string t = !a.text.empty() ? a.text : some["error"] | "The controller refused it.";
    size_t n = 0;
    JsonVariantConst problems = some["check"]["problems"];
    if (problems.isNull()) problems = some["problems"];
    for (JsonVariantConst p : problems.as<JsonArrayConst>()) {
      const char* s = p.as<const char*>();
      if (s == nullptr || t.find(s) != std::string::npos || n++ >= 5) continue;
      t += " ";
      t += s;
    }
    r.error(t);
    return;
  }
  if (a.csv) {
    r.file(a.file.empty() ? "recording.csv" : a.file.c_str(), "text/csv", a.json.data(), a.json.size());
    r.send();
    return;
  }
  const char* say = a.text.c_str();
  if (some["check"]["message"].is<const char*>()) say = some["check"]["message"];
  for (const char* k : {"charge", "run", "recording", "auto_off"})
    if (some[k]["text"].is<const char*>()) say = some[k]["text"];
  if (say[0] != '\0') r.text(say);
  if (json && a.json.size() <= kInlineMax) r.jsonValue().set(serialized(a.json.data(), a.json.size()));
  else if (json) r.largeText(a.json.data(), a.json.size());
  else if (say[0] == '\0') r.text("Done.");
  r.send();
}

void BenchDevice::status_json(JsonObject o) const {
  const mqtt::State& s = view_.state;
  const bool live = s.link == LinkState::ok;
  auto num = [live](JsonObject to, const char* key, const std::optional<float>& v, int d) {
    put(to, key, live ? v : std::nullopt, d);
  };
  JsonObject out = o["outputs"].to<JsonArray>().add<JsonObject>();
  out["id"] = "out1";
  if (live && s.on) out["enabled"] = *s.on;
  else out["enabled"] = nullptr;
  num(out, "v_set", s.v_set, 3);
  num(out, "i_set", s.i_set, 4);
  num(out, "v_meas", s.v, 3);
  num(out, "i_meas", s.i, 4);
  num(out, "p_meas", s.p, 3);
  if (!live || !s.on || (*s.on && !s.mode)) out["mode"] = nullptr;
  else out["mode"] = !*s.on ? "OFF" : *s.mode == OutputMode::cc ? "CC" : "CV";
  if (tripped(view_)) o["protection"] = protection_name(trip_of(view_));  // also one that is not reset yet
  else if (!live || !s.protection) o["protection"] = "unknown";
  else o["protection"] = nullptr;
  num(o, "ovp_v", view_.ovp, 3);
  num(o, "ocp_a", view_.ocp, 4);
  if (s.limits) {
    JsonObject l = o["limits"].to<JsonObject>();
    put(l, "v_max", s.limits->v_max, 3);
    put(l, "i_max", s.limits->i_max, 4);
    put(l, "p_max", s.limits->p_max, 2);
  } else {
    o["limits"] = nullptr;
  }
  o["stop_active"] = s.stop_latched;
  o["controlled_by"] = source_name(s.owner);
  num(o, "input_v", s.v_in, 2);
  num(o, "temp_inside_c", s.temp_int, 1);
  num(o, "temp_probe_c", s.temp_ext, 1);
  num(o, "battery_v", view_.v_bat, 3);
  num(o, "ah", s.ah, 3);
  num(o, "wh", s.wh, 3);
  o["supply_answers"] = live;
  o["simulated"] = view_.simulated;
  if (view_.doing[0] != '\0') o["running"] = view_.doing.data();
  // Why the output cannot simply be changed now, or null.
  if (s.stop_latched) o["locked"] = "STOP is active: release_stop, then switch the output on.";
  else if (s.local) o["locked"] = "Local mode: the supply is used at its front panel.";
  else if (!live) o["locked"] = "The supply does not answer.";
  else if (tripped(view_)) o["locked"] = "A protection has tripped: reset_protection, then switch the output on.";
  else if (s.owner != Source::manual) o["locked"] = "A charge or a program controls the output.";
  else o["locked"] = nullptr;
}

void BenchDevice::tick(int64_t now_ms) {
  now_ms_ = now_ms;
  tick_ms_ = net_.millis();
  refresh(false);
  apply_limits();
  dev_.loop();
  for (Open& o : open_) {
    if (o.wait == Wait::none) continue;
    if (!o.reply.active()) {
      o = Open();
    } else if (o.wait == Wait::settle) {
      const bool ok = be_.settled_since(o.mark, changes_presets(o.op));
      if (ok || now_ms >= o.until_ms) finish_settled(o, ok);
    } else if (o.wait == Wait::stop) {
      refresh(true);
      const bool off = be_.settled(false) && view_.state.link == LinkState::ok && view_.state.on && !*view_.state.on;
      if (off || now_ms >= o.until_ms) finish_stop(o, off);
    } else if (o.wait == Wait::until) {
      step_waiting(o, false);
    } else if (o.wait == Wait::update) {
      if (be_.update_check_done()) {
        Request q;
        q.op = Op::update_result;
        Answer a;
        be_.quick(q, a);
        Reply r = o.reply;
        o = Open();
        respond(q.op, r, a);
      } else if (now_ms >= o.until_ms) {
        Reply r = o.reply;
        o = Open();
        r.error("GitHub has not answered yet. Try again in a moment.");
      }
    }
  }
}

// The sliders and fields of the dashboard, and what an AI agent is told, end at the limits in force. The
// guard in the controller checks every setpoint all the same.
void BenchDevice::apply_limits() {
  const std::optional<Limits>& l = view_.state.limits;
  if (!l || !(l->v_max > 0) || !(l->i_max > 0)) return;
  if (ranges_ && ranges_->v_max == l->v_max && ranges_->i_max == l->i_max && ranges_->p_max == l->p_max) return;
  ranges_ = l;
  auto up = [](float v) { return std::round(static_cast<double>(v) * 1e4) / 1e4; };
  const double v = up(l->v_max), i = up(l->i_max);
  dev_.range("set_output", "voltage_v", 0, v);
  dev_.range("set_output", "current_a", 0, i);
  dev_.range("check_charge", "current_a", 0.001, i);
  dev_.range("start_charge", "current_a", 0.001, i);
  dev_.range("run_constant_power", "v_max", 0, v);
  dev_.range("run_constant_power", "i_max", 0, i);
  dev_.range("run_constant_power", "target_w", 0.001, l->p_max > 0 ? std::min(up(l->p_max), v * i) : v * i);
}

void BenchDevice::local_url(const std::string& url) {
  if (url == local_url_) return;
  local_url_ = url;
  dev_.localUrl(url);
  dev_.manifestChanged();
}

namespace {

// Which earlier events an event resolves: the dashboard then shows them no longer as the device's alert.
// It is only a display: nothing here releases or resets anything.
std::vector<std::string> clears(const char* name) {
  struct Row {
    const char* name;
    std::initializer_list<const char*> ended;
  };
  static const Row kRows[] = {
      {"stop_released", {"stop", "output_on_during_stop"}},
      {"protection_reset", {"protection_tripped"}},
      {"link_restored", {"link_lost"}},
      {"benchlink_lost_off", {"benchlink_lost_off"}},  // the confirmation after the alarm
      {"psu_found", {"link_lost", "model_unknown", "psu_failed"}},
      {"charge_started", {"charge_aborted", "charge_resume_refused", "charge_off_unconfirmed", "charge_warning"}},
      {"charge_done", {"charge_warning"}},
      {"program_started", {"program_aborted", "program_resume_refused", "program_off_unconfirmed", "program_warning"}},
      {"program_done", {"program_warning"}},
      {"power_started", {"power_aborted", "power_resume_refused", "power_off_unconfirmed", "power_warning"}},
      {"power_done", {"power_warning"}},
      {"autooff_rearmed", {"autooff_not_rearmed", "autooff_unconfirmed"}},
      {"recording_started", {"recording_full", "recording_error", "recording_low_space"}},
      {"ota_installed", {"ota_failed"}},
      {"wifi_connected", {"wifi_disconnected", "wifi_failed"}},
      {"mqtt_connected", {"mqtt_disconnected", "mqtt_failed"}},
  };
  for (const Row& row : kRows)
    if (std::strcmp(row.name, name) == 0) return {row.ended.begin(), row.ended.end()};
  return {};
}

}  // namespace

void BenchDevice::event(const Event& e, const char* utc) {
  Level level = e.level == EventLevel::alarm ? Level::Alarm : e.level == EventLevel::warning ? Level::Warning : Level::Info;
  if (std::strcmp(e.name.data(), "limits_changed") == 0) level = Level::Warning;  // limits/1 asks for it
  dev_.event(e.name.data(), level, [&e, utc](JsonObject d) {
    d["message"] = e.text.data();
    if (utc != nullptr) d["utc"] = utc;
  }, clears(e.name.data()));
}

}  // namespace rdc::bench
