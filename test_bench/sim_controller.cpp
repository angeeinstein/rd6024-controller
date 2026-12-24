// A simulated controller for the test of src/bench: the output and its state are simulated; every
// other request is answered with what was asked ({"op","id","n","body","query"}), so the test can
// compare it with docs/spec/api.md.
//
// After "real on" it answers some of them as the controller does (docs/spec/api.md), for the shape of the
// answers and for Benchlink's test tool.
//
//   sim_controller <hub url> <device id> <key> [off_after_s]
//
// Lines on the standard input change the simulation: "trip OVP", "clear", "link off", "link on",
// "owner sequence", "owner manual", "refuse <sentence>" (the next request), "fail" (the next setting
// is not taken by the supply), "slow <ms>" (later work), "big <bytes>" (the next later answer),
// "check <sentence>" (a refusal with problems), "event <level> <name> <text>".
#include <fcntl.h>
#include <unistd.h>

#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>

#include "PosixPlatform.h"
#include "bench_device.h"
#include "bench_pair.h"
#include "bench_rules.h"

using namespace rdc;
using namespace rdc::bench;

namespace {

volatile sig_atomic_t g_stop = 0;

class Sim : public Backend {
 public:
  explicit Sim(benchlink::PosixPlatform& p) : p_(p) {
    s_.on = false;
    s_.v_set = 12.0f;
    s_.i_set = 1.0f;
    s_.protection = Protection::none;
    s_.link = LinkState::ok;
    s_.v_in = 36.1f;
    s_.temp_int = 31.0f;
    Limits l;
    l.v_max = 30;
    l.i_max = 5;
    l.p_max = 150;
    s_.limits = l;
  }
  BenchDevice* dev = nullptr;

  void view(View& out) override {
    out = View();
    s_.mode = OutputMode::cv;
    s_.v = volts_ ? *volts_ : *s_.on ? *s_.v_set : 0.0f;
    s_.i = *s_.on ? *s_.v_set / 100.0f : 0.0f;
    s_.p = *s_.v * *s_.i;
    latch_.on_status(s_.protection, s_.on, settled(false));
    out.state = s_;
    out.trip = latch_.latched();
    out.charge_active = charge_ || waiting_;
    out.charge_waiting = waiting_;
    out.simulated = simulated_;
    out.run_active = run_;
    if (run_) out.run_progress = 0.25f;
  }
  void stop(const std::string& by) override {
    fprintf(stderr, "sim: STOP by %s\n", by.c_str());
    if (!settled(false)) failures_++;  // a STOP drops the settings on their way
    s_.stop_latched = true;
    switch_off();
    settle_ = p_.millis() + settle_ms_;
    fprintf(stderr, "sim: STOP\n");
  }
  void quick(const Request& r, Answer& a) override {
    if (!is_quick(r.op)) return refuse(a, 500, "not a quick request");
    if (!refuse_.empty()) {
      refuse(a, 422, refuse_);
      refuse_.clear();
      return;
    }
    JsonDocument d;
    deserializeJson(d, r.body);
    switch (r.op) {
      case Op::set_output:
        if (d["v_set"].as<float>() > s_.limits->v_max) return refuse(a, 422, "Refused: the limit is 30.0 V.");
        change();
        if (failed_) return;
        if (!d["v_set"].isNull()) s_.v_set = d["v_set"].as<float>();
        if (!d["i_set"].isNull()) s_.i_set = d["i_set"].as<float>();
        if (!d["on"].isNull() && !d["on"].as<bool>()) switch_off();
        else if (!d["on"].isNull()) s_.on = !trip_next_, s_.protection = trip_next_ ? Protection::ocp : Protection::none, trip_next_ = false;
        return;
      case Op::stop_release: s_.stop_latched = false; return;
      case Op::protection_reset:
        change();
        switch_off();
        latch_.reset();
        return;
      case Op::charge_stop:
      case Op::run_stop:
        echo(r, a);
        change();
        charge_ = run_ = waiting_ = false;
        switch_off();
        return;
      case Op::charge_get:
      case Op::run_get: real_ ? real(r, a) : echo(r, a); return;
      case Op::limits_get: a.json.append(limits().data(), limits().size()); return;
      case Op::protection_set:
      case Op::preset_recall: change(); return;
      case Op::update_check: update_ms_ = p_.millis() + 300; return;
      default: echo(r, a);
    }
  }
  bool start(uint32_t ticket, Request&& r) override {
    if (busy_ || is_quick(r.op)) return false;
    busy_ = true;
    ticket_ = ticket;
    due_ = p_.millis() + slow_;
    req_ = std::move(r);
    return true;
  }
  bool settled(bool) override { return !mute_ && static_cast<int32_t>(p_.millis() - settle_) >= 0; }
  uint32_t settled_mark() override { return 0; }
  bool settled_since(uint32_t, bool presets) override { return settled(presets); }
  uint32_t write_failures() override { return failures_; }
  bool update_check_done() override { return static_cast<int32_t>(p_.millis() - update_ms_) >= 0; }

