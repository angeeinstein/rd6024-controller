#pragma once

// Firmware updates from GitHub Releases (PLAN 9.1). The repository is public, so the device reads
//   GET https://api.github.com/repos/<FIRMWARE_GITHUB_REPO>/releases/latest
// directly (no proxy in front; with pre-releases switched on: the list of the newest releases, of
// which it takes the highest version), takes the asset named "<FIRMWARE_NAME>-v<version>.bin", follows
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
    bool prerelease;       // latest is a pre-release (only with pre-releases switched on)
    char current[24];      // running FIRMWARE_VERSION
    char latest[24];       // latest release version, without "v" ("" if unknown)
    char page_url[160];    // the release page (for the notes)
    char asset_url[384];   // the .bin download URL ("" if the release has no matching asset)
    uint32_t size;         // asset size in bytes, 0 if unknown
    char error[96];        // a sentence for a person when !ok
} ota_github_check_t;

typedef enum {
    OTA_GH_CHECK_IDLE,     // no check since boot
    OTA_GH_CHECK_CHECKING,
    OTA_GH_CHECK_DONE,     // result valid
    OTA_GH_CHECK_ERROR,    // result.error says why
} ota_github_check_state_t;

// Starts a check in the background (POST /api/ota/check). False (with err) if a check or install
// is already running, a new image waits for the reboot, or the task cannot start. Nothing is
// ever sent to a client from the OTA task: GET /api/ota/check reads the stored result.
bool ota_github_start_check(char *err, size_t err_len);

// The last check result and its state (also the check an install did).
void ota_github_get_check(ota_github_check_t *out, ota_github_check_state_t *state);

// Starts check + download + install of `version` (the `latest` of a check) in the background. If
// GitHub offers another version by then, nothing is installed. On success the device reboots. Progress:
// ota_get_status() for bytes, ota_github_get_status() for the phase and errors.
bool ota_github_start_install(const char *version, char *err, size_t err_len);

// Whether checks and installs also take pre-releases, which are published before they are tested
// (NVS ota/prerelease, default off). Setting it forgets the last check, which was made with the
// other choice; false (with err) while a check or install runs, or when it cannot be stored.
bool ota_github_get_prereleases(void);
bool ota_github_set_prereleases(bool on, char *err, size_t err_len);

typedef enum {
    OTA_GH_IDLE,
    OTA_GH_CHECKING,
    OTA_GH_DOWNLOADING, // connecting or streaming (the OTA core says how many bytes are written)
    OTA_GH_DONE,        // installed; the reboot follows
} ota_github_phase_t;

// phase now, and the last install error ("" if none).
void ota_github_get_status(ota_github_phase_t *phase, char *err, size_t err_len);

// Semantic version compare with an optional "v" prefix: >0 if a is newer than b, 0 if equal.
// A pre-release ("1.2.0-rc1") is older than the release ("1.2.0").
int ota_github_compare_versions(const char *a, const char *b);

#ifdef __cplusplus
}
#endif
