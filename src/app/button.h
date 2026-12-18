#pragma once

// STOP buttons (D8): BOOT (GPIO0) and the external button on the case (pins.h).
// - Press: STOP at once (on the press, not the release: a STOP must not wait). Every press stops,
//   also in Local mode ("STOP always works, from every source, with no preconditions").
// - Released after a 2..10 s hold: toggles Local mode. Since the press already stopped (which
//   ends Local mode), "toggle" means: Local was on at the press -> it stays off; it was off ->
//   it goes on (output off, STOP latched). Refused while the STOP has not reached the supply.
// - Held longer than 10 s: a stuck button (or a broken normally-closed wire). An alarm event
//   "button_stuck"; Local mode is not changed.
// Polled every 10 ms; a press counts after 30 ms stable (debounce).

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Configures the pins and starts the button task. False (warn and continue) on failure.
bool button_start(void);

#ifdef __cplusplus
}
#endif