  void tick() {
    if (failed_ && settled(false)) {
      failed_ = false;
      failures_++;
    }
    if (!busy_ || static_cast<int32_t>(p_.millis() - due_) < 0) return;
    busy_ = false;
    Answer a;
    if (!check_.empty()) {
      a.status = 422;
      const std::string j = "{\"error\":\"" + check_ + "\",\"check\":{\"ok\":false,\"message\":\"x\",\"problems\":[\"First.\",\"Second.\"]}}";
      a.json.append(j.data(), j.size());
      check_.clear();
    } else if (big_ > 0) {
      std::string j = req_.op == Op::recording_csv ? "time,V\n" : "{\"rows\":\"";
      a.csv = req_.op == Op::recording_csv;
      while (j.size() < big_) j += "0123456789";
      if (!a.csv) j += "\"}";
      a.json.append(j.data(), j.size());
      big_ = 0;
    } else if (req_.op == Op::limits_set) {
      JsonDocument d;
      deserializeJson(d, req_.body);
      if (!d["v_max"].isNull()) s_.limits->v_max = d["v_max"].as<float>();
      if (!d["p_max"].isNull()) p_max_ = d["p_max"].as<double>();
      if (*s_.v_set > s_.limits->v_max) s_.v_set = s_.limits->v_max;
      change();
      a.json.append(limits().data(), limits().size());
    } else if (real_) {
      real(req_, a);
    } else {
      echo(req_, a);
    }
    dev->done(ticket_, std::move(a));
  }

  void command(const std::string& line) {
    const size_t sp = line.find(' ');
    const std::string c = line.substr(0, sp), arg = sp == std::string::npos ? "" : line.substr(sp + 1);
    if (c == "trip") s_.protection = arg == "OCP" ? Protection::ocp : Protection::ovp, s_.on = false;
    else if (c == "clear") s_.protection = Protection::none;
    else if (c == "tripnext") trip_next_ = true;  // the next "on" trips at once
    else if (c == "stuck") stuck_ = arg == "on";  // the cause of the trip stays
    else if (c == "mute") mute_ = arg == "on";    // the supply never confirms
    else if (c == "charge") charge_ = arg == "on";
    else if (c == "run") run_ = arg == "on";
    else if (c == "simulated") simulated_ = arg == "on";
    else if (c == "waiting") waiting_ = arg == "on";  // a stored charge after a restart
    else if (c == "local") s_.local = arg == "on", s_.link = s_.local ? LinkState::local : LinkState::ok;
    else if (c == "real") real_ = arg == "on";
    else if (c == "volts") volts_ = arg.empty() ? std::nullopt : std::optional<float>(static_cast<float>(std::atof(arg.c_str())));
    else if (c == "url") dev->local_url(arg);
    else if (c == "stop") stop("somebody");                 // somebody else presses STOP
    else if (c == "link") s_.link = arg == "off" ? LinkState::lost : LinkState::ok;
    else if (c == "owner") s_.owner = arg == "sequence" ? Source::sequence : Source::manual;
    else if (c == "refuse") refuse_ = arg;
    else if (c == "check") check_ = arg;
    else if (c == "fail") fail_next_ = true;
    else if (c == "settle") settle_ms_ = static_cast<uint32_t>(std::atoi(arg.c_str()));
    else if (c == "slow") slow_ = static_cast<uint32_t>(std::atoi(arg.c_str()));
    else if (c == "big") big_ = static_cast<size_t>(std::atoi(arg.c_str()));
    else if (c == "event") {
      const size_t a = arg.find(' '), b = arg.find(' ', a + 1);
      Event e;
      const std::string level = arg.substr(0, a);
      e.level = level == "alarm" ? EventLevel::alarm : level == "warning" ? EventLevel::warning : EventLevel::info;
      copy_text(e.name.data(), e.name.size(), arg.substr(a + 1, b - a - 1).c_str());
      copy_text(e.text.data(), e.text.size(), arg.substr(b + 1).c_str());
      dev->event(e, "2026-12-23T10:00:00Z");
    }
    fprintf(stderr, "sim: ok %s\n", line.c_str());
    fflush(stderr);
  }

