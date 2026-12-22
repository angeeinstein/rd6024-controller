#pragma once

// Admin PIN (PLAN 7.3, windtunnel D37/D48; can be switched off, D17). When on, needed for limits, Wi-Fi changes, OTA, configuration
// restore, reboot, the debug bridge and the simulator switch; reading and normal control need none.
// - The PIN is stored as SHA-256(salt || PIN) with a random 16-byte salt (NVS admin/pin).
// - With nothing stored, the default PIN "1234" is in effect and flagged (the UI warns, like
//   can-tool's default-credential warning).
// - Unlocking gives a 10-minute session token in an HttpOnly cookie. Up to 4 sessions at once.
// - The PIN is 4..12 digits.
// - 5 wrong PINs in a row lock unlocking for 30 s, doubling with every further round up to
//   15 min; a correct PIN resets it. The lockout blocks only admin, never control or STOP.

#include <stdbool.h>
#include <stddef.h>

#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ADMIN_DEFAULT_PIN "1234"
#define ADMIN_SESSION_S 600
#define ADMIN_COOKIE "rdc_admin"

void admin_init(void);

// True when the PIN is asked for and is still the factory 1234 (false while the PIN is off).
bool admin_pin_is_default(void);

// False when the PIN is switched off: then every request has admin rights (admin_check is true).
bool admin_pin_required(void);

// Switches the PIN on (with new_pin, 4..12 digits, not 1234, which becomes the PIN; every session
// ends, the caller's too) or off. The caller checks admin rights first. 200, or 422/500 with a sentence in err.
int admin_set_required(bool on, const char *new_pin, char *err, size_t err_len);

// Checks the PIN. 200: a new session; its cookie header value is written to set_cookie (send it as
// "Set-Cookie"). 401: wrong PIN. 429: locked out (also for the wrong PIN that starts a lockout).
// err gets a sentence on failure.
int admin_unlock(const char *pin, char *set_cookie, size_t cookie_len, char *err, size_t err_len);

// True when the request carries a valid session cookie.
bool admin_check(httpd_req_t *req);

// Seconds left in the request's session, 0 if none.
int admin_remaining_s(httpd_req_t *req);

// Ends the request's session. Writes the clearing cookie to set_cookie.
void admin_lock(httpd_req_t *req, char *set_cookie, size_t cookie_len);

// True for 4..12 digits.
bool admin_pin_valid(const char *pin);

// Sets a new PIN. Every session except the one of `keep` (the request that changed it; may be
// NULL) ends. False on an invalid PIN or an NVS error.
bool admin_set_pin(const char *pin, httpd_req_t *keep);

// True if pin is the current PIN (used to confirm the old PIN before a change).
bool admin_verify_pin(const char *pin);

#ifdef __cplusplus
}
#endif
