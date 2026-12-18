#pragma once

// Source-agnostic OTA core (VibraShock, nearly as is; PLAN 9.1). The upload handler and the
// GitHub download feed the same begin/write/end sequence.
// - The project token (ota_token.h) must appear somewhere in the image, also across chunk
//   boundaries, or the image is refused: "not an RD6024 controller build".
// - esp_ota_end checks magic, segments and SHA-256.
// - A blocker hook (the psu service) refuses an update while a charge or sequence owns the output.
// - Rollback: ota_mark_valid() is the last line of app_main.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    OTA_IDLE,
    OTA_WRITING,
    OTA_DONE,  // image set as boot partition; reboot follows
    OTA_ERROR, // last attempt failed, see error
} ota_state_t;

typedef enum {
    OTA_SRC_UPLOAD,
    OTA_SRC_GITHUB,
} ota_source_t;

typedef struct {
    ota_state_t state;
    ota_source_t source;
    uint32_t bytes_written;
    uint32_t total_bytes;    // 0 if unknown
    bool available;          // a second OTA slot exists
    char running_partition[17];
    char error[96];          // a sentence for a person ("" if none)
} ota_status_t;

// Creates the lock, and while a fresh update is on trial arms a 90 s restart that
// ota_mark_valid() cancels (a boot that hangs then rolls back). Call first thing in app_main.
void ota_init(void);

// Returns true (with a sentence in why) when an update must not start now.
typedef bool (*ota_blocker_fn)(char *why, size_t why_len);

void ota_set_blocker(ota_blocker_fn fn);

// Starts writing into the inactive slot. total_bytes may be 0 (unknown). On false, err holds the
// reason and the status is OTA_ERROR (or unchanged if another update is running).
bool ota_begin(uint32_t total_bytes, ota_source_t source, char *err, size_t err_len);

// Appends a chunk. False on a flash error (the session is aborted, status OTA_ERROR).
bool ota_write(const void *data, size_t len);

// Checks the token and the image and sets the boot partition. True: reboot next.
bool ota_end(void);

// Aborts a running session (no-op otherwise). reason may be NULL.
void ota_abort(const char *reason);

void ota_get_status(ota_status_t *out);

// True while a session is writing, or a new image waits for the reboot (OTA_DONE).
bool ota_busy(void);

// Cancels the pending rollback of a freshly updated image. Last line of app_main.
void ota_mark_valid(void);

// Reboots 1.5 s from now, after the HTTP answer went out.
void ota_schedule_reboot(void);

#ifdef __cplusplus
}
#endif