  AwayOff::Supply supply() {
    AwayOff::Supply a;
    a.answers = s_.link == LinkState::ok;
    a.off = !*s_.on;
    a.settled = settled(false);
    return a;
  }
  void off() {
    switch_off();
    fprintf(stderr, "sim: output off (Benchlink away)\n");
  }

 private:
  static void refuse(Answer& a, int status, const std::string& text) {
    a.status = status;
    a.text = text;
  }
  // As the real supply: an output that is switched off forgets a tripped protection.
  void switch_off() {
    latch_.on_status(s_.protection, s_.on, false);
    s_.on = false;
    if (!stuck_) s_.protection = Protection::none;
  }
  void change() {
    settle_ = p_.millis() + settle_ms_;
    failed_ = fail_next_;
    fail_next_ = false;
  }
  std::string limits() const {
    char b[160];
    snprintf(b, sizeof(b), "{\"v_max\":%g,\"i_max\":5,\"p_max\":%g,\"hardware\":{\"v_max\":60,\"i_max\":24}}",
             static_cast<double>(s_.limits->v_max), p_max_);
    return b;
  }
  void real(const Request& r, Answer& a) {
    std::string j;
    switch (r.op) {
      case Op::batteries: j = R"({"batteries":[{"id":"b1","name":"Drone pack 1","cells":4}]})"; break;
      case Op::battery_history: j = R"({"sessions":[{"started_utc":"2026-12-18T10:00:00Z","outcome":"done","text":"Charged.","ah":3.2,"wh":52}]})"; break;
      case Op::charge_check: j = R"({"check":{"ok":false,"message":"This looks like 3 cells, not 4.","notes":[]}})"; break;
      case Op::charge_get:
      case Op::charge_start:
        if (r.op == Op::charge_start) charge_ = true;
        j = charge_ ? R"({"charge":{"active":true,"battery":{"id":"b1","name":"Drone pack 1"},"phase":"cc","phase_name":"constant current","outcome":"running","text":"Charging at 2.50 A.","elapsed_ms":1234,"phase_ms":600,"remaining_ms":null,"v":15.9,"i":2.5,"ah":0.86,"wh":13.4,"soc":0.48},"recording":"r7"})"
                    : R"({"charge":null})";
        break;
      case Op::programs: j = R"({"programs":[{"id":"builtin:soft-start-12v","name":"Soft start","steps":3,"notes":"Long."}]})"; break;
      case Op::program_create: j = R"({"info":{"id":"p3","name":"Sweep","steps":2}})"; break;
      case Op::run_check: j = R"({"check":{"ok":true,"message":"Ready: 2 steps.","problems":[],"program":{"steps":[{"repeat":{"times":2,"steps":[{"repeat":{"times":2,"steps":[{"repeat":{"times":2,"steps":[{"repeat":{"times":2,"steps":[{"hold":{"time_s":1}}]}}]}}]}}]}}]},"revision":null}})"; break;
      case Op::run_get:
      case Op::run_start:
        if (r.op == Op::run_start) run_ = true;
        j = run_ ? R"({"run":{"id":7,"kind":"program","name":"Sweep","outcome":"finishing","text":"Step 1 of 2.","elapsed_ms":15000,"max_duration_s":60,"step":{"index":0,"count":2,"kind":"set","repeat":[]},"v":1,"i":0.1},"recording":null,"record_note":"There is room for only 3 min of recording; the run starts without one."})"
                 : R"({"run":{"id":7,"kind":"program","name":"Sweep","outcome":"done","text":"Done.","elapsed_ms":60000,"max_duration_s":60,"step":null,"v":null,"i":null}})";
        break;
      case Op::run_results: j = R"({"columns":["t_s","step","v_set","i_set","v","i","p","samples","cc","at_stop"],"rows":[[1.5,2,5,1,4.99,0.1,0.5,3,false,false]],"run":{"id":7,"name":"Sweep"}})"; break;
      case Op::recordings: j = R"({"recordings":[{"id":"r2","name":"Now","state":"recording","bytes":10,"cover":[1,2]},{"id":"r1","name":"Old","state":"done","bytes":20,"cover":[]}],"running":"r2"})"; break;
      case Op::recording_start: j = R"({"recording":{"id":"r2","name":"Now","state":"recording","text":"Recording."}})"; break;
      case Op::recording_stop: j = R"({"recording":null})"; break;
      case Op::recording_csv: a.csv = true, a.file = "Old_2026-12-18_100000.csv", j = "time,V\n0,1\n"; break;
      default: return echo(r, a);
    }
    a.json.append(j.data(), j.size());
  }
  static void echo(const Request& r, Answer& a) {
    JsonDocument d, body;
    d["op"] = op_name(r.op);
    d["id"] = r.id;
    d["n"] = r.n;
    d["query"] = r.query;
    if (!r.body.empty()) deserializeJson(body, r.body, DeserializationOption::NestingLimit(40));
    d["body"] = body;
    std::string s;
    serializeJson(d, s);
    fprintf(stderr, "sim: got %s by=%s did=%s\n", s.c_str(), who(r.by).c_str(), deed(r) != nullptr ? deed(r) : "-");
    a.json.append(s.data(), s.size());
  }

