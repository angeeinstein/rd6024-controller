# Changelog

Every user-facing change gets a line (Added / Changed / Fixed) under the version it comes with; that
section becomes the release notes. Changes that are not part of the firmware wait under
`## [Unreleased]` for the next version.

## [Unreleased]

## [0.1.11] - 2026-12-24

### Changed
- **Ramps are smoother:** a program changes the voltage or the current about 4 times a second instead
  of twice, so each step is about half as large. With a supply that only answers short requests, or
  while the line has errors, it stays at twice a second.

### Fixed
- A recording that is still running can be read, shown and downloaded up to that moment. Before, its last
  30 seconds could be missing, so a short program's recording came back empty at first.
- A program's **stop condition** that has to hold for about a second or longer (such as "constant current for
  1 s") could be missed during a ramp: its time started again about once a second.

## [0.1.10] - 2026-12-23

### Added
- AI agents see through Benchlink whether the supply is a **simulated** one (`simulated` in `get_status`
  and `get_info`).

### Fixed
- The recording of a program that is started through Benchlink has a value every second, and whether the
  output was on, like one from the web page. It was every 10 seconds, so a short program had only 2 rows.
- The task that writes recordings has more memory: after one short recording on the board, little was left.

## [0.1.9] - 2026-12-23

### Added
- **Benchlink's dashboard shows panels** for charging, programs and recordings, with lists to choose from,
  the check before a charge or a program starts, and a recording's CSV as a file to download.
- AI agents can **write programs**: store one (`save_sequence`), or check and run a whole one without
  storing it.
- AI agents can **wait** for the end of a charge or a program, or for a reading to reach a value or become
  steady (`wait_until`). Everything else, STOP included, works meanwhile.
- The events say **who** changed something through Benchlink, such as "Benchlink (Claude)".
- The dashboard has a link to the controller's own page, and its sliders end at your limits.

### Changed
- **STOP through Benchlink** answers only when the supply confirms that the output is off, and says so
  when it does not within 2 s. The STOP itself is given at once, as before.
- A STOP can be released through Benchlink only once the supply has confirmed it and its output is off.
- *Protection reset* in the events now comes when the supply confirms the reset, and says who asked for it. It
  also comes when the output is switched on again after a trip.
- When a condition ends (a protection is reset, the supply answers again), its alarm in Benchlink's
  dashboard is cleared.

## [0.1.8] - 2026-12-23

### Added
- **Pairing with Benchlink** (Settings › Benchlink): paste the link that the dashboard shows under *+ Add
  device*, or type its code of 8 digits and Benchlink's address, and tap *Pair*. No key has to be copied
  any more; *Enter a key by hand* is still there.

### Changed
- The Benchlink library is version 0.10.0 (it was 0.2.0): large answers use less of the scarce internal
  memory, and the dashboard's live values follow faster while somebody watches.

### Fixed
- After a restart or an update, the page waits until the controller has really restarted before it says
  *Back*. Before, a restart that took a moment to begin could show the old page again.

## [0.1.7] - 2026-12-23

### Added
- **Benchlink** (Settings › Benchlink): AI agents such as Claude and Benchlink's dashboard can read and
  control the supply, also from outside the network. They can set the output, charge batteries, run
  programs and record, always within your limits. Off until you switch it on; paste the lines the
  dashboard shows for a new device key. Not yet tried against a real hub.
- Releasing a STOP and resetting a tripped protection through Benchlink is always a step of its own, and
  the output stays off afterwards.
- When the Benchlink connection is lost, the output goes on by default. It can be switched off after a
  time of your choice instead.

### Fixed
- Starting or checking a charge could crash the controller: the task that does it had less memory for its
  stack (6 KB) than the check of the profile needs (8.4 KB). The supply's own task got a reserve as well.
- A charge no longer starts when STOP, the charge's *Stop* or "output off" came in during the up to 2 s in
  which the start waits for a fresh reading, also when that STOP has been released again.
- Two updates or update checks asked for at the same moment can no longer run into each other.

## [0.1.6] - 2026-12-22

### Added
- *Input power* (Settings › Limits): when the supply is fed from a source with limited power, set that
  power by hand, and the controller keeps V set × I set below what is usable at the output (75 % of it
  at first, for losses and a reserve).
- Prepared for a USB-C power delivery chip (HUSB238, STUSB4500 or AP33772S) on the controller's I²C pins:
  the usable power then follows what the charger agreed to deliver. Off until it is chosen, and not yet
  tried on real hardware.

