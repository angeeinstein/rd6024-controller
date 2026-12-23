# rd6024-controller

ESP32 firmware (ESP-IDF, PlatformIO) that controls a Riden RD6024 bench power supply over its
Wi-Fi module port: web interface, live charts and recording, automation, battery charging
profiles, OTA updates, and Benchlink integration.

Status: runs on the owner's board (ESP32-S3 N16R8) with a real RD6024 (firmware 1.40): the web
interface, setpoints, output, live charts and voltage sweeps are in use there. Battery charging
(23 charge profiles, the charge engine, the Battery screen) is tested in simulation, but has not
charged a real battery yet.
Benchlink (phase 3, `docs/spec/benchlink.md`), off until it is set up in Settings › Benchlink: AI agents
such as Claude and Benchlink's dashboard read and control the supply, with 46 actions, live values and
events; tested on a PC against a simulated supply, not yet with a real hub.
Automation (phase 4: programs with ramps, holds, waits, repeats and sweeps; constant power;
auto-off for manual mode) is tested in simulation, and sweeps on the real supply; the firmware runs
them through the API (`/api/programs`, `/api/run`, `/api/auto_off`), with the
example programs in `programs/` built in as the built-in programs. Recording in the firmware:
named recordings on the controller's flash (by hand, or with a charge or a run; they go on after
a restart), the always-on long history (2 days at 1 min, 30 days at 10 min) and the CSV export,
through `/api/recordings` and `/api/history/long` (`docs/spec/recording.md`). Instrument
interfaces (phase 6, `docs/spec/instruments.md`), off until switched on in the settings: SCPI
on port 5025 and over VXI-11 (PyVISA `TCPIP::<host>::INSTR`), Modbus TCP on port 502 with the
Riden register map, and an RTU bridge on port 8899 (`tools/rd_probe.py --port
socket://rd6024.local:8899`); the protocols are tested on the PC, not yet
with real instrument software.
MQTT with Home Assistant discovery, and notifications through ntfy and webhooks
(`docs/spec/mqtt-notify.md`), both off until set up in Settings › MQTT and Settings ›
Notifications; the payloads, the rules and the requests are tested on the PC, not yet against a real
broker or ntfy. What was measured on the supply (phase 0) is in
[docs/hardware/rd6024.md](docs/hardware/rd6024.md). The simulated supply (Settings › Device) can have a resistor or
a battery as its load, so everything can be tried without hardware.

| Part | Where | Build and test |
|---|---|---|
| Firmware (ESP32-S3, ESP-IDF via PlatformIO) | `platformio.ini`, `src/` | `pio run -e esp32s3` |
| Portable core (Modbus, models, guard, scheduler) | `src/core/` | `cmake -S test_host -B build/host && cmake --build build/host && ctest --test-dir build/host` |
| Benchlink device (actions, live values, events) | `src/bench/`, `test_bench/` | `cmake -S test_bench -B build/bench && cmake --build build/bench && python test_bench/test_bench.py` (needs `pip install websockets`) |
| Web UI (React + TypeScript + Vite) | `web/` | `cd web && npm ci && npm test && npm run e2e` |
| Phase 0 tools (probe, simulator), generators | `tools/` | `python -m unittest discover -s tools/tests`, `python tools/gen_profiles.py --check`, `python tools/gen_programs.py --check` |

`sdkconfig.esp32s3` is generated from `sdkconfig.defaults` the first time the firmware is built and
is not in git. A setting added to the defaults later does not reach an existing copy, so after an
update a build can stop with "sdkconfig.esp32s3 is older than the MQTT settings in
sdkconfig.defaults": delete that file (PowerShell: `Remove-Item sdkconfig.esp32s3`) and build again.

Plan: [docs/PLAN.md](docs/PLAN.md) · Device API: [docs/spec/api.md](docs/spec/api.md) · Automation: [docs/spec/automation.md](docs/spec/automation.md) · Instrument interfaces: [docs/spec/instruments.md](docs/spec/instruments.md) · MQTT and notifications: [docs/spec/mqtt-notify.md](docs/spec/mqtt-notify.md) · Phase 0 steps: [docs/hardware/phase0.md](docs/hardware/phase0.md) · Benchlink: [docs/spec/benchlink.md](docs/spec/benchlink.md) · Releases: [RELEASING.md](RELEASING.md)