  benchlink::PosixPlatform& p_;
  mqtt::State s_;
  Request req_;
  std::string refuse_, check_;
  uint32_t ticket_ = 0, due_ = 0, slow_ = 20, settle_ = 0, settle_ms_ = 150, update_ms_ = 0, failures_ = 0;
  size_t big_ = 0;
  TripLatch latch_;
  double p_max_ = 150;  // its setpoints are not lowered for it: a write that got lost
  std::optional<float> volts_;
  bool mute_ = false, stuck_ = false, trip_next_ = false, charge_ = false, run_ = false, real_ = false, waiting_ = false, simulated_ = false;
  bool busy_ = false, fail_next_ = false, failed_ = false;
};

}  // namespace

// "sim_controller pair <link or code> <address, or -> [nosave]": the firmware's pairing, once. What would
// be stored goes to the file BENCH_SAVED, the rest is what the controller would show or log.
int pair_once(int argc, char** argv) {
  if (argc < 4) return fprintf(stderr, "usage: %s pair <link or code> <address, or -> [nosave]\n", argv[0]), 2;
  benchlink::PosixPlatform net;
  net.verbose = true;
  PairRequest q;
  q.link_or_code = argv[2];
  q.address = strcmp(argv[3], "-") == 0 ? "" : argv[3];
  q.name = "RD6024";
  q.label = "rd6024-a1b2c3";
  const bool fails = argc > 4;
  const PairOutcome r = pair_and_store(net, q, [&](const std::string& hub, const std::string& device, const std::string& key) {
    if (fails) return false;
    FILE* f = fopen(getenv("BENCH_SAVED"), "w");
    if (f == nullptr) return false;
    fprintf(f, "%s\n%s\n%s\n", hub.c_str(), device.c_str(), key.c_str());
    return fclose(f) == 0;
  });
  printf("%s %s %s\n", r.ok ? "ok" : "failed", r.again ? "again" : "-", r.text.c_str());
  return 0;
}

int main(int argc, char** argv) {
  if (argc > 1 && strcmp(argv[1], "pair") == 0) return pair_once(argc, argv);
  if (argc < 4) return fprintf(stderr, "usage: %s <hub url> <device id> <key> [off_after_s]\n", argv[0]), 2;
  benchlink::PosixPlatform platform;
  platform.verbose = false;
  Sim sim(platform);
  Identity id;
  char hub[kHubMax + 1], err[200];
  if (!normalize_hub(argv[1], hub, sizeof(hub), err, sizeof(err))) return fprintf(stderr, "%s\n", err), 2;
  id.hub = hub;
  id.device_id = argv[2];
  id.key = argv[3];
  id.firmware = "0.0.0-test";
  id.local_url = "http://192.0.2.10";
  id.off_after_s = argc > 4 ? static_cast<uint32_t>(std::atoi(argv[4])) : 0;
  Ratings ratings;
  copy_text(ratings.model.data(), ratings.model.size(), "RD6024");
  BenchDevice dev(platform, sim, id, ratings);
  sim.dev = &dev;
  if (!dev.begin()) return fprintf(stderr, "begin() refused\n"), 2;
  AwayOff away;
  int64_t now = 0;
  uint32_t last = platform.millis();
  away.configure(now, true, id.off_after_s);
  signal(SIGTERM, [](int) { g_stop = 1; });
  fcntl(0, F_SETFL, fcntl(0, F_GETFL) | O_NONBLOCK);
  std::string in;
  while (!g_stop) {
    char b[512];
    const ssize_t n = read(0, b, sizeof(b));
    if (n > 0) in.append(b, static_cast<size_t>(n));
    for (size_t nl; (nl = in.find('\n')) != std::string::npos; in.erase(0, nl + 1)) sim.command(in.substr(0, nl));
    sim.tick();  // may send a long answer, for seconds
    now += platform.millis() - last;
    last = platform.millis();
    dev.tick(now);
    if (away.step(now, dev.online(), sim.supply()) == AwayOff::Act::switch_off) sim.off();
    platform.sleepMs(2);
  }
  dev.end();
  return 0;
}