## [0.1.5] - 2026-12-22

### Added
- The supply's clock is set by itself (Settings › Supply › *Clock*): after a start, at a change to or
  from daylight saving time, and whenever it is more than 3 s off, but never while a charge or a program
  controls the output. It can be switched off. The time zone comes from the first browser that opens the
  web interface and can be changed. The page now also shows what the supply's clock says.

### Changed
- The supply is read 8 to 9 times a second instead of about 5, with one longer request that also brings
  the temperatures, the battery voltage, Ah and Wh every time. A supply that cannot answer it is read as
  before. Recordings of *every reading* hold more readings, so they need about twice the space.
- Constant power that adjusts the current waits longer for the load to settle (about 10 s more until a
  slowly warming lamp is at the target), and goes about 4 % above the target at most instead of 9 %
  (simulated lamps). Far too much power is still lowered with the very next reading.
- *Readings per second* (Settings › Supply) is what is really measured, not what is asked for, and
  shows “–” until it is known.

### Fixed
- *Sync the supply's clock* set it to UTC, so it was wrong by the difference to local time.
- The time bar of a finished program is full, also when it ended long before its maximum duration.
- Help, plan and README said that several settings of the supply appear later: they cannot be reached
  over its connection.

## [0.1.4] - 2026-12-22

### Added
- The 15 colours of the supply's own screen, by name, for voltage, current, power and temperature
  (Settings › Appearance), to match the web interface to the supply by hand: the supply's colours
  cannot be read or set over its connection. Any other colour can still be chosen.
- Own colours are kept when a ready-made set is chosen: *My own* brings them back.

### Changed
- The web interface has its own logo, also as the icon of the browser tab: the front of a bench supply
  with its display and two terminals. The *Control* tab has a gauge as its icon.

### Fixed
- The big output values fit their fields on every screen width: at full power, *1440.0 W* reached over
  the edge on phones.

## [0.1.3] - 2026-12-22

### Added
- The colours of voltage, current, power and temperature can be chosen (Settings › Appearance): three
  ready-made sets, one of them colour-blind friendly, or a colour of your own for each, with a hint
  when it is hard to read. The dark and the light theme keep their own. Stored in the browser.

### Changed
- One look for the whole web interface (PLAN D20): panels without coloured edges, notes with an icon on
  a soft tint, a quiet tint for what is chosen, and red only as an outline, except for STOP.
- The output has a button that says what a tap does (*Switch on*, *Switch off*), next to a lamp and a
  line that says what the output does. After a tap it says *Switching on…* until the supply itself
  reports the new state; *Output unknown* when the controller cannot tell.
- The step of − and + is chosen with a selector that shows every step, instead of a button that
  cycled through them. Over-voltage and over-current protection have only − value + (0.5 V and 0.1 A a
  press; tap the number to type one).
- Deleting a battery, a program or a recording is a red trash can, and always asks once: *Keep* or
  *Delete*. Taking a step or a condition out of a program that is being edited is a cross.
- The mode next to *Output* is written out: *Constant voltage*, *Constant current*.
- Buttons no longer end in "…".

## [0.1.2] - 2026-12-22

### Added
- *Offer pre-releases* (Settings › Device and firmware › Firmware update, off by default): with it,
  *Check for updates* also offers versions that are published but may not have been tested on a real
  supply yet, and says so. `PUT /api/ota/settings`; `GET /api/ota/check` reports `prerelease` and
  `prereleases`. The setting is not part of the configuration backup, so a restore never switches it on.

### Changed
- *Install* installs exactly the version the page showed. If GitHub offers another one by then, nothing
  is installed and the page shows the new one. `POST /api/ota/install` now needs `{"version"}`.

## [0.1.1] - 2026-12-22

The first published version.

### Added
- Firmware releases on GitHub, published by CI: every new version appears as a pre-release, and
  becomes a full release once it is tested on the board. *Check for updates* offers full releases
  only.
- The admin PIN can be switched off (Settings › Device and firmware › Security, *Ask for the admin
  PIN*), and a new controller starts with it off (PLAN D17). Switching it on always sets a new PIN
  (not 1234); switching it off asks for the PIN once more. A controller that already had a PIN of
  its own keeps asking for it. `POST /api/admin/required`; `/api/status` reports
  `security.pin_required`. While it is off, the ⋯ menu has no *Unlock admin* and the setup reminder
  no longer mentions the PIN.
- `tools/monitor_hook.py`: before an upload, PlatformIO asks a serial monitor with a remote control
  (UDP 127.0.0.1:47811) to free the port, and gives it back afterwards, also after a failed upload.
  Used by the firmware and the bridge; without such a monitor nothing changes.
