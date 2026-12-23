#pragma once

// Firmware identity. Single source of truth:
// - the root CMakeLists.txt reads FIRMWARE_VERSION into PROJECT_VER (the image header);
// - CI publishes it from main as the GitHub pre-release v<FIRMWARE_VERSION> (tools/release.py), with
//   the image named <FIRMWARE_NAME>-v<FIRMWARE_VERSION>.bin (pkg_firmware.py: the same name in dist/);
// - the GitHub OTA picks the release asset <FIRMWARE_NAME>-v<version>.bin.
//
// Raise the last number in every pull request that changes the firmware (CLAUDE.md); CI checks it. The
// owner decides on the first two. Always three numbers, no "-beta": the version that was tested as a
// pre-release becomes the full release as the same file. The build date comes from esp_app_get_description(), not __DATE__.
#define FIRMWARE_NAME "rd6024-controller"
#define FIRMWARE_VERSION "0.1.11"

// The public GitHub repository whose releases the device installs from (PLAN 9.1).
#define FIRMWARE_GITHUB_REPO "angeeinstein/rd6024-controller"
