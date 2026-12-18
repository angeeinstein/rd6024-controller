#pragma once

// Firmware updates from GitHub Releases (PLAN 9.1). The repository is public, so the device reads
//   GET https://api.github.com/repos/<FIRMWARE_GITHUB_REPO>/releases/latest
// directly (no proxy in front), takes the asset named "<FIRMWARE_NAME>-v<version>.bin", follows
// the redirect to GitHub's download host and streams the image into the OTA core. TLS against the
// CA bundle; the whole download is retried 3 times. Everything runs on one short-lived task, so
// the web server stays responsive.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool ok;               // the check reached GitHub and understood the answer
    bool newer;            // latest is newer than the running firmware
    char current[24];      // running FIRMWARE_VERSION
    char latest[24];       // latest release version, without "v" ("" if unknown)
    char page_url[160];    // the release page (for the notes)
    char asset_url[384];   // the .bin download URL ("" if the release has no matching asset)
    uint32_t size;         // asset size in bytes, 0 if unknown
    char error[96];        // a sentence for a person when !ok
} ota_github_check_t;

// Called on the OTA task when a check finishes.
typedef void (*ota_github_check_cb)(const ota_github_check_t *result, void *ctx);

// Starts a check in the background; cb is called with the result. False (with err) if a check or
// install is already running or the task cannot start (then cb is never called).
bool ota_github_start_check(ota_github_check_cb cb, void *ctx, char *err, size_t err_len);

// Starts check + download + install in the background; on success the device reboots. Progress:
// ota_get_status() for bytes, ota_github_get_status() for the phase and errors.
bool ota_github_start_install(char *err, size_t err_len);

typedef enum {
    OTA_GH_IDLE,
    OTA_GH_CHECKING,
    OTA_GH_DOWNLOADING, // connecting or streaming (the OTA core says how many bytes are written)
} ota_github_phase_t;

// phase now, and the last install error ("" if none).
void ota_github_get_status(ota_github_phase_t *phase, char *err, size_t err_len);

// Semantic version compare with an optional "v" prefix: >0 if a is newer than b, 0 if equal.
// A pre-release ("1.2.0-rc1") is older than the release ("1.2.0").
int ota_github_compare_versions(const char *a, const char *b);

#ifdef __cplusplus
}
#endif