- `tools/esp32_bridge`: a small firmware that makes the ESP32-S3 board a USB-TTL adapter for phase 0,
  part B (native USB to UART1 on GPIO17/18, the baud rate the PC sets), so the probe can reach the
  supply's module connector without a separate adapter.
- MQTT (phase 6, `docs/spec/mqtt-notify.md`), off until switched on with the admin PIN in
  Settings › MQTT (`GET`/`PUT /api/mqtt`): the state, the charge, the run, the recording and every
  event to a broker (`mqtt://` or `mqtts://` with the built-in CA bundle or the broker's own CA
  certificate), retained where a client needs the last value, with a last will. Home Assistant
  discovery: the supply shows up as a device with its sensors and a STOP button, and with commands
  allowed also an output switch and the voltage and current setpoints. Commands from MQTT are off
  by default; STOP and output off always work. Each command goes through the same guard as the
  web UI, as manual control; a refused one raises `mqtt_command_refused`. Reconnects with a
  back-off from 2 s to 60 s. The password and the certificate are never shown again. The status
  bar shows MQTT while it is on (`state.mqtt`).
  STOP over MQTT runs the moment the message arrives, never behind other work; other commands
  that waited more than 2 s are refused rather than run late. In Home Assistant the readings and
  the output controls are unavailable while the supply does not answer, so a stale value never
  looks current. A retained output OFF or STOP (which repeats at every connect) and a refused
  subscription each raise an event that says what to do.
- Notifications (phase 6), off until set up in Settings › Notifications (`GET`/`PUT /api/notify`,
  `POST /api/notify/test`): a message through ntfy (the phone app; ntfy.sh or your own server) or
  a webhook (signed with HMAC-SHA256 when a secret is set) when a charge or program ends or
  aborts, a protection trips, the supply stops answering, STOP is pressed, a recording fails, and
  for every alarm; every event can be switched on or off. At most 6 messages a minute per channel
  (more are folded into one), retried for 10 minutes, never silently lost. A test button says per
  channel whether the message was delivered. The ntfy topic and the webhook address are shown only
  with the admin PIN (they work like passwords). Alarms raised while the controller starts are
  notified too.
- The configuration backup (`/api/config`) now has the instrument interfaces, MQTT and the
  notifications too, without passwords, tokens or secrets.
- Instrument interfaces (phase 6, `docs/spec/instruments.md`), all off until switched on with the
  admin PIN (`GET`/`PUT /api/interfaces`): SCPI over a raw socket (port 5025) and VXI-11
  (portmapper 111, core channel 9009) for PyVISA, lxi-tools and LabVIEW; Modbus TCP (502) with the
  Riden register map; an RTU bridge (8899) for programs that only know a serial port. Each can be
  read only or in control; an allow list limits the clients. Every write goes through the same
  guard as the web UI, and the calibration and system registers can never be written. mDNS
  announces SCPI while it is on; `remote_connected`, `remote_disconnected`, `remote_refused` and
  `interfaces_changed` events; `state.remote.clients`.
  VXI-11 answers pipelined calls in order as the client reads them, and `SYST:STOP` in a call
  still waiting for that runs at once. `SYST:STOP`, `OUTP OFF` and `*RST` never wait behind
  `*OPC?` or `*WAI`, in every spelling the parser takes, the SCPI path rule included
  (`OUTP:STAT ON;*WAI;STAT OFF` switches off at once), and a STOP run early keeps its place in the
  path (`*OPC?;SYST:STOP;ERR?` answers). Control bytes (below 0x20, except tab, CR and LF) in a
  SCPI command fail it with −102. On the raw socket, many queries sent at once are all answered
  in order as the client reads, also many on one line (answers go out as they are made; a query
  waits for room instead of losing answers).
- Recording in the firmware: named recordings on the controller's flash, started by hand
  (`/api/recordings/start`) or with a charge (on by default: voltage, current, power and the probe
  every 10 s) or a run (`record`, off by default). A recording goes on after a restart of the
  controller as a new part, stops cleanly when the flash is full, loses at most the last 30 s to a
  power cut at every time step, and keeps every event as a marker; notes can be added. The Files
  data, the CSV export (comma, semicolon or tab; UTC, local or seconds; mean or min/mean/max;
  markers; byte order mark) and the raw part files are streamed. `state.recording` shows the running one.
