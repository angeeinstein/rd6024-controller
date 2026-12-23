# RD6024 controller: project plan

An ESP32 firmware (ESP-IDF, built with PlatformIO) that controls a Riden RD6024 bench power supply
over its Wi-Fi module port. It has its own web interface and battery charging profiles, and it
connects to benchlink. It replaces the Riden Wi-Fi module and the Riden desktop software.

This is the plan before any code. Items marked **verify** are taken from community projects or
from memory and must be checked on the real RD6024 first (phase 0).

---

## 1. Goals

1. **Everything the Riden PC software does:** setpoints, output on/off, OVP/OCP, presets M0–M9,
   live values, curves, data recording and export, supply settings and clock.
2. **More than a supply can do on its own:** ramps, sequences, software constant-power mode,
   timers and auto-off conditions, sweeps and I-V curves, long recordings.
3. **Smart battery charging:** a profile per chemistry, a battery library, a charge state machine
   with several independent safety stops, and a history per battery.
4. **A web interface** that works offline on the LAN, on a phone and on a desktop. It is built on
   what VibraShock and windtunnel-controller taught (bug fixes, UI polish, performance).
5. **benchlink** as the remote and Claude interface, built with the benchlink ESP32 library and
   the existing `power_supply` conventions (`power_output/1`, `limits/1`, `telemetry/1`,
   `sequencer/1`).
6. **OTA updates with rollback.** One image carries both the firmware and the web UI.

Principle (owner, 2026-12-18): **good rather than easy.** There are no compromises on
functionality or performance for the sake of a simpler build. The earlier projects are sources of
lessons, not templates to copy feature by feature.

Non-goals:
- **No load or discharge functions.** The RD6024 can only source current, not sink it. Capacity
  tests by discharging are therefore not possible, nor is cell balancing.
- **No safety rating.** As in windtunnel-controller (D5), this is convenience, not a certified
  protection device. The supply's own OVP/OCP and a fuse stay the last line of defence.

---

## 2. What is known about the hardware (and what to verify)

### 2.1 Interface

| Item | Known | Source |
|---|---|---|
| Protocol | Modbus RTU, slave address 1, holding registers | Baldanos/rd6006, ShayBox/Riden |
| Port | The Wi-Fi module header carries 5 V, GND, TX, RX and EN. Some dongles have no 3V3 on the header. | morgendagen/riden-dongle |
| Supply settings | Menu: *UART Interface* = `TTL` or `TTL+EN` (not `WiFi`), *UART Baudrate*, *Address* = 1 | riden-dongle, rdtech-esphome |
| Speed, stock firmware | "Less than 10 queries/second", baud rate best at 19200 or below | riden-dongle |
| Speed, UniSoft firmware | About 65 queries/s at 921600 baud. **Not available for the RD6024.** | riden-dongle, rdtech-esphome |
| Keypad | **Locked as soon as communication starts, cannot be unlocked by hand; only the power button works; unlocks 3 s after communication stops** | manual, riden-dongle |
| Interfaces (newer firmware) | Menu *Communication*: USB (micro USB, CH340, the default), WiFi, TTL, RS485; address 1–255; baud rate. The manual says "TTL is not available now"; the owner's unit offers TTL. | manual, owner |
| RS485 | Up to 32 supplies of the same model on one bus, one address each | manual |
| Settings not in the community map | Max Power (limits V set × I set), Update Rate (Low/Mid/High), the battery charger's cut-off current and temperature, temperature unit, display style, interface/address/baud | manual; registers found with `rd_probe scan-diff` |
| Battery terminal | Separate green terminal with battery detection and the supply's own cut-off (current, probe temperature); packs with a BMS go on the normal output | manual |
| Presets | Register 19 (active preset) is not updated when a preset is picked on the front panel. Active OVP/OCP cannot be read reliably after a recall. | riden-dongle |
| Firmware changes | "Recent stock firmware versions may break Modbus" | ShayBox/Riden |
| Newer dongles | ESP8684-based, encrypted. People have soldered in ESP-12F or an ESP32 module that is almost pin-compatible. | riden-dongle |

**Consequences:**
- **Polling budget:** with stock firmware it is about 5–10 transactions per second, and every
  write takes one of them. The design must make every transaction count (section 4.2).
- **The front panel is locked while the controller talks** (manual). The output button is locked
  too, so:
  - the controller needs a **Local mode** that stops talking, so the keys unlock within 3 s;
  - a **physical STOP button on the ESP32** is required (section 2.4);
  - see section 4.2.

**How the ESP32 connects (D7, D9):** the ESP32 plugs into the **8-pin communication module
connector** on the back, in place of the Wi-Fi module, inside the owner's enclosure. Every way
below uses that connector, except USB. A transport layer under the Modbus master means the rest
of the firmware does not care which way is used. In order of preference, decided by phase 0
(part B):

| Way | How | Note |
|---|---|---|
| 1. Header, TTL mode | UART1 on the header's TX/RX | The goal. Whether newer firmware has it working is the question. |
| 2. Header, RS485 mode | the same wiring, if the supply drives the plain serial line in this mode | likely, since the RS485 board is only a transceiver (to test) |
| 3. Wi-Fi module protocol, on the same connector | the ESP32 plays the original module; the supply in WiFi mode | only if 1–2 fail; needs `sniff` traces of the original module first, so it is kept until phase 0 B4 is done |
| ~~USB~~ | not used by the firmware (front port; owner, D9). Phase 0 part A uses it only to measure the supply from a PC. | |

### 2.2 Register map (Baldanos/rd6006 `registers.md`; verify on the RD6024)

| Reg | Content | Group |
|---|---|---|
| 0 | Model ID (e.g. 60181 = RD6018). Selects the scaling. | identity |
| 1–2 | Serial number | identity |
| 3 | Firmware version | identity |
| 4–7 | Internal temperature °C/°F (sign + value) | slow |
| 8, 9 | V set, I set | fast |
| 10, 11 | V out, I out | fast |
| 12, 13 | Ah, power (display) | fast |
| 14 | V in | fast |
| 15 | Keypad lock | fast |
| 16 | Protection (1 = OVP, 2 = OCP) | fast |
| 17 | CV/CC | fast |
| 18 | Output on | fast |
| 19 | Preset (write = recall) | write |
| 32, 33 | Battery mode, battery voltage | slow |
| 34–37 | External temperature probe °C/°F | slow |
| 38–41 | Ah, Wh (32 bit) | slow |
| 48–53 | Clock (year … second) | slow / write |
| 55–62 | Calibration (zero/scale of V, I, back V, back I) | read only, never written |
| 66–72 | Settings: take ok, take out, boot power, buzzer, logo, language, backlight | slow |
| 80–119 | M0–M9: V, I, OVP, OCP (4 registers each); M0 = active values | slow |
| 256 | System (bootloader entry) | **never written** |

