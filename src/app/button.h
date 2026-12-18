#pragma once

// STOP buttons (D8): BOOT (GPIO0) and the external button on the case (pins.h).
// - Press: STOP at once (on the press, not the release: a STOP must not wait). Every press stops,
//   also in Local mode ("STOP always works, from every source, with no preconditions").
// - Held for 2 s: toggles Local mode as well (so entering or leaving Local mode by button always
//   leaves the output off and STOP latched; the web UI releases the latch).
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