- The long history, always on: 2 days of 1-minute and 30 days of 10-minute buckets of the output
  (`/api/history/long`). It is kept in 94 small files of one flash block each, made at the first
  boot when the flash has room for them, so each 10-minute update rewrites only the blocks it
  touches.
- Recording core (`src/core/rec_*`, `long_history`): the
  file format of named recordings and the long history, the writer that folds readings into
  time steps with gaps, a reader with buckets and statistics, and the CSV export. A new tool,
  `tools/rec2csv.py`, turns the raw part files into the same CSV on a PC; it reads the
  recording's `info.json` next to them for the start time of a part that began before the
  controller's clock was set.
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
- Battery charging engine (phase 5, in the portable core; not yet in the firmware or the UI, and
  not yet tried on a real battery):
  - 23 charge profiles as JSON files in `profiles/`, one per chemistry and charge voltage:
    Li-ion NMC (4.20 V and 4.10 V long life), NCA, LCO, LMO, LiHV 4.35/4.40 V, LiFePO4 (3.60,
    3.65 and 3.45 V long life), LTO, Na-ion, lead-acid (AGM, spiral AGM, gel, flooded, deep-cycle
    flooded, calcium), NiMH, NiCd, NiZn, supercapacitor, and an example stage list; each with its
    sources and the values still to verify; `tools/gen_profiles.py` checks them and builds
    them into the firmware. The format is in `docs/spec/charging.md`.
  - four charge methods: CC/CV with precharge and storage, lead-acid bulk/absorption/float with
    temperature compensation and equalize, nickel with −ΔV, zero-ΔV, dT/dt and timer, and a
    free stage list;
  - a pre-check that refuses wrong cell counts (and names the plausible ones), packs without a
    BMS, batteries above 60 V, and charges whose end the supply cannot measure;
  - every abort of PLAN 6.3, each with a plain sentence, and the supply's own cut-off, OVP, OCP
    and Max Power set as a backstop if the controller stops;
  - internal resistance, state of charge and time remaining, "finish by", storage mode, maintain
    (float, trickle), and resume after a short controller reboot;
  - hardened after an independent review: no profile can allow nickel above C/10 without the
    temperature probe, the internal-resistance step no longer ends a NiMH charge early, the
    charge is counted across missing samples, the precharge current stays within the charge
    current, a missing output state holds the charge instead of counting as "off", an
    over-temperature stop is never reported as charged, an empty terminal is never reported as
    charged, resume checks the profile again, and the first lead-acid setpoint is already
    temperature-compensated.
- Battery charging in the firmware and the web UI (not yet tried on a real supply or battery):
  - **Battery screen:**
    - a battery library: name, profile, cells, capacity, current limit, BMS, probe;
    - a profile view with every value per cell and for the pack, the sources, and the values
      still to verify;
    - a check before every start, which names the plausible cell counts;
    - the running charge: the method's phases, the engine's sentence, voltage, current, state of
      charge, time left, Ah, Wh, internal resistance, a live chart, and the supply's own
      protection settings (those the controller cannot set yet are marked);
    - a history of sessions per battery;
    - a "Charging" chip in the status bar.
  - **Firmware:**
    - the charge runs in the supply task and owns the output, and every setpoint passes the
      guard;
    - STOP, switching the output off, a front-panel change or a lost link ends it;
    - the battery registers are read every second while charging;
    - the supply's OVP and OCP are set for the session and put back afterwards;
    - an interrupted charge resumes after a short controller reboot, only when everything still
      fits; otherwise the output goes off.
  - **Storage:** the battery library and the session history on the controller's flash (LittleFS,
    mounted at `/data`); the running session in NVS.
  - **Simulator:** the simulated supply can have a battery as its load (Settings › Device), so a
    charge can be tried without hardware.

- Automation engines in the portable core (phase 4; not yet in the firmware or the UI), described
  in `docs/spec/automation.md`:
  - **programs:** step lists with set, ramp, hold, wait until, repeat and measure, with abort and
    stop conditions and a time limit; soft start, timed output and sweeps (with a result table and
    compliance stops) are built from a few fields; five example programs in `programs/`;
  - **constant power:** holds a power by adjusting the voltage or the current, stable on resistors,
    lamps and Peltier elements;
  - **auto-off in manual mode:** off when the current stays low, after a set Ah or Wh, above a
    voltage or temperature, at a set time, or after a set on-time, each with a sentence why;
  - every engine owns the output through the guard and shares the charger's safeguards (one
    session core for both): STOP, the confirmed "off" at the end, aborts on failed or mismatched
    writes, front-panel changes, lost links and lowered limits;
  - programs are not resumed after a controller reboot: the output goes off instead.

