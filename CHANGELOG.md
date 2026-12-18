# Changelog

Every user-facing change gets a line under `## [Unreleased]` (Added / Changed / Fixed). A release
turns that section into its notes.

## [Unreleased]

### Added
- Project plan (`docs/PLAN.md`) and a summary of the RD6024 manual (`docs/hardware/rd6024.md`).
- Phase 0 tools:
  - `tools/rd_probe.py` identifies any RD60xx; reads and decodes its registers; measures speed;
    watches live values; checks the keypad lock; times writes; finds the registers of front-panel
    settings (`scan-diff`); listens to a serial line (`sniff`); writes a report.
  - `tools/rd_sim.py` is a simulated supply to try them on.
  - Steps in `docs/hardware/phase0.md`.
- Plan: the ESP32 on the 8-pin module connector inside the enclosure (D9), an input power budget
  for the step-up and USB-C PD input (D10), optional expansion modules (D11).

- Phase 1, firmware skeleton (ESP32-S3, ESP-IDF 5.2.1 via PlatformIO). The firmware has a
  simulated RD6024 so it can be used without a supply. It builds, but it has not been started on
  a board yet.
  - **Portable core** (`src/core`, tested on the PC with sanitizers):
    - Modbus RTU and a Modbus master (no hidden retries);
    - the RD60xx model table and register map;
    - a simulated RD60xx;
    - the poll scheduler (STOP first, writes coalesced, Local mode, link state);
    - the guard (limits, input power budget, ownership, STOP latch);
    - history and events.
  - **Firmware:**
    - from VibraShock: the Wi-Fi manager (access point always on, 8 saved networks, mDNS
      `rd6024.local`) and OTA (upload with a project token and rollback);
    - new: OTA from GitHub Releases;
    - the web server with the embedded UI and the device API of `docs/spec/api.md`, over REST
      and WebSocket;
    - the supply service on UART1, with the simulated supply as a switch;
    - admin PIN, STOP and Local button, status LED, health and coredump report;
    - a release script.
  - **Web UI** (React + TypeScript + Vite; 134 KB gzipped, built and embedded by
    `tools/embed_web.py`):
    - the status bar with STOP;
    - the Control screen: readouts, setpoints, OVP/OCP, available power, presets, Local mode,
      and a live chart with CSV/PNG export;
    - Settings: supply, limits, Wi-Fi, device and firmware with OTA, appearance;
    - a help page per screen;
    - a mock device for development and tests.
  - **CI** now builds and tests the core, the web UI (with browser tests) and the firmware.
  - **Hardened after independent reviews** of the supply path and of OTA, HTTP and admin:
    - setpoints are checked against pending writes;
    - limits are rounded down to the register step;
    - STOP survives transport switches and also reaches a real supply in simulator mode;
    - the STOP button toggles Local only on release, and a stuck button is detected;
    - no setpoints are accepted on a lost link;
    - the `X-RD6024` header against cross-site requests, and a `Host` check against DNS
      rebinding;
    - WebSocket clients that stop reading are dropped, so the web server never blocks;
    - the update check runs in the background, and uploads are refused while the output is on;
    - a PIN lockout that grows each round;
    - a restart timer that rolls back a firmware that hangs at boot.

### Fixed
- `rd_probe.py`:
  - closed input no longer counts as consent;
  - `write-test` always restores the setpoints;
  - the RD6012P current reads correctly in `watch`.
