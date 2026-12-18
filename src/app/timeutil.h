#pragma once

// Clock helpers shared by the API and the events. Monotonic time is ms since boot (t_ms in the
// API); wall-clock time is valid only once SNTP or the browser set it (api.md: utc is null then).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Milliseconds since boot (esp_timer), the API's t_ms.
int64_t time_ms_since_boot(void);

// True once the wall clock was set (any time after 2021-01-01).
bool time_is_valid(void);

// Unix time in ms, or 0 when the clock is not set.
int64_t time_unix_ms(void);

// Writes "2026-12-18T10:00:00Z" for the given Unix ms (0 = now). Returns false (and writes "")
// when the clock is not set or unix_ms is 0 and the clock is not set.
bool time_format_iso(int64_t unix_ms, char *out, size_t len);

#ifdef __cplusplus
}
#endif