**Compatibility (D3):** the firmware supports the whole RD60xx family and every firmware version,
not only the owner's unit. The model comes from register 0, and the scaling from a model table
(`tools/rdlib.py` now; the same table moves to the firmware's `core/`):

| Model | IDs | V | I | P | Note |
|---|---|---|---|---|---|
| RD6006 | 60060–60064 | /100 | /1000 | /100 | |
| RD6006P | 60065 | /1000 | /10000 | /1000 | |
| RK6006 | 60066 | /100 | /1000 | /100 | |
| RD6012 | 60120–60124 | /100 | /100 | /100 | |
| RD6012P | 60125–60129 | /1000 | /10000 or /1000 | /1000 | current range in register 20 |
| RD6018 | 60180–60184 | /100 | /100 | /100 | |
| RD6018P | 60185–60189 | /1000 | /1000 | /1000 | |
| RD6024 | 60240–60244 (60241 seen) | /100 | /100 | /100 | |
| RD6030 | 60300–60304 (60301 seen) | /100 | /100 | /100 | |

- Power (registers 12–13), Ah and Wh are 32 bit. Ah and Wh are /1000.
- Differences between firmware versions are handled as **detected capabilities and a quirks
  table**: the controller reads what answers, and known quirks are keyed by model and firmware.
  Examples: the inverted buzzer register on old UniSoft versions; the preset register that does
  not follow the front panel.
- Unknown models or IDs are shown with a clear message and the raw values. They are never guessed
  silently.
- Speed and quirks are measured on the RD6024 first. Other models are added when someone measures
  them with `rd_probe`.

### 2.3 Phase 0 checklist (before any firmware)

The tools exist: `tools/rd_probe.py` (with `tools/rd_sim.py` to try it), and the steps for the
owner are in [`docs/hardware/phase0.md`](hardware/phase0.md). It runs on a PC with a USB-TTL
adapter. Later the same script also runs through the firmware's debug bridge over Wi-Fi
(section 8.2).

1. Measure the module header with a multimeter: pinout, logic level (expected 3.3 V), the 5 V rail,
   and what EN does.
2. Find out how much current the 5 V pin can supply. An ESP32 draws peaks of 300–500 mA with
   Wi-Fi.
3. Note the RD6024 firmware version (shown at boot and in register 3).
4. Set the supply menu to TTL, the baud rate and address 1.
5. Read all registers from section 2.2 and confirm the scaling against the display.
6. Measure the real transaction rate at 9600, 19200, 38400 and 115200 baud: latency per request,
   error rate, and whether a block read of 8–18 costs the same as one register.
7. Keypad: does reading alone lock it, or only writing? How long after the last access does it
   unlock?
8. Front-panel changes: do registers 8, 9 and 18 follow at once when the knob is turned?
9. Battery mode: what do registers 32/33 show with a battery on the output and the output off?
10. Back-feed: with a battery connected and the supply switched off at mains, does current flow
    back into the supply? Measure it. This decides whether a diode or relay is needed for charging.

Results go into `docs/hardware/rd6024.md`, like `RIGOL_MHO900.md` in benchlink.

### 2.4 Which ESP32

| Option | Pros | Cons |
|---|---|---|
| **ESP32-S3, 8–16 MB flash, PSRAM (recommended)** | RAM for TLS (benchlink), several WebSocket clients and long chart buffers; native USB for the console while UART1 talks to the supply; LittleFS space for logs | Larger board, so it sits outside the supply or in a small case |
| ESP32-C3 / ESP-12F-shaped ESP32 module inside the dongle | Fits in the original slot, nothing outside | 400 KB RAM without PSRAM and 4 MB flash: tight with TLS, a rich UI and logging; antenna inside a metal case |

**Decided (D1):** a **plain ESP32-S3 board**, not the VibraShock board. Typical choice: ESP32-S3-DevKitC-1
N16R8 or N8R8, i.e. 8–16 MB flash and 8 MB PSRAM. The firmware needs at least 8 MB flash and
PSRAM.

| Function | Pins / part | Note |
|---|---|---|
| Supply UART (UART1) | two free GPIOs to TX/RX of the 8-pin module connector, GND shared (plus EN if the supply uses it) | 3.3 V logic (verify, phase 0) |
| Power | 5 V from the module connector, or from the enclosure's own 5 V | depends on how much the connector can supply (phase 0). The ESP32 runs from the same input as the supply, so it restarts when the source drops out (section 4.3). |
| I²C expansion bus | two GPIOs, with a connector in the enclosure | for the modules of section 9.3 (PD controller, cell monitor, sensors) |
| Console and first flash | native USB of the S3 | UART0 stays free |
| Status LED | the board's WS2812 (GPIO48 on DevKitC-1 v1.0, GPIO38 on v1.1; set in `pins.h`) | VibraShock's LED module: events, not colours |
| STOP button | **an external button on the case (required, D8)**; BOOT (GPIO0) also works as STOP | The supply's own output button is locked while the controller talks. Short press: STOP (output off, every engine aborted). Long press: Local mode. |
| SD card (optional) | SDMMC 4-bit or SPI on free GPIOs, card-detect optional | pins chosen with the board in hand; `pins.h` is the only place |
| External temperature probe | the RD6024's own probe input (registers 34–35); optionally a DS18B20 on one GPIO | |

All pins live in one `pins.h` (VibraShock pattern). The ESP32 sits in the owner's 3D-printed
enclosure together with the supply, a step-up converter in front of the supply's input, and a USB-C
PD input (D9).
The firmware also builds for the C3, but features are sized for the S3.

---

## 3. Architecture

```
            Web UI (browser)        benchlink hub (Claude, dashboard)     optional: SCPI :5025, MQTT
                 │ WS + REST              │ WSS (benchlink library)              │
┌────────────────┴────────────────────────┴──────────────────────────────────────┴──────────────┐
│ api          one command set for all interfaces (JSON); each source is named (web, benchlink, …)│
├───────────────────────────────────────────────────────────────────────────────────────────────┤
│ engines      charger · sequencer · ramps · constant power · timers/auto-off · sweeps · logger  │
├───────────────────────────────────────────────────────────────────────────────────────────────┤
│ control      ownership (who drives the output) · guard (limits, watchdogs, STOP) · events      │
├───────────────────────────────────────────────────────────────────────────────────────────────┤
│ psu          state cache · poll scheduler · write queue (STOP first) · front-panel detection   │
├───────────────────────────────────────────────────────────────────────────────────────────────┤
│ rd_modbus    Modbus RTU master on UART1 · register map and scaling per model · simulated RD6024 │
└───────────────────────────────────────────────────────────────────────────────────────────────┘
 system: Wi-Fi (VibraShock) · OTA with rollback · NVS config · LittleFS · health/coredump · time
```

Guiding rules:

- **One owner of the bus.** Only the `psu` task talks to the supply. Everything else reads the
  state cache, where every value has a timestamp, and puts writes in the queue. STOP jumps the
  queue.
- **One owner of the output** (as in windtunnel-controller): `manual`, `charger`, `sequence` or
  `remote`. A source that does not own the output gets a clear refusal with the reason. Taking
  over is explicit. STOP always works, from anyone.
- **Every setpoint passes the guard,** whatever its source: the hard limits in NVS (V max, I max,
  P max), the active profile's limits, and slew limits. A refusal becomes a `warning` event. This
  is the benchlink `limits/1` rule.
- **The supply must stay safe on its own.** The RD6024 keeps its last setpoints if the ESP32
  crashes or loses power. So the firmware never relies on itself to turn a dangerous setpoint into
  a safe one. Example: when charging Li-ion, the CV setpoint is always the final 4.20 V/cell,
  never higher "to push". OVP/OCP in the supply (M0) are set just above the setpoints as a second,
  independent layer.
- **Missing data is never 0** (windtunnel D5). Stale values are marked stale in the UI. A charge
  or sequence stops if the supply has not answered for N seconds.
- **Front-panel changes are detected:** setpoints or output state that changed without a write
  from us. In manual mode the UI just follows. In charger or sequence mode it is an abort with an
  alarm, because someone is touching the supply.
- **Pure logic is separate and tested on a PC:** Modbus framing, register scaling, guard, charge
  state machine, sequencer and battery model live in `core/` with no ESP-IDF calls. This is the
  pattern of `lib/franke_core` in can-tool and `src/core` in windtunnel-controller.

### 3.1 Tasks

| Task | Priority | Job |
|---|---|---|
| `psu` | high | Poll scheduler, write queue, state cache, connection supervision |
| `control` | high | Guard, ownership, watchdogs, engines' ticks (1–5 Hz), STOP handling |
| `safety` | highest | Physical STOP button, latched STOP, loss-of-supply-link reaction |
| `httpd` + `ws_push` | normal | Web UI, WebSocket push in batches (VibraShock pattern) |
| `benchlink` | normal | `bl.loop()`, TLS needs an 8 KB stack |
| `logger` + `sd_writer` | low | Recording to SD or LittleFS, history buckets |
| `main` | low | Wi-Fi state machine, OTA confirm, health, LED |

---

## 4. Supply control (Riden software parity)

### 4.1 Features

| Area | What |
|---|---|
| Output | V set, I set, output on/off; CV/CC/OFF mode; protection state with reset |
| Protection | OVP and OCP (the supply's own, in M0), plus the firmware's hard limits (V, I, P) |
| Presets | Read and write M1–M9 and recall them. Named presets are kept in NVS (the supply only stores numbers). |
| Readings | V, I, P, V in, internal and external temperature, Ah, Wh, battery mode and voltage |
| Settings | Backlight, buzzer, language, boot power state, take ok / take out, logo, update rate, max power, temperature unit, the battery charger's cut-off current and temperature, display style (registers from `scan-diff`) |
| Clock | The supply's clock set from NTP or the browser, automatically |
| Info | Model, serial, firmware, calibration values (read, with a backup to a file) |
| Calibration | The Riden software can fine-tune calibration (zero and scale). Later: an expert page, admin PIN, dashboard only (never Claude or benchlink), always with a backup and a one-click restore. Until then read only. |
| Curves | Live chart with zoom; export as CSV and PNG (the Riden software exports to picture and Excel) |
| List mode | The Riden software's 200 steps × 1–9999 s is covered by sequences (section 5) |
| Available power | Maximum output from V in and the RD6024's rating, shown next to the setpoints |

### 4.2 Poll scheduler (the budget matters)

The supply answers about 9 requests per second, whatever their length (measured in phase 0; D21):

- **One long read** of registers 4–41 every cycle: temperatures, setpoints, measurements, V in,
  protection, CV/CC, output, battery voltage, probe temperature, Ah and Wh in one transaction, 8 to 9
  times a second.
- **Slow groups**, one per second in rotation: clock, settings, presets. Each is fresh every 3 s.
- **A supply that does not answer the long read** but does answer short ones gets registers 8–18 at
  5 Hz and the other groups one per cycle in rotation.
- **Writes** go between reads, ahead of slow groups. STOP is first. Repeated writes of the same
  register are merged, so a slider sends only its last value.
- **Adaptive:** a timeout or CRC error lowers the rate and raises a counter shown under *System*.
- **Local mode:** the keypad is locked while the controller talks (manual). **Local control** (a button in
  the UI and a long press on the ESP32 button) stops all traffic, so the front panel unlocks
  within 3 s. The UI then shows "Local: front panel in use" with the last values greyed out.
  **Remote** resumes and reads everything fresh, so front-panel changes are picked up.
  - Local is refused while a charge or sequence owns the output, because it would be
    unsupervised. Stop it first.
  - Optional automatic Local after N minutes without a browser, benchlink or engine (default
    off).
- **Several supplies, later:** RS485 allows up to 32 supplies on one bus. The `psu` layer is one
  instance per address, so a second supply is configuration, not a rewrite.

### 4.3 Input power budget (D10)

The enclosure feeds the RD6024 through a **step-up converter** from any input, e.g. a **USB-C PD
source** (up to 100 W, or 240 W with EPR) or a laptop or bench supply. If the output asks for
more than the source can give, the source shuts down, and with it the supply and the ESP32. So
the output power is limited to what the input can deliver:

```
P_out max = min( P_source × η_boost × η_supply × margin ,  P_supply rating (1440 W) )
```

- **Efficiencies:**
  - One setting holds the product, "usable at the output": 75 % = 0.92 × 0.90 × 0.9 (D23).
  - Later the firmware can learn it: V in × I in is not measured, but P out and the source's limit are,
    and a trip shows where the edge is.
- **Where the limit is applied, twice, independently:**
  - the supply's own **Max Power** setting (register from `scan-diff`), which lowers the current
    setpoint by itself (voltage priority);
  - the firmware's guard, which refuses setpoints whose V × I is above the budget, as a warning
    event.
- **Where `P_source` comes from, an "input source" with a driver per kind:**
  - **manual:** a number in Settings, e.g. "65 W charger";
  - **USB-C PD controller** (built in since 0.1.6, not yet tried on hardware): a sink controller on the I²C expansion bus reports the
    negotiated contract (voltage × current; PPS/AVS ranges), and the budget follows it. When the
    contract changes (cable unplugged, a different charger) the budget changes at once, and a
    lower budget lowers the setpoints before the source can trip. The firmware knows the HUSB238,
    STUSB4500 and AP33772S and finds out which one is there.
  - **none:** the supply's rating.
- **Early warning (not built: needs the converter's normal voltage, so the hardware):** V in (register 14) is the step-up's output. If it sags, the source or the
  converter is at its limit. The guard lowers the current and raises an event before the source
  cuts out.
- **After an outage:** a source that dropped out restarts the ESP32 too. The boot shows "power
  was lost". A charge session resumes only under the rules of section 6.3.
- Shown in the UI next to the setpoints: "available: 58 W of 65 W (USB-C PD 20 V 3.25 A)".

---

## 5. Beyond the front panel

| Feature | Description | Runs in |
|---|---|---|
| Ramps / soft start | V or I to a target at a set rate; also used by every setpoint change with a slew limit | control |
| Timed output | On for hh:mm:ss, then off | engines |
| Auto-off conditions | Off when I < x for t, Ah > x, Wh > x, V > x, temperature > x, or at a time | engines |
| Constant power (software) | Adjusts V (or I) to hold P; a slow loop at 2–5 Hz, enough for heaters, lamps and Peltier elements | engines |
| Sequences / list mode | Steps: set, ramp, hold, wait until, repeat, `abort_if`; editor in the UI; benchlink `sequencer/1` | engines |
| Sweeps | Step V or I, settle, measure, then plot and CSV: I-V curves of LEDs, diodes, motors, zener checks, "lowest voltage at which it starts" | engines |
| Recording | Every channel into a ring buffer in RAM (full rate, last ~30 min) and min/max/mean buckets on LittleFS (days); named recordings; CSV export with the windtunnel export choices. With an SD card (optional, section 9.2): full-rate logs for weeks, and charge sessions kept forever. | logger |
| Events | Protection trips, limit refusals, front-panel changes, link loss, charge phases; shown as toasts, in a log, and sent to benchlink | control |
| Notifications | Browser notification; optional ntfy/MQTT/benchlink alarm for "charge done" or "protection tripped" | later |

---

## 6. Battery charging

### 6.1 Concept

- **Battery library.** A battery has a name, chemistry, number of cells in series, capacity (Ah),
  maximum charge current (C-rate), temperature probe yes/no, and notes. Each one has a history of
  charge sessions: date, Ah and Wh in, duration, start and end voltage, internal resistance,
  result.
- **Profiles per chemistry.** Defaults are built in and can be edited, copied, or replaced by a
  custom profile. They are stored as JSON on LittleFS.
- **Charge session = a state machine** in `core/` that the control task ticks at 1–2 Hz. It is
  tested on a PC against a battery model.

### 6.2 Default profiles (per cell; all can be edited, with the guard clamping them)

| Chemistry | Method | Charge voltage | Termination | Extra stages |
|---|---|---|---|---|
| Li-ion / LiPo (NMC, LCO) | CC/CV | 4.20 V (4.10 "long life", 4.35 HV-LiPo) | I < C/20 (adjustable C/10–C/50), plus timer | Precharge at C/10 below 3.0 V; storage 3.80 V (charge only) |
| LiFePO4 | CC/CV | 3.60 V (3.45 "long life") | I < C/20 or timer | Precharge below 2.5 V; no float |
| LTO | CC/CV | 2.70–2.80 V | I < C/20 | |
| Lead-acid flooded | Bulk → absorption → float | 2.40–2.45 V, float 2.25 V | Absorption ends at I < C/50 or a time | Equalize 2.55 V (manual only, flooded only); temperature compensation −3 mV/°C/cell |
| Lead AGM | same | 2.40–2.45 V, float 2.25–2.30 V | same | temperature compensation |
| Lead gel | same | 2.35–2.40 V, float 2.25 V | same | temperature compensation |
| NiMH / NiCd | CC with a voltage cap | cap 1.60 V | −ΔV (NiMH 3–5 mV/cell, NiCd 10–20 mV/cell) or zero-ΔV plateau, dT/dt (1 °C/min, with the probe), timer, capacity limit | Top-off at C/10; trickle optional |
| Custom | CC/CV or a stage list | anything within the hard limits | any of the above | |

**All standard chemistries (D5).** Profiles are data files (JSON, one per profile, built into the
firmware and editable in the UI), not code. The charger implements a small set of methods, and
each profile is parameters for one of them:
- CC/CV
- CC/CV with precharge
- bulk/absorption/float with temperature compensation
- CC with −ΔV/dT-dt termination
- a free stage list

| Family | Profiles |
|---|---|
| Lithium-ion | NMC/NCA/LCO 4.20 V (and 4.10 long life), LiHV 4.35 V and 4.40 V, LMO 4.20 V, LiFePO4 3.60/3.65 V (and 3.45 long life), LTO 2.80 V; storage variants (3.80 V/cell, LFP 3.30 V) |
| Sodium-ion | Na-ion 4.0 V (per datasheet, editable) |
| Lead-acid | Flooded, calcium (Ca/Ca), AGM, spiral AGM, gel, deep cycle; each with float, temperature compensation, and equalize only where allowed |
| Nickel | NiMH, NiCd (−ΔV, dT/dt, timer); NiZn (CC/CV 1.90 V/cell) |
| Other | Supercapacitor / EDLC (CC/CV to the rated voltage, end by current); custom |

Every value is from a datasheet or a manufacturer's guide, with the source written in the file.
The guard clamps every profile to the hard limits.

**Built in now:** 23 profiles in [`profiles/`](../profiles), listed in
[`docs/spec/charging.md`](spec/charging.md#reference-profiles). Most values were read from
datasheet excerpts, not the full documents; each file lists in `notes` what is still to verify.

### 6.3 Charge state machine

```
Check ──► Precharge ──► CC (bulk) ──► CV (absorption) ──► Done / Float / Storage
  │           │             │               │
  └───────────┴─────────────┴───────────────┴──► Abort (output off, reason, event)
```

- **Terminal:** batteries without a BMS go on the **green battery terminal** (battery detection,
  and the supply's own cut-off). Packs with a BMS go on the **red output terminal** (manual).
  The UI asks which one and shows a picture.
- **The supply's own cut-off as an independent backstop:** on the battery terminal, the
  controller sets the supply's cut-off current to the profile's termination current and the
  cut-off temperature to the profile's maximum (registers from `scan-diff`). If the ESP32 fails,
  the supply still ends a CC/CV charge by itself. The supply's **Max Power** is set to the
  session's power limit as well.
- **Check** (output off): read the battery voltage through battery mode (verify how registers
  32/33 behave). It must fit the battery's chemistry and cell count. Example: a "4S Li-ion" at
  11.2 V is fine, at 7.4 V or 16.9 V it is refused. A deeply discharged battery leads to
  precharge, or to a refusal below a floor. The plausible cell counts for the measured voltage are
  shown, and nothing is guessed silently.
- **Abort conditions,** every one on its own: over-voltage on the terminals, current above the
  setpoint, temperature above the profile limit (probe), dT/dt, maximum time, maximum Ah (e.g.
  120 % of capacity), voltage drop (battery removed), lost link to the supply, front-panel change,
  STOP, and the supply's own protection trip.
- **Restart after an ESP32 reboot (D12):** the session state is kept in NVS. When the reboot was
  short (at most 10 min, by the wall clock) and everything still fits, the session continues where
  it was (the supply kept the safe setpoints anyway). Otherwise the output goes off and an alarm
  is raised. The rules are in [`docs/spec/charging.md`](spec/charging.md).
- **Measurement limits of the RD6024:** current ±(0.5 % + 50 mA) with 10 mA steps. A termination
  current below about 150 mA is not reliable.
  - The charger raises the termination current to a reliable value, adds a timer and a
    voltage-plateau criterion, and says so.
  - Small cells (below about 3 Ah) get a note that a smaller supply (RD6006, 1 mA steps) suits
    them better.
  - Batteries whose voltage can exceed 60 V are refused (manual: it damages the supply).
- **NiMH/NiCd is the exception to "safe on its own":** constant current does not stop by itself.
  Mitigation: the voltage cap, the supply's own OCP and OVP, timers, and a default rate. Fast
  charging (above C/10) requires the temperature probe, and no profile can raise that threshold
  (D13). A fast charge also needs an end the supply can see (−ΔV above two voltage steps, dT/dt
  or zero-ΔV). This is stated in the UI.

### 6.4 The "smart" part

- **Internal resistance:** a short current step during CC (e.g. 100 % → 50 % for 2 s),
  R = ΔV/ΔI, at the start and every N minutes. Stored per session, so a rising trend shows ageing.
- **State of charge and time remaining:** from the resting voltage before the start (OCV curve
  per chemistry), the charge in Ah, and the CC/CV phase. Shown as an estimate.
- **"Finish by":** choose an end time instead of a current; the charger works out the current,
  within the profile's C-rate.
- **Scheduled start**, for example on cheap night-time electricity.
- **Maintenance mode:** lead-acid float with a periodic check; Li storage top-up when the voltage
  falls below a threshold.
- **History and comparison:** charge curves of earlier sessions of the same battery overlaid.
- **Packs:** for multi-cell Li packs the UI requires "has a BMS / balanced charger" to be
  confirmed, unless the **balance input** (section 9.3) is connected. Then the charger sees every
  cell:
  - it stops when any cell reaches its maximum voltage, not only when the pack does;
  - it reports imbalance (the spread between cells) per session and over time;
  - it refuses to start with a cell below its floor.

### 6.5 Hardware for charging

- A fuse in the battery line, always.
- Back-feed: the green battery terminal probably has a diode (to confirm in phase 0, part C). On
  the red terminal, depending on the measurement, an ideal diode or a relay, so a battery cannot
  discharge into the switched-off supply.
- The RD6024's external temperature probe (NTC 10 kΩ B3950, ±3 °C) on the battery (registers
  34–35); optionally a DS18B20 on the ESP32 as a second, more accurate probe.

---

## 7. Web interface

The lessons come from **VibraShock** (connection behaviour, ESP32 server limits, look, how files
are shown) and **windtunnel-controller** (React app, chart, dialogs, value input, export, help).
Neither is copied as a whole.

### 7.1 Technology (D2)

| Choice | From | Reason |
|---|---|---|
| **React + TypeScript + Vite**, state in zustand | windtunnel-controller | A large UI (charger, profiles, sequences, sweeps, files, help) needs types and modules. The dev server shows the UI on the PC with instant reload, with no flash per change. Components carry over from windtunnel: `TimeChart.ts`, dialogs, keypad, `ExportDialog`, `LogBox`, help pages. |
| Built into the firmware image: a PlatformIO pre-build script runs `npm ci && npm run build` when `web/` has changed, gzips the output and makes C arrays | can-tool `embed_web.py`, VibraShock `gen_html_c.py` | One OTA image updates both the firmware and the UI. Node is needed for the firmware build. Without it, the script stops with a clear message. |
| Served for speed: file names with a content hash and `Cache-Control: immutable`, `index.html` `no-store`, gzip sent as is, the large screens loaded only when opened (code splitting) | new | After the first visit the page loads from the browser cache, and only `index.html` and the API come from the ESP32. A UI hash in `/api/status` makes the page reload after an update. |
| One server-push WebSocket `/ws`: a `snapshot` on connect, then `state`, `samples` (only for channels a client subscribed to) and `event`. Commands go over REST, and errors are plain sentences. `/api/status` stays as a 1 s heartbeat. | VibraShock + windtunnel | The connection dot follows the heartbeat ("offline" after 3.5 s), so one WebSocket hiccup does not make it flap. After a reconnect the client fetches the samples it missed, so the chart has no holes. The chart redraws on `requestAnimationFrame`, not per message. Sends go through `httpd_queue_work`, at most 8 in flight. |
| Chart: windtunnel's `TimeChart.ts` (canvas) | windtunnel + VibraShock | Live follow, pan/zoom, min/max per pixel column, axes grouped by unit, markers, history buckets from REST; VibraShock's fullscreen overlay, which also works on iOS |
| httpd: `max_open_sockets` 7, LRU purge, header and URI limits 2048, `max_uri_handlers` raised as needed | VibraShock | Known pitfalls: blank pages with modern browser headers; endpoints that silently 404 above the handler cap |
| API types in one place, shared by the UI and its tests; a mock API for UI tests | windtunnel | |
| Tests: Vitest for UI logic; Playwright checks every screen from 360×740 to 2560×1440, in light and dark | windtunnel D20 | |
| `npm run dev` proxies `/api` and `/ws` to an ESP32 running the simulated supply, or to the real one | new | A board with no power supply attached is enough to work on the UI |

### 7.2 Look and screens

The shell combines both projects:
- **Look:** VibraShock's dark palette (GitHub-dark style) as the default, plus a light theme for
  bright benches (windtunnel: `prefers-color-scheme` and an override). Fixed colours per quantity
  (V, I, P, temperature). Tabular numbers. Cards with a header strip, key/value rows, and
  `ok`/`warn`/`bad`/`live` pills.
- **Status bar, always visible:**
  - brand and live/offline dot
  - Wi-Fi bars and SSID, and the UTC clock
  - supply link (OK / stale / lost), output state and CV/CC
  - charger phase when a charge is running
  - SD state with a Remount button
  - a big red **STOP**
- **Navigation:** top tabs on a desktop, a bottom tab bar below 760 px.
- **Settings** has a sub-navigation.
- **Rule** (VibraShock README): one-time and diagnostic cards go into Settings, so the main
  screens stay uncluttered.
- **Details:** toasts, the ⋯ quick-action menu, modal detail sheets, `confirm()` before anything
  destructive, `prefers-reduced-motion`.

| Tab | Content |
|---|---|
| **Control** | Large V/I/P readouts with CV/CC/OFF; setpoints as a slider plus ±step plus a keypad (windtunnel D38); output switch; OVP/OCP; preset buttons; live chart below |
| **Battery** | Library, start a charge (battery → profile → check → start), running session with phase, curves, time remaining, SoC and IR; history per battery |
| **Automation** | Ramps, timers, auto-off conditions, constant power, sequences (editor plus progress), sweeps (plot plus CSV) |
| **Files** | Recordings and charge sessions "as objects, not raw files" (VibraShock): name, cover curve, `clean ✓` / `⚠ gaps` badges, parts grouped, rename, delete, download, CSV |
| **Settings** › Supply | RD6024 settings, presets M1–M9, clock, info, calibration (read only), Modbus statistics |
| **Settings** › Profiles | Edit, copy and create charge profiles, with the limits visible |
| **Settings** › Limits | Hard limits (admin PIN) |
| **Settings** › Wi-Fi | VibraShock Wi-Fi card: saved networks, scan, enterprise |
| **Settings** › Benchlink | Hub address, device ID, key, connection state, what happens when the connection is lost |
| **Settings** › Device & firmware | Version, "Running from <partition>", OTA upload and "Check for updates", health (reset reason, coredump, heap), configuration backup and restore |

Help pages per screen as in windtunnel-controller (D66), as a "?" button that opens a sheet.

### 7.3 Connection and access

- **Wi-Fi:** VibraShock's `wifi_manager` is taken over almost unchanged.
  - The access point is always on: `RD6024-XXXXXX`, http://192.168.4.1.
  - Up to 8 saved networks (personal and enterprise), tried last-connected-first.
  - One reconnect task, which never gives up. Its backoff grows while the device is in use.
  - Disconnect reasons in plain words.
  - TX power is lowered only after brownouts.
- **mDNS:** `rd6024-xxxxxx.local` and a shared `rd6024.local` that can be turned off.
- **Time:** SNTP, with the browser's clock as a fallback. The supply's clock follows.
- **Admin PIN** (windtunnel D37/D48) for limits, Wi-Fi, OTA and configuration. Reading and normal
  control need no PIN. It can be switched off, and is off on a new controller (D17).
- **Optional login** for the whole UI (HTTP Basic), with a default-credential warning (can-tool).

---

## 8. Integrations

### 8.1 benchlink (first)

- The full design is in `docs/spec/benchlink.md`; what follows is the outline.
- The benchlink library (`firmware/benchlink`) as an ESP-IDF component, through the component manager
  (`src/idf_component.yml`), pinned to a version of benchlink (D24).
- The manifest follows the `sim_psu` driver and `docs/traits/README.md`: `kind: power_supply`,
  traits `power_output/1`, `limits/1`, `telemetry/1`, `sequencer/1`.
- Additional actions:
  - `get_battery_list`, `start_charge` (explicit), `get_charge_status`, `stop_charge`
  - `run_sweep` (deferred answer)
  - `recall_preset`, `get_supply_info`
- Access levels:
  - `set_limits`: explicit
  - `reset_protection`, `release_stop`: explicit, each an action of its own (owner, 2026-12-22)
  - calibration: none
- Telemetry `out1.v/i/p/on/v_set/i_set`, plus `in.v`, `temp.int`, `temp.ext`, `bat.ah`, `bat.wh`.
- Events: `setpoint_refused`, `limits_changed`, `protection_tripped`, `charge_phase`,
  `charge_done`, `charge_aborted`, `front_panel_change`.
- `onEmergencyStop`: output off and every engine aborted. `onConnectionLost`: configurable; the
  default is to keep running, because the local UI and the charger have their own watchdogs.
- Hub URL, device ID and key in NVS, set under Settings › Benchlink (no recompile).
- **Changes to the library go into the benchlink repository (D4).** Examples are the Limits module,
  the `PowerOutput` trait helper and `sequencer/1`, which benchlink already plans. Other projects
  get them too, and this repository keeps no fork.
  - It is one library: the same source is both an ESP-IDF component and an Arduino library. This
    project uses it as an ESP-IDF component, pinned to a version of benchlink (D24).
  - Each change is a pull request in benchlink. Then the pinned version moves forward.
  - Writing to benchlink from here needs the owner's OK and repository access when the first
    change comes up.

### 8.2 Optional, later

| What | Why |
|---|---|
| SCPI over TCP (port 5025, `*IDN?`, `VOLT`, `CURR`, `OUTP`, `MEAS:…?`) | Lab software, lxi-tools, Python scripts. The command set of riden-dongle is a model. |
| Modbus TCP bridge | So the original Riden PC software still works. It shares the poll budget, so it is only allowed when no engine owns the output. |
| Debug bridge: raw Modbus RTU frames over TCP | `rd_probe.py --port socket://rd6024.local:<port>` measures through the ESP32 over Wi-Fi. Off by default, admin PIN, and only when no engine owns the output. |
| MQTT / Home Assistant discovery | Charge status at home |

---

## 9. Repository, build, release

Build and release follow **VibraShock**: PlatformIO pinned to `espressif32@6.7.0` (ESP-IDF 5.2.1,
the same as can-tool), on Windows with PowerShell. Releases are built and published by CI (D18).

```
rd6024-controller/
├── platformio.ini            espidf, pinned platform; envs: esp32s3 (main), esp32c3 · native (tests)
├── CMakeLists.txt
├── partitions_ota.csv        nvs · otadata · phy_init · ota_0 · ota_1 · littlefs · coredump
├── sdkconfig.defaults(.<chip>)  every block with a comment why
├── src/
│   ├── version.h             FIRMWARE_NAME / FIRMWARE_VERSION (manual semver, single source)
│   ├── ota_token.h           per-project OTA token ("RDC1-…")
│   ├── core/                 pure C++: modbus, regmap, guard, charger, profiles, sequencer, battery model
│   ├── app/                  psu, control, engines, api, web, logger, recorder (SD), wifi_manager, ota, ota_cloud, led, store, health
│   └── main.c(pp)
├── web/                      React + TypeScript + Vite app (package.json, src/, tests)
├── test/                     Unity tests of core/ on the PC (pio test -e native)
├── tools/                    embed_web.py (pre-build: npm build → gzip → C arrays) · rd_probe.py (phase 0) · rd_sim.py (Modbus RTU simulator on a serial port)
├── pkg_firmware.py           copies the image to dist/rd6024-controller-v<ver>.bin
├── provisioning/             make_image.py (full-flash image) · flasher.pyw (Tkinter, esptool)
├── CHANGELOG.md · ARCHITECTURE.md · RELEASING.md · CLAUDE.md
└── docs/                     PLAN.md · decisions.md · status.md · hardware/rd6024.md · help/
```

### 9.1 OTA (VibraShock, nearly as is)

- **Partitions (8 MB):**
  - `nvs` at 0x9000. It never moves again (VibraShock rule).
  - `ota_0` and `ota_1`, 3 MB each.
  - `littlefs`, about 1.8 MB, for profiles, the battery library and sessions.
  - `coredump`, 64 KB.
  - 16 MB flash: the same layout with a larger `littlefs`.
- **The OTA core does not care where the image comes from:** `ota_begin`/`write`/`end`, and the
  reboot 1.5 s after the answer.
  - The **project token** check rejects images of other projects ("not an RD6024 controller
    build"). This is obscurity, not Secure Boot, and is documented as such.
  - `esp_ota_end` checks the image (magic, segments, SHA-256).
- **Refused while a charge or sequence owns the output:** stop it first. The supply would keep its
  safe setpoints anyway, but the session's watchdog would be gone for the reboot.
- **Upload:** Settings › Device & firmware, by choose or drop, with a progress bar. Then
  `waitForReboot()` polls `/api/status` and reloads the page.
- **Pull:** "Check for updates" → "Install vX".
  - The repository is public, so the device can read GitHub Releases directly (`releases/latest`
    and the asset). No Worker in front is needed, unlike VibraShock's private repository.
  - TLS with the CA bundle. The whole download is retried 3×.
- **Rollback:**
  - `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`, with `ota_mark_valid()` as the last line of
    `app_main`. Every init before it warns and continues on missing hardware.
  - **A supply that is not connected or does not answer must never roll back an update.** It is
    shown as "supply not found" instead.
- **Releases:**
  - Every pull request that changes the firmware raises `FIRMWARE_VERSION`; CI checks it.
  - After the merge CI publishes that version as a pre-release (`tools/release.py`), with its
    CHANGELOG section as the notes. The device offers pre-releases only when that is switched on (D19).
  - The owner tests it on the board and turns it into a full release: the same file, no new build.
- **First flash:** a full-flash image plus `flasher.pyw` (or esptool-js in the browser). After that
  only OTA.
- **Safe boot:** the output state is not touched at boot, so a reboot never switches a running
  supply on or off. Heap is printed at each boot stage.

### 9.2 SD card (optional, VibraShock recorder)

The firmware runs without a card. When one is present, the logger writes to it. Otherwise it writes
to LittleFS, with a smaller history.

- **Interface:** SDMMC 4-bit on free GPIOs of the S3, or SPI for a simple breakout. The pins go
  in `pins.h` (D1). Card-detect, if present, is polled every 200 ms, with debounce and remount,
  plus a Remount button.
- **Layout (D16):** the same recordings as on the flash ([`docs/spec/recording.md`](spec/recording.md)),
  in `/sdcard/rd/rec/r<n>/`: `info.json`, the part files `p<k>.rec` and `marks.bin`, in the format
  of [`docs/spec/recording-format.md`](spec/recording-format.md).
  - charge sessions in `/sdcard/rd/charge/`
  - a `FORMAT.md` on the card (that page), kept in step with the firmware (VibraShock rule), and
    `tools/rec2csv.py` to turn a part into CSV on a PC
- **Writing:**
  - One writer task owns the files. Other tasks append whole lines to a PSRAM ring.
  - fsync every 5 s; `.log` and `.mark` at once.
  - Rotation below the FAT32 limit.
  - A full card is a clean stop with a notice, not an error.
  - Dropped lines are counted and shown, never silent.
- **Data rate:** about 5 readings/s (the poll rate) is small. The binary format (D16) is not
  for speed: it keeps the flash and the card in one format with one reader, a CRC per record,
  and minimum/maximum/mean per time step.
- **Download:** an async worker streams one file at a time and rejects paths with `..`.

### 9.3 Expansions (D11)

Hardware that may be added later lives behind one rule: **optional, detected at boot, and never
blocking.** A missing module warns and continues, so OTA rollback is never triggered by it. Each
module is a driver in `app/expansions/` with a capability flag. The UI shows only what is
present, and benchlink lists only the actions that exist.

| Module | Bus | What it adds |
|---|---|---|
| SD card | SDMMC or SPI | long recordings, charge sessions (section 9.2) |
| USB-C PD sink controller | I²C | input power budget from the negotiated contract (section 4.3) |
| Balance input | I²C (a cell-monitor chip, e.g. TI BQ769x2 or ADI LTC681x families, chosen with the hardware) | voltage of every cell up to the 60 V of the supply; per-cell charge limits and imbalance (section 6.4) |
| Extra temperature sensors | 1-Wire (DS18B20) or I²C | battery and enclosure temperatures beyond the supply's one probe |
| Battery relay or ideal diode control | GPIO | disconnects the battery when idle or on STOP (section 6.5) |
| Enclosure fan | GPIO/PWM | cooling by the supply's temperature and the output power |

The data model already has room for them: telemetry channels such as `cell3.v` or `temp.batt`,
and charger inputs such as per-cell voltages, are optional. This way a module adds data without
changing the core.

### 9.4 Simulated RD6024 and tests

- **Simulated supply:** the RD6024 at register level, with a resistive load or a battery model.
  It runs in the firmware (a runtime switch) and in the `core/` tests. The UI, benchlink and the
  charger can be built and tested before the wiring exists, as `sim_psu` was for benchlink.
- **Logic without a board:** Unity tests of `core/` on the PC, and Vitest and Playwright for the UI
  against a mock API.
- **Done means built:** every change is built before it is reported done.

---

## 10. Phases

| Phase | Content | Done when |
|---|---|---|
| 0. Hardware check | Section 2.3 with a USB-TTL adapter and `tools/rd_probe.py`; header pinout; ESP32 board chosen | `docs/hardware/rd6024.md` written; poll budget known |
| 1. Skeleton | PlatformIO/ESP-IDF project with VibraShock's Wi-Fi, OTA, release script and UI shell taken over; NVS, health, simulated RD6024 | UI shows simulated values on a phone; OTA works |
| 2. Supply control | Modbus driver, poll scheduler, guard and limits, Control and Supply screens, live chart, presets, settings, clock | Everything the Riden software does, on the real supply |
| 3. benchlink (after 4–6, D14) | Manifest, traits, telemetry, events, STOP, NVS provisioning | Passes `benchlink-agent conform`; controllable from the dashboard and by Claude |
| 4. Automation and recording | Ramps, timers, auto-off, constant power, sequences, recordings, CSV | |
| 5. Battery charging | Library, profiles, state machine, IR, SoC, history; first in simulation, then on real batteries under supervision | One Li-ion, one LiFePO4 and one lead-acid charge recorded and checked |
| 6. Extras | Sweeps/I-V, SCPI, Modbus TCP, MQTT, notifications, help pages complete | |

---

### Status

| Phase | Status |
|---|---|
| 0 | Done for the owner's RD6024 (firmware 1.40): speed, block sizes, writes, keypad lock, and which settings have no register (`docs/hardware/rd6024.md`). Open: the 5 V pin of the module connector under load. |
| 1 | Done: core (tested on the PC), web UI (tested against a mock), firmware. Runs on the owner's ESP32-S3 N16R8 with the real supply since 2026-12-21. |
| 2 | Done: Control and Supply screens, live chart, presets, settings, limits. TTL over the module connector, about 9 requests a second (D21). |
| 3 | The controller's side is built (`docs/spec/benchlink.md`): 46 actions with STOP, live values, events, the settings page, and the rule for a lost connection; tested on the PC with Benchlink's own test tool against a simulated supply, and on the board with a real hub and the real supply with nothing connected (2026-12-23). The changes in benchlink itself are handed over (angeeinstein/benchlink#85); what depends on them follows. |
| 4 | Automation built in the core and tested in simulation (programs with ramps, holds, conditions, repeats and measurements; sweeps; constant power; auto-off), sharing the charger's session safety; spec in `docs/spec/automation.md`. In the firmware (runs, program library, auto-off re-armed after a reboot, D15) and the web UI (Automation screen), tested against the simulated supply and the mock. On the real supply: a voltage sweep with 51 points. Recording in the firmware: named recordings in `/data/rec/` (by hand, with a charge or a run; continued after a restart as a new part), the long history in `/data/hist/` (one file per flash block), markers from the event stream, the CSV export and the chart data (`docs/spec/recording.md`); the recorder's lifecycle tested on the PC with an in-memory file layer (`test_host/test_rec_session.cpp`), the rest built only. |
| 5 | Charge engine built in the core and tested in simulation against a battery model: profiles as JSON (`profiles/`, format in `docs/spec/charging.md`), pre-check, every phase and abort, backstop, IR, SoC, "finish by", resume after a reboot. In the firmware (supply task, battery library and session history on LittleFS, resume from NVS, simulated battery load) and the web UI (Battery screen), tested against the simulated supply and the mock. Never run on a real battery. The supply's Max Power and battery cut-off have no register: they are set on the supply. |
| 6 | Instrument interfaces built (`docs/spec/instruments.md`): SCPI (raw socket and VXI-11), Modbus TCP and the RTU bridge; the protocols in the core, tested on the PC against a fake supply; the server task, settings and API in the firmware. MQTT with Home Assistant discovery and notifications (ntfy, webhook) likewise (`docs/spec/mqtt-notify.md`). Not yet used with real instrument software, a broker or ntfy; open: the Riden PC software through the bridge. Sweeps/I-V are in phase 4. |

## 11. Decisions so far

| # | Date | Decision | Reason |
|---|---|---|---|
| D0 | 2026-12-18 | Good rather than easy: no compromises on functionality or performance for a simpler build | Owner |
| D1 | 2026-12-18 | A plain ESP32-S3 board (8–16 MB flash, PSRAM) in its own case outside the supply, not the VibraShock board | Owner's choice. The VibraShock patterns (LED, recorder, OTA, Wi-Fi) are taken as code, not as hardware. |
| D2 | 2026-12-18 | Web UI with npm: React + TypeScript + Vite, built and embedded in the firmware image | Owner. A large UI needs types, modules and a dev server; components can come from windtunnel-controller. Node becomes part of the firmware build. |
| D3 | 2026-12-18 | The whole RD60xx family and every firmware version: model from register 0, scaling from a model table, capabilities detected, quirks in a table | Owner: not only for one unit |
| D4 | 2026-12-18 | benchlink: use the library; changes are made in the benchlink repository, not here | Owner: cleaner, and other projects benefit |
| D5 | 2026-12-18 | Charge profiles for all standard chemistries, as data files on a few charge methods | Owner |
| D6 | 2026-12-18 | Phase 0 on a PC (Python, USB-TTL adapter); the firmware later gets a debug bridge so the same script runs over Wi-Fi | Fastest start, and no firmware needed; measures the supply, not our code |
| D7 | 2026-12-18 | A transport layer under the Modbus master: header in TTL mode (goal), header in RS485 mode, USB host on the supply's micro USB, or the Wi-Fi module protocol; phase 0 decides | The manual says TTL is "not available now", but the owner's menu offers it. Every firmware has USB. |
| D8 | 2026-12-18 | Local mode (no traffic, so the front panel unlocks) and a required physical STOP button on the ESP32 | Manual: the keypad, output button included, is locked during communication |
| D9 | 2026-12-18 | The ESP32-S3 sits in the owner's enclosure on the supply's 8-pin communication module connector, in place of the Wi-Fi module. The firmware does not use USB. | Owner |
| D10 | 2026-12-18 | Input power budget: step-up converter and USB-C PD input, so output power is limited to what the source delivers, in the supply's Max Power and in the guard. A PD controller over I²C comes later. | Owner: the whole unit must not shut down from overload |
| D11 | 2026-12-18 | Expansions (SD card, balance input, PD controller, sensors, relay, fan) are optional modules, detected at boot and never blocking | Owner plans to add hardware later |
| D12 | 2026-12-18 | A charge resumes after a controller reboot only when the gap is known and at most 10 min, the output and setpoints are as the charger left them, the battery voltage is within 5 % of the last reading, and the profile still gives the same plan; otherwise the output goes off with a reason | The supply keeps safe setpoints during a reboot, so a short one should not end a charge; anything that may have changed (another battery, an edited profile, a knob) ends it |
| D13 | 2026-12-18 | Nickel faster than C/10 always needs the temperature probe; the profile format cannot allow more | A constant current does not stop by itself; the review showed a 1 C charge on the timer alone overheating the model battery |
| D14 | 2026-12-20 | The supply's own features (automation, recording, extras) come before the benchlink integration; phase 3 moves after phases 4–6 | Owner: benchlink will probably need changes to expose everything the supply offers, so it is easier to do once those features exist |
| D15 | 2026-12-20 | An armed auto-off (manual mode) is re-armed after a controller reboot, but only when the output is still on with the same setpoints as before; otherwise it is not, and an event says so | Owner: without it a reboot would silently drop "off after 2 h" and leave the output on |
| D16 | 2026-12-20 | Recordings are stored in a compact binary format (fixed-size records with a CRC-16 each; per time step the minimum, maximum and mean), on the flash and later on the SD card alike; CSV is made on download (`/api/recordings/<id>/csv`) and by `tools/rec2csv.py` from the raw files. This replaces the CSV files on the card that section 9.2 first planned. | The flash has 1.8 MB: a value takes 4 bytes instead of about 8 as text, so a recording lasts about twice as long. A fixed record size lets the chart read any time range by arithmetic instead of scanning, and a torn write loses one record, which the CRC finds. One format and one reader for the flash and the card. The cost: a card file does not open in Excel without the export or the tool. |
| D17 | 2026-12-22 | The admin PIN can be switched off under Settings › Device and firmware, and a new controller starts with it off. Switching it on always sets a new PIN (not 1234). A controller that already had a PIN of its own keeps asking for it after the update. Switching it off needs the PIN while it is on. | Owner: on a bench at home the PIN only gets in the way, for example when changing networks. Whoever can reach the controller can already switch the output, so the PIN guards little there; it is for shared networks, where it can be switched on. |
| D18 | 2026-12-22 | CI builds and publishes the releases: a merge to `main` with a new `FIRMWARE_VERSION` becomes a GitHub pre-release once every check has passed. After a test on the board the owner makes it a full release, without a new build. The version has no "-beta" in it. This replaces "releases are built locally", taken over from VibraShock. | Owner. The repository is public, so the build minutes are free, and no build tools or GitHub login are needed to publish. Passing checks do not prove that a version runs on the board (the boot loop and the Wi-Fi crash of 2026-12-22 passed them), so the device is offered only what was tested there, and as exactly the file that was tested. |
| D19 | 2026-12-22 | *Offer pre-releases* in the update settings, off by default: with it, the check and the install take the highest version, pre-release or not. The page names a pre-release as one, an install takes exactly the version shown, and the switch is not in the settings backup. | Owner: testing a version on the board should not need a download and an upload by hand. Off by default, because everyone else should get only tested versions (D18). |
| D20 | 2026-12-22 | One look for every screen (the rules are at the top of `web/src/styles/global.css`): a solid button does something now; a sliding switch is a setting that stays; a selector is one of several, the chosen one with a quiet tint; notes have a tint and an icon and never look like buttons; only STOP is solid red; no coloured edges on panels, no "…" on buttons. The output is a labelled button with a lamp and a line for the state, not a switch. Delete is a red trash can that always asks once. The colours of the quantities are chosen per browser and per theme. | Owner, after a mockup: the coloured edges looked generated, and it was not clear that the old output bar was a button or which way a tap would go. A set of rules keeps later screens the same. The colours are a matter of taste and of eyesight, so they are not in the controller. |
| D21 | 2026-12-22 | The controller reads registers 4–41 in one request instead of the status block (8–18) plus one other group. A supply that does not answer it falls back to the short reads by itself. | Measured on the owner's RD6024: every answer takes about 105 ms, whatever its length (1 to 120 registers), so the length costs nothing and the number of requests is what limits. 8 to 9 readings a second instead of about 5, and temperatures, battery voltage, Ah and Wh with every one of them. |
| D22 | 2026-12-22 | The controller sets the supply's clock by itself, in a time zone it stores: the name, and a rule for daylight saving time that the browser works out. The first browser gives its zone when none is stored. Never while a charge or a run controls the output. | The supply's clock shows local time and knows no zones; without a stored zone it would show UTC. The firmware needs no zone database, and the supply is right after every start without a browser. The clock is never urgent, so it waits until nothing else is queued; when its write fails, the writes queued after it still go out. |
| D23 | 2026-12-22 | The USB-C power delivery input is built in but off: until it is chosen under Settings › Limits, the I²C pins are not touched and no task runs. The controller only reads what the chip agreed on and never asks for a voltage. One percentage (75 %) replaces the three efficiency settings of 4.3. Without an answer from the chip, 15 W are assumed. The I²C bus is driven in software (`core/soft_i2c`). | Owner: have it ready before the hardware exists. Asking for a voltage could destroy a step-up converter whose range is not known; that comes with the choice of the hardware. Three numbers that are only ever multiplied are one setting. The I²C driver of ESP-IDF 5.2.1 keeps its lock after a failed transfer and waits without a limit on a shorted line. |
| D24 | 2026-12-23 | The benchlink library comes through ESP-IDF's component manager, pinned to a version's tag (0.1.7: a commit) in `src/idf_component.yml`, not as a git submodule. | The component manager is already used for two other libraries, a download of the repository as a zip still builds, and nobody has to remember `git submodule update`. The pin is one line, and the PC tests (`test_bench`) read the same one. |
| D25 | 2026-12-23 | Benchlink controls the supply as manual control, like the web UI, MQTT and SCPI, not as an owner of its own (`remote`). | Whoever is at the bench and an AI agent can then both change a setpoint or switch off at any time; a charge or a program still refuses both. Events say who it was. |

These move to `docs/decisions.md` with the first code.

## 12. Open questions for the owner

1. ~~Board~~: decided, a plain ESP32-S3 board (D1). Still open:
   - Is the dongle an original ESP-12F or a newer ESP8684 one? Is it kept as a spare?
2. ~~Firmware version~~: all versions (D3). The owner's supply has 1.40.
3. ~~Web UI stack~~: React + TypeScript + Vite (D2).
4. ~~benchlink library~~: changes go into the benchlink repository (D4).
5. ~~Batteries~~: all standard chemistries (D5).
6. **Working rules:** VibraShock's `CLAUDE.md` rules are the base:
   - build before done
   - CHANGELOG, ARCHITECTURE and README kept current
   - version bumps only on purpose
   - NVS keys and the `nvs` offset never change
   - OTA rollback safety

   On top of them, the branch, pull request and review flow of windtunnel-controller? Then
   `CLAUDE.md` comes with the first code.