- Automation in the firmware and the web UI (not yet tried on a real supply):
  - **Automation screen:** quick starts for soft start, timed output and sweeps; constant power;
    a program library (the five examples built in, up to 32 of your own on the controller's
    flash) with a step-by-step editor and a JSON view; the running program or constant power with
    its step, live values, a chart and Stop; sweep results as a table, an X–Y chart and a CSV
    download; a status-bar chip while a run owns the output.
  - **Auto-off** for manual mode, also from the Control screen; after a controller reboot it is
    re-armed only when the output is still on with the same setpoints (D15).
  - **Firmware:** a run owns the output like a charge (never both at once), with the same
    safeguards; a run that was in progress at a reboot is not resumed, the output goes off.
  - New events `program_*`, `power_*` and `autooff_*`.
  - Changing an auto-off while it watches keeps the time on and the Ah and Wh counted so far.
- **Request bodies:** every endpoint now refuses JSON nested more than 32 levels deep (400), wants
  the whole body within 10 s (408), and closes the connection after a refused body, so a
  stalled or oversized upload cannot hold the web server.
- **Help pass:** every help article checked against its screen, the firmware and the numbers in
  the code, with the wrong statements corrected and the missing controls explained; a new
  *Getting started* article (status bar, STOP, banners, the admin PIN, stale values) under
  ⋯ › Help, links between related articles, the format of a program's JSON, and a help button on
  the dialogs that had none.

### Fixed
- The firmware crashed at every start on a real board, right after loading the battery list, and
  restarted in a loop, so its Wi-Fi access point never appeared. Reading the built-in example
  programs put a 19 KB temporary copy of a program on the 8 KB start-up stack. Programs are now
  reset in place, and the build fails if any function of ours needs more than 3 KB of stack for
  itself.
- Joining a home Wi-Fi network crashed the controller as soon as the router gave it an address, and
  it restarted in a loop. The Wi-Fi task ran out of stack while saving the network list. Its stack
  is now 6 KB (was 4 KB), the list is copied on the heap, and every connection logs how much stack
  was left. Settings › Wi-Fi now shows **password refused?** instead of **wrong password**: a router
  that still holds an earlier connection after a restart answers the same way as a wrong password.
- Uploads over the ESP32-S3's native USB port (the board's "USB" port) broke off after about 10 s
  whenever the board was restarting in a loop, and left no bootable firmware. The platform's
  esptool 4.5.1 switches the chip's watchdogs off at a wrong address. The firmware and the bridge
  now use esptool 4.8.1 (`platform_packages`); `tools/esptool_deps.py` installs the one Python
  package it needs (`intelhex`) into PlatformIO's Python the first time.
- A voltage sweep with the default settings ended at its first point on the real supply: at 0 V
  with nothing connected the RD6024 reports constant current (CC) while no current flows, and the
  compliance stop trusted that flag alone. The automation now counts CC only when the measured
  current is at the current limit (within 10 %, at least 0.02 A, at most half the limit, so a
  20 mA LED compliance is covered too), and CV only when the measured voltage is at the set voltage
  (likewise, at least 0.05 V). The same false flag would also have
  held constant power at 0 V.
- No temperature probe plugged in showed "probe −191 °C" on the Control screen (and in MQTT, SCPI
  and recordings). Probe readings outside −40 to 125 °C now count as missing everywhere.
- Short hold times in messages read "for 1 s" for 0.5 s; times below 10 s now show tenths.
- The start-up warning about factory defaults names the one still in use (with the PIN switched
  off, only the access point password).
- Every compiler warning in the firmware's own code now fails the build. A new API route that did not
  fit the route table was only a warning, and the route would have answered 404.
- Control: OVP and OCP are greyed out while a program or constant power owns the output too (the
  controller refused the change then anyway). Device: the restore question no longer says Wi-Fi
  networks are restored (they are not), and an update refused during a run names a program or
  constant power instead of a "sequence". Wi-Fi: the factory password note points to the help, not
  to a manual that does not exist.
- `PUT /api/supply/settings` (and a Modbus write of several settings registers) with more than
  one setting could apply part of it when the supply's write queue was nearly full: the writes of
  one request are now queued all or none (503, Modbus exception 0x06, and nothing changes).
- `rd_probe.py`:
  - closed input no longer counts as consent;
  - `write-test` always restores the setpoints;
  - the RD6012P current reads correctly in `watch`.
