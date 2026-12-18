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

### Fixed
- `rd_probe.py`:
  - closed input no longer counts as consent;
  - `write-test` always restores the setpoints;
  - the RD6012P current reads correctly in `watch`.
