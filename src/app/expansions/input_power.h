#pragma once

// Expansion (D11): a USB-C power delivery sink chip on the I2C expansion bus (pins.h). Off unless
// the owner chooses "USB-C chip" as the input source: until then the pins are never touched and no
// task runs. A missing chip is never an error: the psu service then assumes a small source.

#ifdef __cplusplus
extern "C" {
#endif

// Starts, wakes or puts to sleep the reader, as the setting says now. Call after the psu service has
// started and after every change of the setting. Never blocks.
void input_power_update(void);

#ifdef __cplusplus
}
#endif
