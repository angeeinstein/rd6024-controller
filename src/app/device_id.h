#pragma once

// Per-board identity from the factory MAC (no storage, stable across reboots and updates).
//   tail      "1A2B3C"          the last three MAC bytes
//   id        "RDC-1A2B3C"      device ID (boot log, /api/info, later benchlink)
//   AP SSID   "RD6024-1A2B3C"   (wifi_manager)
//   hostname  "rd6024-1a2b3c"   mDNS and DHCP (wifi_manager)

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// "1A2B3C". `out` needs 7 bytes.
void device_id_tail(char *out, size_t len);

// "RDC-1A2B3C". `out` needs 11 bytes.
void device_id_str(char *out, size_t len);

#ifdef __cplusplus
}
#endif
