// Setpoints that were accepted and queued but not yet seen in a status read.
//
// Every request must be checked against the setpoints that WILL apply, not only against the last
// values read: between two status reads, a request for 30 V and then one for 10 A each pass a
// 100 W limit alone (against the read 1 V / 1 A) but together give 300 W. The service overlays
// these pending values on the read ones for every check (effective()), confirms them when a
// status read shows them (on_status()), and forgets them when the writes will not happen (clear():
// STOP, Local mode, a failed write, a mode switch) or do not show up within a few reads.
#pragma once

#include "guard.h"

namespace rdc {

class PendingSetpoints {
 public:
  // Merge newly accepted setpoints (a later value replaces an earlier one).
  void accept(const Setpoints& sp);

  // The setpoints in effect: `read` overlaid with what is still pending.
  Setpoints effective(const Setpoints& read) const;

  // After a status read. Fields the supply now reports (within the tolerances, i.e. half a raw
  // step or a little more) are confirmed and dropped. Returns true when something was still
  // missing after `max_reads` reads; then everything pending is forgotten (the write was lost or
  // refused) and the caller should check the limits on the read values.
  //
  // writes_outstanding: writes are still queued or on the wire. Then the read changes nothing:
  // nothing is confirmed (later writes may still change a value and come back to it) and nothing
  // expires (the values may not have been sent yet). The overlay holds the last queued value of
  // each field, which is what will apply; it is settled by the first read after all went out.
  bool on_status(const Setpoints& read, float v_tol, float i_tol, int max_reads,
                 bool writes_outstanding = false);

  void clear();
  bool empty() const;

 private:
  Setpoints p_;
  int reads_ = 0;
};

}  // namespace rdc
