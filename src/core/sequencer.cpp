#include "sequencer.h"

#include <cmath>

#include "events.h"  // copy_text
#include "text_buf.h"

namespace rdc {

namespace {

long long units(float x, float step) { return std::llround(static_cast<double>(x) / step); }
float nearest(float x, float step) { return static_cast<float>(static_cast<double>(units(x, step)) * step); }

}  // namespace

void Sequencer::start(int64_t now_ms, const Program& p, const SupplyCaps& caps) {
  prog_ = p;
  v_step_ = caps.v_step > 0 ? caps.v_step : 0.01f;
  i_step_ = caps.i_step > 0 ? caps.i_step : 0.01f;
  origin_ = now_ms;
  pc_ = 0;
  entered_ = false;
  depth_ = 0;
  v_cmd_.reset();
  i_cmd_.reset();
  on_cmd_ = false;
  dirty_ = false;
  last_write_t_ = -1;
  watch_.begin(0, p.abort_if, p.max_duration_ms, "the program");
  for (ConditionWatch& w : stop_watch_) w.reset();
  energy_.reset();
  outcome_ = AutoOutcome::running;
  end_ = AutoEnd::none;
  end_off_ = true;
  table_.clear();
  status_ = AutoStatus();
  status_.kind = AutoKind::program;
  status_.step_count = p.step_count;
  pending_count_ = 0;
  char text[160];
  TextBuf t(text, sizeof text);
  const ProgramFacts f = program_facts(p);
  t.s("Program \"").s(p.name).s("\" started: ").i(p.step_count).s(p.step_count == 1 ? " step" : " steps")
      .s(", at most ").dur_ms(p.max_duration_ms).s(".");
  if (f.rows > 0) t.s(" It measures ").i(static_cast<long long>(f.rows)).s(f.rows == 1 ? " point." : " points.");
  event(AutoEventKind::info, text);
  update_status(0, nullptr);
  build();
}

// ---- ends ---------------------------------------------------------------------------------------

void Sequencer::event(AutoEventKind kind, const char* text) {
  if (pending_count_ >= pending_.size()) {
    // Keep the newest: the last slot is overwritten (an end always gets through).
    pending_count_ = static_cast<uint8_t>(pending_.size() - 1);
  }
  AutoEvent& e = pending_[pending_count_++];
  e.kind = kind;
  copy_text(e.text, sizeof e.text, text);
}

void Sequencer::finish_done(int64_t t, AutoEnd end, const char* text) {
  outcome_ = AutoOutcome::done;
  end_ = end;
  end_off_ = prog_.end == EndState::off;
  if (end_off_) on_cmd_ = false;
  char full[160];
  TextBuf b(full, sizeof full);
  b.s(text);
  b.s(end_off_ ? " The output was switched off." : " The output stays as the program left it.");
  event(AutoEventKind::done, full);
  status_.elapsed_ms = t;
  copy_text(status_.text, sizeof status_.text, full);
}

void Sequencer::finish_abort(int64_t t, AutoEnd end, const char* text) {
  outcome_ = AutoOutcome::aborted;
  end_ = end;
  end_off_ = true;
  on_cmd_ = false;
  event(AutoEventKind::aborted, text);
  status_.elapsed_ms = t;
  copy_text(status_.text, sizeof status_.text, text);
}

AutoCommand Sequencer::stop(int64_t now_ms) {
  if (outcome_ == AutoOutcome::running)
    finish_abort(now_ms - origin_, AutoEnd::stop, "Stopped by STOP or \"output off\"; the output is off.");
  update_status(now_ms - origin_, nullptr);
  build();
  return cmd_;
}

AutoCommand Sequencer::abort(int64_t now_ms, AutoEnd reason, const char* text) {
  // Also from done: a "hold" end whose last setpoints were refused, failed or not read back.
  if (outcome_ == AutoOutcome::running || outcome_ == AutoOutcome::done) finish_abort(now_ms - origin_, reason, text);
  update_status(now_ms - origin_, nullptr);
  build();
  return cmd_;
}

// ---- the command ----------------------------------------------------------------------------------

void Sequencer::build() {
  AutoCommand c;
  c.setpoints.v_set = v_cmd_;
  c.setpoints.i_set = i_cmd_;
  c.setpoints.on = on_cmd_;
  // Also at the end: the last write of a program that ends with "hold" must still go out (the
  // session sends no setpoints for an end with the output off, only the STOP write).
  c.setpoints_changed = dirty_;
  dirty_ = false;
  c.outcome = outcome_;
  c.end = end_;
  c.end_off = end_off_;
  for (uint8_t k = 0; k < pending_count_; ++k) c.events[k] = pending_[k];
  c.event_count = pending_count_;
  pending_count_ = 0;
  cmd_ = c;
}

// ---- the tick -------------------------------------------------------------------------------------

AutoCommand Sequencer::tick(const AutoReading& r, bool write_ready) {
  if (outcome_ != AutoOutcome::running) {
    build();
    return cmd_;
  }
  const int64_t t = r.now_ms - origin_;
  if (r.new_status && r.output_on) energy_.sample(t, *r.output_on, r.v.value_or(NAN), r.i.value_or(NAN));
  const AutoReading rel = shifted_reading(r, origin_);  // the checks run on the program's own clock
  char text[160];
  const AutoEnd end = watch_.check(rel, last_write_t_ >= 0 ? std::optional<bool>(on_cmd_) : std::nullopt,
                                   energy_.ah(), energy_.wh(), text, sizeof text);
  if (end != AutoEnd::none) {
    finish_abort(t, end, text);
    update_status(t, &rel);
    build();
    return cmd_;
  }
  // stop_if (a sweep's compliance) is judged only with the output commanded on and on a settled
  // reading taken after the last write: not at switch-on or right after a step, when a capacitive
  // load can show CC for a moment, and not on the output being off. Otherwise its time starts again.
  // A tick without a new status read (250 ms after the last one, when a write and a slow group's read
  // came in between) changes nothing: the write on its way then is judged with the next reading.
  const bool judge = on_cmd_ && rel.settled && last_write_t_ >= 0 && t > last_write_t_;
  for (size_t k = 0; k < prog_.stop_if.count; ++k) {
    const Condition& c = prog_.stop_if.list[k];
    if (!rel.new_status && on_cmd_) continue;
    if (!judge) {
      stop_watch_[k].reset();
      continue;
    }
    if (!stop_watch_[k].update(c, rel, energy_.ah(), energy_.wh())) continue;
    if (rel.v && rel.i) {
      ResultRow row;
      row.t_ms = t;
      row.step = pc_;
      row.v_set = v_cmd_.value_or(0);
      row.i_set = i_cmd_.value_or(0);
      row.v = *rel.v;
      row.i = *rel.i;
      row.p = *rel.v * *rel.i;
      row.samples = 1;
      row.cc = rel.mode && *rel.mode == OutputMode::cc;
      row.at_stop = true;
      table_.add(row);
    }
    TextBuf b(text, sizeof text);
    b.s("Ended because of ");
    describe_condition(c, b);
    if (c.what != Quantity::mode && stop_watch_[k].last()) {
      b.s(" (it was ");
      describe_value(c.what, *stop_watch_[k].last(), b);
      b.s(")");
    }
    if (rel.v && rel.i) b.s(", at ").f(*rel.v, 2).s(" V and ").f(*rel.i, 3).s(" A measured.");
    else b.s(".");
    finish_done(t, AutoEnd::stop_condition, text);
    update_status(t, &rel);
    build();
    return cmd_;
  }
  const bool was_dirty = dirty_;
  run_steps(rel, write_ready);
  if (dirty_ && !was_dirty) last_write_t_ = t;  // this tick's command carries a write
  update_status(t, &rel);
  build();
  return cmd_;
}

void Sequencer::enter(const Step& s, int64_t t) {
  entered_ = true;
  step_start_ = t;
  switch (s.kind) {
    case StepKind::ramp: {
      const float step = step_of(s.ramp_i);
      const std::optional<float>& x = s.ramp_i ? i_cmd_ : v_cmd_;
      ramp_from_ = x.value_or(0.0f);  // always set: step 1 sets V and I (validate_program)
      ramp_target_ = nearest(s.to, step);
      ramp_pos_ = ramp_from_;
      ramp_t_ = t;
      ramp_rate_ = s.rate > 0 ? s.rate
                              : static_cast<float>(std::fabs(ramp_target_ - ramp_from_) * 1000.0 /
                                                   static_cast<double>(s.time_ms > 0 ? s.time_ms : 1));
      break;
    }
    case StepKind::wait_until: wait_watch_.reset(); break;
    case StepKind::measure:
      n_ = 0;
      sum_v_ = sum_i_ = sum_p_ = 0;
      cc_seen_ = false;
      break;
    default: break;
  }
}

void Sequencer::advance() {
  ++pc_;
  entered_ = false;
  while (depth_ > 0) {
    Loop& l = loops_[depth_ - 1];
    const size_t end = static_cast<size_t>(l.at) + 1 + prog_.steps[l.at].body;
    if (pc_ < end) break;
    if (l.pass < l.times) {
      ++l.pass;
      pc_ = static_cast<uint16_t>(l.at + 1);
      char text[160];
      TextBuf(text, sizeof text).s("Step ").i(l.at + 1).s(" (repeat): pass ").i(l.pass).s(" of ").i(l.times).s(".");
      event(AutoEventKind::step, text);
      break;
    }
    --depth_;  // pc_ is at the end of the block: the block around it may end here too
  }
}

bool Sequencer::ramp_tick(const Step& s, const AutoReading& r, int64_t t, bool write_ready, bool& writing) {
  std::optional<float>& x = s.ramp_i ? i_cmd_ : v_cmd_;
  const float step = step_of(s.ramp_i);
  const float cur = x.value_or(0.0f);
  if (units(cur, step) == units(ramp_target_, step)) return true;
  const float dir = ramp_target_ > cur ? 1.0f : -1.0f;
  const int64_t dt = t - ramp_t_;
  ramp_t_ = t;
  // The ramp moves only while the supply is seen.
  if (r.link_ok && r.v && r.i && dt > 0)
    ramp_pos_ += static_cast<double>(dir) * ramp_rate_ * static_cast<double>(dt) / 1000.0;
  // Never more than 1 s of the rate (or one register step) ahead of the value last written.
  const double lead = std::fmax(static_cast<double>(ramp_rate_), static_cast<double>(step));
  if (dir > 0) {
    ramp_pos_ = std::fmin(ramp_pos_, std::fmin(cur + lead, static_cast<double>(ramp_target_)));
  } else {
    ramp_pos_ = std::fmax(ramp_pos_, std::fmax(cur - lead, static_cast<double>(ramp_target_)));
  }
  if (!writing && !write_ready) return false;
  // In register steps, never past the position (and so never past the target).
  const double q = dir > 0 ? std::floor(ramp_pos_ / step + 1e-3) : std::ceil(ramp_pos_ / step - 1e-3);
  const long long qu = static_cast<long long>(q);
  if (qu == units(cur, step)) return false;
  x = static_cast<float>(static_cast<double>(qu) * step);
  dirty_ = true;
  writing = true;
  return units(*x, step) == units(ramp_target_, step);
}

void Sequencer::run_steps(const AutoReading& r, bool write_ready) {
  const int64_t t = r.now_ms;
  bool writing = false;  // this tick's command carries a write (zero-time steps merge into it)
  // No writes while the supply is not seen: they would wait in the queue or fail, and the program
  // stops after kAutoMissingMs anyway.
  write_ready = write_ready && r.link_ok && r.v && r.i && r.output_on;
  // Bounded: a block always holds a step that takes time (validate_program), so this ends long
  // before; the bound is a backstop that resumes at the next tick.
  for (size_t guard = 0; guard < 4 * kMaxSteps; ++guard) {
    if (pc_ >= prog_.step_count) {
      finish_done(t, AutoEnd::finished, "The program ran to its end.");
      return;
    }
    const Step& s = prog_.steps[pc_];
    if (!entered_) enter(s, t);
    switch (s.kind) {
      case StepKind::set: {
        std::optional<float> nv = v_cmd_, ni = i_cmd_;
        if (s.v) nv = nearest(*s.v, v_step_);
        if (s.i) ni = nearest(*s.i, i_step_);
        const bool non = s.on ? *s.on : on_cmd_;
        const bool change = (nv && (!v_cmd_ || units(*nv, v_step_) != units(*v_cmd_, v_step_))) ||
                            (ni && (!i_cmd_ || units(*ni, i_step_) != units(*i_cmd_, i_step_))) || non != on_cmd_;
        if (change) {
          if (!writing && !write_ready) return;  // waits for the write budget
          v_cmd_ = nv;
          i_cmd_ = ni;
          on_cmd_ = non;
          dirty_ = true;
          writing = true;
        }
        advance();
        continue;
      }
      case StepKind::repeat:
        if (depth_ < kMaxRepeatDepth) {
          Loop& l = loops_[depth_++];
          l.at = pc_;
          l.pass = 1;
          l.times = s.times;
        }
        ++pc_;
        entered_ = false;
        continue;
      case StepKind::hold:
        if (t - step_start_ < s.time_ms) return;
        advance();
        continue;
      case StepKind::ramp:
        if (!ramp_tick(s, r, t, write_ready, writing)) return;
        advance();
        continue;
      case StepKind::wait_until: {
        // Only readings that show what the steps before set: not in the tick the step starts (its
        // reading was taken before that tick's write), and only once no write is outstanding.
        if (t > step_start_ && t > last_write_t_ && r.new_status && r.settled &&
            wait_watch_.update(s.cond, r, energy_.ah(), energy_.wh())) {
          advance();
          continue;
        }
        if (t - step_start_ < s.time_ms) return;
        char text[160];
        TextBuf b(text, sizeof text);
        b.s("Step ").i(pc_ + 1).s(": ");
        describe_condition(s.cond, b);
        b.s(" did not happen within ").dur_ms(s.time_ms);
        if (s.on_timeout == OnTimeout::next) {
          b.s("; the program goes on.");
          event(AutoEventKind::warning, text);
          advance();
          continue;
        }
        b.s("; the program stopped.");
        finish_abort(t, AutoEnd::wait_timeout, text);
        return;
      }
      case StepKind::measure: {
        if (t - step_start_ < s.time_ms) return;
        // A reading newer than the step's write: a later tick, nothing outstanding, a new status.
        if (t > step_start_ && t > last_write_t_ && r.new_status && r.settled && r.v && r.i && r.output_on &&
            *r.output_on) {
          sum_v_ += *r.v;
          sum_i_ += *r.i;
          sum_p_ += static_cast<double>(*r.v) * *r.i;
          if (r.mode && *r.mode == OutputMode::cc) cc_seen_ = true;
          ++n_;
        }
        if (n_ < s.samples) return;
        ResultRow row;
        row.t_ms = t;
        row.step = pc_;
        row.v_set = v_cmd_.value_or(0);
        row.i_set = i_cmd_.value_or(0);
        row.v = static_cast<float>(sum_v_ / n_);
        row.i = static_cast<float>(sum_i_ / n_);
        row.p = static_cast<float>(sum_p_ / n_);
        row.samples = n_;
        row.cc = cc_seen_;
        if (table_.add(row)) {
          char text[160];
          TextBuf(text, sizeof text).s("Step ").i(pc_ + 1).s(": row ").i(table_.count).s(", ").f(row.v, 3)
              .s(" V and ").f(row.i, 3).s(" A (").f(row.p, 3).s(" W) at ").n(row.v_set).s(" V and ").n(row.i_set)
              .s(" A set.");
          event(AutoEventKind::step, text);
        }
        advance();
        continue;
      }
    }
  }
}

// ---- status ---------------------------------------------------------------------------------------

void Sequencer::update_status(int64_t t, const AutoReading* r) {
  AutoStatus& st = status_;
  st.kind = AutoKind::program;
  st.outcome = outcome_;
  st.end = end_;
  st.elapsed_ms = t;
  st.step = pc_ < prog_.step_count ? pc_ : static_cast<uint16_t>(prog_.step_count > 0 ? prog_.step_count - 1 : 0);
  st.step_count = prog_.step_count;
  st.depth = depth_;
  for (size_t k = 0; k < kMaxRepeatDepth; ++k) {
    st.pass[k] = k < depth_ ? loops_[k].pass : 0;
    st.times[k] = k < depth_ ? loops_[k].times : 0;
  }
  st.rows = table_.count;
  st.v_cmd = v_cmd_;
  st.i_cmd = i_cmd_;
  st.on_cmd = on_cmd_;
  st.ah = energy_.ah();
  st.wh = energy_.wh();
  st.missed_ms = energy_.missed_ms();
  if (r != nullptr && r->v && r->i) st.p_w = *r->v * *r->i;
  if (outcome_ != AutoOutcome::running || pc_ >= prog_.step_count) return;  // the end's sentence stays
  const Step& s = prog_.steps[pc_];
  TextBuf b(st.text, sizeof st.text);
  b.s("Step ").i(pc_ + 1).s(" of ").i(prog_.step_count).s(": ");
  switch (s.kind) {
    case StepKind::set: b.s("waiting to write the setpoints."); break;
    case StepKind::repeat: b.s("starting a repeat."); break;
    case StepKind::hold: b.s("holding, ").dur_ms(s.time_ms - (t - step_start_)).s(" left."); break;
    case StepKind::ramp: {
      const bool ci = s.ramp_i;
      b.s(ci ? "ramping I to " : "ramping V to ").n(ramp_target_).s(ci ? " A at " : " V at ").n(ramp_rate_)
          .s(ci ? " A/s" : " V/s");
      const std::optional<float>& x = ci ? i_cmd_ : v_cmd_;
      if (x) b.s(", now ").n(*x).s(ci ? " A." : " V.");
      else b.s(".");
      break;
    }
    case StepKind::wait_until:
      b.s("waiting until ");
      describe_condition(s.cond, b);
      b.s(" (timeout in ").dur_ms(s.time_ms - (t - step_start_)).s(").");
      break;
    case StepKind::measure:
      if (t - step_start_ < s.time_ms) {
        b.s("settling before a measurement.");
      } else {
        b.s("measuring, ").i(n_).s(" of ").i(s.samples).s(" readings.");
      }
      break;
  }
  for (size_t k = 0; k < depth_; ++k) b.s(" Pass ").i(loops_[k].pass).s(" of ").i(loops_[k].times).s(".");
}

}  // namespace rdc
