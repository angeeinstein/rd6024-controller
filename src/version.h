#pragma once

// Firmware identity. Single source of truth:
// - the root CMakeLists.txt reads FIRMWARE_VERSION into PROJECT_VER (the image header);
// - pkg_firmware.py names the OTA image dist/<FIRMWARE_NAME>-v<FIRMWARE_VERSION>.bin and tags the
//   GitHub release v<FIRMWARE_VERSION>;
// - the GitHub OTA picks the release asset <FIRMWARE_NAME>-v<version>.bin.
//
// FIRMWARE_VERSION is a manual semantic version (CLAUDE.md): bump it only when the owner
// publishes a release. The build date comes from esp_app_get_description(), not __DATE__.
#define FIRMWARE_NAME "rd6024-controller"
#define FIRMWARE_VERSION "0.1.0"

// The public GitHub repository whose releases the device installs from (PLAN 9.1).
#define FIRMWARE_GITHUB_REPO "angeeinstein/rd6024-controller"
