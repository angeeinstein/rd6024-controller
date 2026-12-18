#pragma once

// Status LED (the board's WS2812): VibraShock's LED module, events not colours. Callers report
// what happened; this module decides how it looks. Re-hueing a state is a one-line change here.
//
// Base layer, highest priority first (read from the psu service and the OTA core):
//   STOP latched            red, slow blink
//   firmware update running violet, breathing
//   Local mode              blue, steady
//   supply link lost/stale  amber, blink
//   no supply found         amber blip every 3 s
//   ready                   green, dim steady
// One-shot flashes (queued, played one at a time, over the base layer):
//   ready (boot done)       green x2
//   Wi-Fi connected         cyan x1, long
//   STOP pressed            red x3, fast
//   Local mode toggled      blue x2
//   update installed        white x3
//   error                   red x2, long

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    LED_EV_READY,
    LED_EV_WIFI_CONNECTED,
    LED_EV_STOP,
    LED_EV_LOCAL_TOGGLED,
    LED_EV_OTA_DONE,
    LED_EV_ERROR,
} led_event_t;

// Sets up the LED and its task. False (warn and continue) if the LED cannot be driven.
bool led_start(void);

// Queues a one-shot flash. Callable from any task; never blocks.
void led_event(led_event_t ev);

#ifdef __cplusplus
}
#endif
