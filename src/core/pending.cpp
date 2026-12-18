#include "pending.h"

#include <cmath>

namespace rdc {

void PendingSetpoints::accept(const Setpoints& sp) {
  if (sp.v_set) p_.v_set = sp.v_set;
  if (sp.i_set) p_.i_set = sp.i_set;
  if (sp.on) p_.on = sp.on;
  reads_ = 0;
}

Setpoints PendingSetpoints::effective(const Setpoints& read) const {
  Setpoints s = read;
  if (p_.v_set) s.v_set = p_.v_set;
  if (p_.i_set) s.i_set = p_.i_set;
  if (p_.on) s.on = p_.on;
  return s;
}

bool PendingSetpoints::on_status(const Setpoints& read, float v_tol, float i_tol, int max_reads,
                                 bool writes_outstanding) {
  if (empty()) return false;
  if (writes_outstanding) {
    // Not even a match counts yet: queued writes may still change the value and come back to it
    // (1 A, 60 V, ..., 30 V, 3 A), so the read may show a state that is not the final one. The
    // overlay holds the last queued value of each field, which is what will apply.
    reads_ = 0;
    return false;
  }
  if (p_.v_set && read.v_set && std::fabs(*p_.v_set - *read.v_set) <= v_tol) p_.v_set.reset();
  if (p_.i_set && read.i_set && std::fabs(*p_.i_set - *read.i_set) <= i_tol) p_.i_set.reset();
  if (p_.on && read.on && *p_.on == *read.on) p_.on.reset();
  if (empty()) {
    reads_ = 0;
    return false;
  }
  if (++reads_ >= max_reads) {
    clear();
    return true;
  }
  return false;
}

void PendingSetpoints::clear() {
  p_ = Setpoints{};
  reads_ = 0;
}

bool PendingSetpoints::empty() const { return !p_.v_set && !p_.i_set && !p_.on; }

}  // namespace rdc
