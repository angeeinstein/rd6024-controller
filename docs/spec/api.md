# Device API (firmware ↔ web UI)

The contract between the firmware's web server and the web UI. The firmware implements it, the
UI uses it, and the UI's mock server (`web/mock/`) imitates it for development and tests. Change
it here first, then both sides, in the same pull request.

Conventions:
- JSON everywhere.
- SI units: V, A, W, Ω, °C, Ah, Wh.
- Times: `t_ms` is milliseconds since boot (monotonic); `utc` is ISO 8601 when the clock is set,
  otherwise `null`.
- **Missing data is `null`, never 0.**
- **Errors:** an HTTP 4xx/5xx status with `{"error": "<a plain sentence for a person>"}`, which
  the UI shows as it is:
  - 409 means "not now": owned by someone else, Local mode, STOP latched, model unknown;
  - 422 means the value was refused (limits);
  - 401 means the admin PIN is needed; 429 means too many wrong PINs;
  - 403 means the `X-RD6024` header is missing; 421 means a foreign `Host`;
  - 408 means a request body stalled (the server does not wait for it, so one stalled client
    cannot block the others): the whole body must arrive within 10 s;
  - 400 means a body that is not JSON, or one that nests lists or objects more than 32 levels deep
    (the parser would run out of stack);
  - after a refused body (400, 408, 413) the server closes the connection, so it does not have to
    read the rest;
  - 503 means the supply's write queue is full. A request that needs several writes (V and I
    with the output, several settings) has them queued all or none: when the queue has no room
    for all of them, none is queued and nothing changes.
- Every response carries `Cache-Control: no-store`, except hashed static assets.
- **Against requests from other web sites (CSRF):**
  - **The header:** every request that changes something (`POST`, `PUT`, `DELETE` under `/api`)
    must carry the header `X-RD6024: 1`. Without it the answer is 403. A page on another site
    cannot add this header without a CORS preflight, which the device never approves.
  - **The exception** is `POST /api/stop` (and STOP over the WebSocket): STOP must always work.
  - **DNS rebinding:** the `Host` header must be an IP address, a `*.local` name, or the
    device's own hostname. Anything else gets 421.

## Static files

| Path | What |
|---|---|
| `/` and `/index.html` | the app; `no-store` |
| `/assets/<name>.<hash>.<ext>` | JS, CSS and fonts, gzipped as built, `Cache-Control: public, max-age=31536000, immutable` |
| any other path not under `/api` or `/ws` | `index.html` (client-side routes) |

## Heartbeat: `GET /api/status`

The UI polls this every 1 s. The connection dot follows it: "offline" after 3.5 s without a
successful answer (VibraShock). It is small and complete enough to draw the status bar.

```json
{
  "t_ms": 123456, "utc": "2026-12-18T10:00:00Z", "uptime_s": 123,
  "zone": {"name": "Europe/Vienna", "tz": "STD-1DST,M3.5.0,M10.5.0/3"},
  "fw": {"version": "0.1.0", "ui_hash": "a1b2c3d4e5f6"},
  "wifi": {"sta": {"connected": true, "ssid": "home", "rssi": -61, "ip": "192.168.1.50"},
           "ap": {"ssid": "RD6024-1A2B3C", "ip": "192.168.4.1", "clients": 0}},
  "psu": {"link": "ok", "model": "RD6024", "firmware": "1.36", "sim": false},
  "out": {"on": false, "mode": "OFF", "v_set": 5.0, "i_set": 1.0, "v": 0.0, "i": 0.0, "p": 0.0},
  "owner": "manual",
  "stop_latched": false,
  "local": false,
  "admin": false,
  "security": {"pin_required": false, "default_pin": false, "default_ap_password": true},
  "sd": null,
  "heap": {"internal_free": 123456, "psram_free": 7654321}
}
```

`security` lists defaults still in use. The UI shows a warning until they are changed (can-tool).

| Field | Values |
|---|---|
| `psu.link` | `ok` (answers), `stale` (no good answer for over 1 s), `lost` (none for over 5 s), `local` (Local mode: no traffic on purpose), `none` (no supply found since boot) |
| `out.mode` | `CV`, `CC`, `OFF`, or `null` when unknown |
| `owner` | `manual`, `charger`, `sequence`, `remote` (reserved; Benchlink works as `manual`, like the web UI) |
| `charge` | see "Battery charging": the running session, or `null` |
| `run`, `auto_off` | see "Automation": the running program or constant power, or `null`; the auto-off watcher |
| `remote` | see "Instrument interfaces": `{"clients": 1}` |
| `mqtt` | see "MQTT": `{"enabled": bool, "connected": bool}` |
| `benchlink` | see "Benchlink": `{"enabled": bool, "connected": bool}` |
| `sd` | `null` when no card, else `{"free_mb": 1234, "total_mb": 30000}` |

## Live data: WebSocket `/ws`

The server pushes; the client mostly listens. Every message is a JSON object with `type`.

**Server → client:**

| `type` | When | Body |
|---|---|---|
| `snapshot` | right after connecting | `{"state": <state>, "channels": [<channel>...], "events": [<event>...] (last 20)}` |
| `state` | on every change of the supply's state, at most at the poll rate | `{"state": <state>}` |
| `samples` | every 200 ms, the samples since the last message | `{"t0_ms": 1000, "dt_ms": 200, "ch": {"out1.v": [12.0, 12.01], "out1.i": [...]}}`; a missing sample is `null` |
| `event` | when something happens | `{"event": <event>}` |

- `<state>` is the full supply state:
  - the **same nested objects** as `/api/status`: `out` (`state.out.v`), `psu` (`state.psu.link`),
    and the fields `owner`, `stop_latched`, `local`;
  - at the top level also: `v_in`, `temp_int`, `temp_ext`, `ah`, `wh`, `protection`
    (`none`/`OVP`/`OCP`/`other`/`null`; the supply's code for over-temperature is not yet
    known, so it shows as `other` until phase 0 finds it), `ovp`, `ocp`, `cc_cv_since_ms`;
  - `limits`: `{"v_max", "i_max", "p_max"}`;
  - `budget` (input power budget, PLAN 4.3): `null` when there is no source, else
    `{"source": "manual"|"usb_pd", "source_w": 65.0, "available_w": 52.6, "text": "USB-C PD 20 V 3.25 A"}`.
    `available_w` limits V set × I set; it is `source_w` × `input.usable_pct`. Both are `null` for up to
    3 s after a start, until the USB-C chip has answered;
  - `battery`: `{"mode": bool, "v": float}` or `null`.
- `<channel>` is `{"name": "out1.v", "unit": "V", "label": "Voltage"}`. Channels:
  - `out1.v`, `out1.i`, `out1.p`, `out1.v_set`, `out1.i_set`, `out1.on`
  - `in.v`, `temp.int`, `temp.ext`
- `<event>` is `{"id": 17, "t_ms": 1000, "utc": null, "level": "info|warning|alarm", "name": "setpoint_refused", "text": "12.5 V is above the limit of 12 V."}`.

**Client → server:** `{"type": "stop"}`, the same as `POST /api/stop`, so STOP works even when
REST is slow; and `{"type": "ping"}`, answered with `{"type": "pong"}`.

**After a reconnect** the client asks `GET /api/history` for what it missed, so the chart has no
holes.

## History: `GET /api/history?since_ms=<t>&channels=out1.v,out1.i&max_points=2000`

From the RAM ring buffer. Full rate for the last ~30 min; older data is in min/max buckets.
`since_ms` is inclusive (clients remove duplicates). An empty history answers `"t0_ms": null`; an
unknown channel gives 422.

```json
{"t0_ms": 1000, "dt_ms": 200, "ch": {"out1.v": [ ... ]}, "buckets": null}
```

With more points than `max_points`, the answer is bucketed instead:
`"ch": null, "buckets": {"t0_ms": 1000, "dt_ms": 2000, "ch": {"out1.v": {"min": [...], "max": [...], "mean": [...]}}}`.
`buckets.t0_ms` is the start of the first bucket; clients draw each bucket at its middle.

## Control

| Method and path | Body | Answer |
|---|---|---|
| `POST /api/output` | `{"v_set"?, "i_set"?, "on"?}` | 200 `{"state": <state>}`; 422 when above a limit or the budget (limits in force are rounded down to the supply's register step); 409 when another owner holds the output, in Local mode, when STOP is latched, or when the link is not `ok`. Switching the output off always passes; while a charge owns the output it also ends the charge (`abort_reason` `stop`). |
| `POST /api/stop` | none | 200; the output goes off, every engine stops, `stop_latched` becomes true |
| `POST /api/stop/release` | none | 200; clears the latch; the output stays off |
| `POST /api/local` | `{"on": true\|false}` | 200; 409 when an engine owns the output, or while a STOP has not reached the supply yet |
| `POST /api/protection/reset` | none | 200; clears OVP/OCP/OTP; the output stays off |
| `PUT /api/protection` | `{"ovp"?, "ocp"?}` | Sets the supply's own OVP/OCP (M0, registers 82/83). OVP must be at least V set and within the model's range; OCP must be at least I set and at most 1.05 × the hardware maximum. 422 with a sentence otherwise; 409 while a charge, a program or constant power owns the output (a charge sets them itself; a run keeps what it started with). Event `protection_changed`. |

STOP is idempotent. A second STOP within 2 s, or while already latched (for example the same
click over WS and REST), raises no second event; the answer is still 200.

## Supply

| Method and path | What |
|---|---|
| `GET /api/supply` | `{"info": {"model", "model_id", "serial", "firmware", "interface": "ttl"\|"sim"}, "settings": {...}, "presets": [{"n": 1, "v", "i", "ovp", "ocp", "name" (or null)}...], "calibration": {"raw": [8 values], "first_register": 55} or null (read only), "modbus": {"baud", "rate_hz", "ok", "transport_ok", "errors": {"timeout", "crc", "exception", "frame"}, "latency_ms_median", "latency_ms_p95"}, "clock": {"shown": "2026-12-22T10:15:03" (the supply's clock, no offset) or null, "auto", "zone", "tz"}}`. `modbus.rate_hz` is counted over 3 s (null until the first 3 s are over, and while the supply does not answer) |
| `PUT /api/supply/settings` | 409 for `boot_power` or `take_out` on while STOP is latched (they would switch the output on later). Partial settings object: `backlight` (0–5), `buzzer`, `boot_power`, `take_ok`, `take_out`, `logo` (booleans), `language` (raw number from register 71: 0 = English, 1 = Chinese; others unverified). The supply's other menu settings (Max Power, Update Rate, temperature unit, the battery cut-off values) have no register between 0 and 1000 |
| `PUT /api/supply/presets/<n>` | `{"v", "i", "ovp", "ocp", "name"?}`, n = 1..9 |
| `POST /api/supply/presets/<n>/recall` | applies preset n through the guard. 409 while a changed preset has not been read back from the supply yet (the guard must check the values that will be recalled) |
| `PUT /api/supply/clock` | `{"zone"?, "tz"?, "auto"?}`. `zone` (a name like `Europe/Vienna`, up to 47 characters) and `tz` (its rule in POSIX form, like `STD-1DST,M3.5.0,M10.5.0/3`) go together; 422 for a rule the controller cannot read (`src/core/tz_rule.h`). `auto` (default true): set the supply's clock when it is more than 3 s off, but not while a charge or a run controls the output |
| `POST /api/supply/clock/sync` | sets the supply's clock to the controller's time in its zone; 409 while the supply is not answering, or the controller has no time or no zone |

## Limits and admin

- `GET /api/limits` returns `{"v_max", "i_max", "p_max", "hardware": {"v_max", "i_max", "p_max"}, "user": {"v_max", "i_max", "p_max"}, "budget", "input": {"source", "source_w", "usable_pct", "chip"}}`.
  - `user` holds the owner's own limits; `null` means the hardware value applies.
  - The limits in force are the minimum of the two, per field.
- `PUT /api/limits` takes `{"v_max"?, "i_max"?, "p_max"?, "input"?}`. It needs admin; setpoints above
  new, lower limits are lowered; it raises the event `limits_changed`.
  - A number sets the owner's limit.
  - `null` removes it, so the supply's rating applies again.
  - A missing key leaves that limit unchanged.
  - `input` is where the supply's own power comes from: `{"source": "none"|"manual"|"usb_pd",
    "source_w"?: 1 to 5000, "usable_pct"?: 10 to 100}`; a missing member keeps its value. Setpoints above
    the new budget are lowered; a charge or a program whose setpoints no longer fit ends. It raises the
    event `input_power` (also when a USB-C source changes its offer, at most every 10 s).
  - `input.chip` (read only) is the USB-C chip found, or `null`.
- `POST /api/admin/unlock` takes `{"pin": "1234"}` and answers 200
  `{"admin": true, "expires_s": 600}` with an `HttpOnly` session cookie, or 401.
- `POST /api/admin/lock` ends the admin session.
- `POST /api/admin/pin` takes `{"old", "new"}` and changes the PIN.
- Five wrong PINs in a row give 429 and a lockout of 30 s, doubling with every further round up
  to 15 min; a correct PIN resets it. Changing the PIN ends every other admin session. The PIN
  is 4–12 digits. The unlock answer also carries `default_pin: bool`.
- `POST /api/admin/required` takes `{"on": false}` or `{"on": true, "pin": "4711"}` and switches the
  PIN off or on (D17). It needs admin, so switching it off needs the PIN while it is on. Switching
  it on always sets a new PIN (4–12 digits, not 1234) and ends every admin session. It answers
  `{"pin_required", "admin"}`, or 422 with a sentence; it raises the event `pin_required`.
- While the PIN is off, every request has admin rights: `admin` in `/api/info` is `true`,
  `security.pin_required` is `false` and `security.default_pin` is `false`. A new controller starts
  with the PIN off; one that had a PIN of its own before this switch existed keeps it on.
- Admin is needed for: limits, Wi-Fi changes, OTA, configuration restore, reboot, MQTT and
  notification settings and the notification test, the debug
  bridge, and the simulator switch. Reading never needs it.

## Battery charging (PLAN 6, `docs/spec/charging.md`)

The charge engine (`src/core/charger`) runs in the supply task and owns the output while a
session runs (`owner` = `charger`). Every setpoint it sets passes the guard. STOP, from any
source, ends the session at once (`abort_reason` = `stop`). One session at a time.

### Profiles

| Method and path | Answer |
|---|---|
| `GET /api/charge/profiles` | `{"profiles": [<profile>...]}`: every built-in profile, sorted by family and id |

`<profile>` is the profile's JSON as in `docs/spec/charging.md` (the same fields as the file in
`profiles/`, with every default filled in), plus `"builtin": true`. Custom profiles come later.

### Battery library

Kept on the controller's flash (LittleFS, `/data/batteries.json`), at most 32 batteries. When the
file system could not be mounted, every battery endpoint answers 503 with a sentence; charging
still works with an inline battery (below).

| Method and path | Body | Answer |
|---|---|---|
| `GET /api/batteries` | | `{"batteries": [<battery>...]}`, in creation order |
| `POST /api/batteries` | `<battery>` without `id` | 200 `{"battery": <battery>}` with a new `id`; 422 with a sentence for a bad field; 409 when 32 exist |
| `PUT /api/batteries/<id>` | `<battery>` fields to change | 200 `{"battery": <battery>}`; 404; 409 while this battery is charging |
| `DELETE /api/batteries/<id>` | | 200; 404; 409 while this battery is charging. Its session history goes too. |
| `GET /api/batteries/<id>/sessions` | | `{"sessions": [<session>...]}`, newest first, at most the last 50 |

`<battery>`:
```json
{"id": "b3", "name": "Drone pack 1", "profile_id": "li-ion-nmc-4v20", "cells": 4,
 "capacity_ah": 5.0, "max_charge_a": 2.5, "has_bms": true, "temp_probe": false,
 "notes": "", "created_utc": "2026-12-18T10:00:00Z"}
```
- `id`: assigned by the controller, `b` + a number, never reused.
- `name`: 1–31 bytes of UTF-8 text. `notes`: at most 200 bytes. (Bytes, because the
  controller stores fixed-size fields; the UI counts the same way.)
- `profile_id`: a built-in profile (422 otherwise). `cells`: 1–64. `capacity_ah`: 0.001 to
  10000. `max_charge_a`: `null` (the profile's C-rate decides) or from 0.001.
- A stored battery whose profile is no longer built in (after an update) is kept and listed; a
  check or start with it answers 422 with a sentence.
- `created_utc`: `null` when the clock was not set.

`<session>` is the summary kept after a session ends:
```json
{"started_utc": "...", "ended_utc": "...", "duration_ms": 5400000, "profile_id": "...",
 "outcome": "done|aborted", "done_reason": "current", "abort_reason": null, "text": "Charged: ...",
 "ah": 3.21, "wh": 52.1, "v_start": 14.8, "v_end": 16.8, "soc_start": 0.31,
 "ir_ohm": 0.042, "ir_unc_ohm": 0.004, "i_charge": 2.5, "v_final": 16.8, "temp_max": 31.0}
```
Values that were not known are `null`.

### A session

| Method and path | Body | Answer |
|---|---|---|
| `GET /api/charge` | | `{"charge": <charge> \| null}`: the running session, or the last one since boot |
| `POST /api/charge/check` | `<charge request>` | 200 `{"check": <check>}` (also when `check.ok` is false: the refusal is in `check.message`); 409 when the supply cannot be checked now (link not `ok`, Local mode, STOP latched, another owner, the output on, a session running); 422 for an unknown battery or profile, a missing `terminal`, or both `current_a` and `finish_by_utc`; 503 for a `battery_id` while the library is unavailable |
| `POST /api/charge/start` | `<charge request>` | 200 `{"charge": <charge>}`; 422 `{"error", "check": <check>}` when the check refuses; 409 "Stopped before it started." when STOP, a stop or "output off" came in since the request; otherwise as for check |

Check and start wait up to 2 s for a fresh reading on a worker, not in the web server's task, so
STOP keeps being served meanwhile. With two of them already waiting, the answer is 503.
| `POST /api/charge/stop` | none | 200 `{"charge": <charge> \| null}`; always accepted (like STOP, but the STOP latch is not set) |

`<charge request>`:
```json
{"battery_id": "b3", "profile_id": null,
 "options": {"terminal": "battery|output", "current_a": null, "finish_by_utc": null,
             "storage": false, "equalize": false, "maintain": true}}
```
- `battery_id`, or, when the library is unavailable, `"battery": <battery without id>` inline.
- `profile_id`: `null` uses the battery's own.
- `terminal`: the green battery terminal (`battery`: the supply's own cut-off adds a second
  stop) or the red output terminal (`output`: packs with a BMS). No default: the UI asks.
- `current_a`: `null` uses the profile's C-rate within the battery's `max_charge_a`.
- `finish_by_utc`: an end time instead of a current; 422 when the clock is not set.
- The check needs the output off and a fresh reading of the battery (on the battery terminal
  register 33 with the supply's battery mode on (register 32; with it off the check refuses with
  a sentence), on the output terminal the output voltage with the output off). The firmware waits
  up to 2 s for one.

`<check>` (from `CheckResult`):
```json
{"ok": true, "message": "Ready: 4 cells of NMC, to 16.80 V at 2.50 A, ending below 0.25 A.",
 "notes": ["..."], "plausible_cells": {"min": 4, "max": 4} | null, "soc": 0.31,
 "first_phase": "cc", "i_charge": 2.5, "v_final": 16.8, "term_a": 0.25, "term_raised": false,
 "v_measured": 14.8}
```

`<charge>`:
```json
{"active": true, "battery": {"id": "b3", "name": "Drone pack 1"},
 "profile": {"id": "li-ion-nmc-4v20", "name": "...", "method": "cccv"},
 "options": {<as requested, finish_by_utc filled in>},
 "phase": "cc", "phase_name": "constant current", "first_phase": "cc", "ended_in": null, "stage": null,
 "outcome": "running|done|aborted", "done_reason": null, "abort_reason": null,
 "text": "Charging at 2.50 A (constant current) up to 16.80 V.",
 "started_utc": "...", "elapsed_ms": 1234000, "phase_ms": 600000,
 "v": 15.9, "i": 2.5, "temp": null, "ah": 0.86, "wh": 13.4, "soc": 0.48, "remaining_ms": 3100000,
 "ir_ohm": 0.042, "ir_unc_ohm": 0.004, "i_charge": 2.5, "v_final": 16.8, "term_a": 0.25,
 "term_raised": false, "charged": false,
 "backstop": {"ovp": 17.0, "ocp": 2.8, "max_power_w": 46.0, "cutoff_current_a": 0.12,
              "cutoff_temp_c": 45.0, "not_set": ["max_power_w", "cutoff_current_a", "cutoff_temp_c"]}}
```
- `phase`: `check`, `precharge`, `cc`, `cv`, `equalize`, `float`, `top_off`, `trickle`, `stage`,
  `done`, `aborted`. `phase_name` is the method's own word (lead `cc` is "bulk").
- `battery.id` is `null` for a session started with an inline battery (no library).
- `first_phase`: the phase the session started with after `check` (`precharge` when the battery
  was deeply discharged), so the UI can draw the method's phases correctly.
- `ended_in`: once the session ended, the phase it was in at the end (where an abort happened);
  `null` while it runs.
- `stage`: `{"index": 0, "count": 3, "name": "bulk"}` for a stage list, else `null`.
- In an ended session, `v`, `i`, `temp`, `remaining_ms` are `null` (the output is off); `ah`,
  `wh`, `soc` and `ir_ohm` keep their last values.
- `done_reason` and `abort_reason`: the names of `DoneReason` and `AbortReason`
  (`docs/spec/charging.md`), else `null`.
- `backstop.not_set`: the settings the controller could not write to the supply, because their
  registers are not known yet (phase 0): always `max_power_w` and `cutoff_current_a`, and
  `cutoff_temp_c` on the battery terminal. Shown in the UI, so nobody counts on them.
  `cutoff_current_a: null` means "the supply's lowest value" (float, trickle, nickel, the output
  terminal). The M0 OVP and OCP the supply had before the session are put back when it ends.

`<state>` (WebSocket and `GET /api/status`) carries `"charge": <charge> | null` as well: the
running session, or `null`. When a session ends, the last `<state>` with it shows the ended
session; the next state message (and every one after it) has `"charge": null`, while
`GET /api/charge` keeps the ended session until the next start. Events of a session go into the one event ring with names that start
with `charge_` (`charge_started`, `charge_phase`, `charge_info`, `charge_ir`, `charge_warning`,
`charge_done`, `charge_aborted`, `charge_resumed`, `charge_resume_refused`,
`charge_off_unconfirmed`). Their levels: `info` for started, phase, info, ir, done and resumed;
`warning` for warning, and for aborted when the reason is `stop`; `alarm` for every other abort,
resume_refused and off_unconfirmed. A guard refusal that ends a session is preceded by the usual
`setpoint_refused` warning.

**How a session ends:** the "output off" goes out as the scheduler's STOP write (retried until
the supply confirms it; the STOP latch is not set). The charger keeps the output, and the stored
session, until a status read shows the output off; only then is the output `manual` again. A
read that still shows the output on (switched on again at the supply), "output off" and
`POST /api/charge/stop` send the off again. If the off is not confirmed after 30 s, STOP is
latched, `charge_off_unconfirmed` says so, and the stored session stays until a read shows the
output off (a reboot meanwhile refuses it and switches the output off). After a confirmed STOP
the end completes without that alarm.

**While a session runs** it also ends (`abort_reason` `external`) when a write to the output,
setpoint or protection registers (8–19, 82/83) fails (other failed writes only raise
`write_failed`), when the setpoints the supply reports differ from the commanded ones once no
write is outstanding (more than 1.5 register steps), and when a limit in force is lowered.
The first "on" of a session waits until the session is saved in NVS (at most 2 s; otherwise it
starts with a `charge_warning` that it cannot resume after a reboot).

**After a controller reboot** a session continues only when `docs/spec/charging.md` ("Restart
after a controller reboot") allows it, and only when the wall clock was set before the reboot
and again within 60 s after it; otherwise the output is switched off (when it is on or unknown),
`charge_resume_refused` says why, and the session goes into the battery's history with
`abort_reason` `resume_refused`.

### The simulator with a battery

`POST /api/sim` also takes `"load": "resistor"` (default, with `load_ohms`) or
`"load": "battery"` with `"battery": {"profile_id", "cells", "capacity_ah", "soc", "temp_probe"}`:
the simulated supply then charges the battery model of `src/core/battery_model`, so the charger
can be tried without a battery. 409 while a charge owns the output. `GET /api/config` → `psu.sim`
carries `load` and `battery` too.

## Automation: programs, constant power, auto-off (PLAN 5, `docs/spec/automation.md`)

The engines of `src/core` (`sequencer`, `regulator`, `auto_off`, `automation_session`) run in
the supply task. A **run** is either a program or constant power: it owns the output
(`owner` = `sequence`) like a charge, every setpoint passes the guard, and STOP, "output off",
a front-panel change or a lost link end it. One run at a time, and never during a charge. The
format of a program, every end and its sentence are in `docs/spec/automation.md`.

### Programs

| Method and path | Body | Answer |
|---|---|---|
| `GET /api/programs` | | `{"programs": [<program info>...]}`: the built-in examples first, then the saved ones in creation order |
| `GET /api/programs/<id>` | | `{"program": <program>, "info": <program info>}`; 404 |
| `POST /api/programs` | `<program>` | 200 `{"info": <program info>}` with a new `id`; 422 `{"error", "problems": [...]}` when it does not validate; 409 when 32 are saved |
| `PUT /api/programs/<id>` | `<program>` | 200 `{"info"}`; 422 as above; 404; 409 for a built-in one, or while it runs or its start is pending |
| `DELETE /api/programs/<id>` | | 200; 404; 409 for a built-in one, or while it runs or its start is pending |

- `<program>` is the program JSON of `docs/spec/automation.md`; answers carry it with every default
  filled in.
- `<program info>`: `{"id": "p3" | "builtin:soft-start-12v", "name", "notes", "builtin": bool,
  "steps": 12, "max_duration_s": 600, "end": "off"|"hold", "measures": 0, "created_utc": null,
  "revision": "1a2b3c4d"}`.
- `revision`: the CRC-32 of the stored file as 8 lowercase hex digits (of the built-in text for a
  built-in one). It changes with every save. It is also in `GET /api/programs/<id>` and in the
  check of a `program_id` request.
- Saved programs: LittleFS `/data/programs/`, at most 32, each at most 32 KB of JSON as stored,
  with every default filled in (the form `GET` returns; a larger one: 413 with its size). A body
  may be up to 48 KB, so the API always accepts its own output, whitespace included; ids `p` + a number, never reused; a built-in's id is `builtin:` + its file name, at most 39 characters in all. `DELETE` answers `{"ok": true}`. Without the file system the list holds the built-in ones only, and saving
  answers 503 with a sentence.
- The built-in examples are the files in `programs/`, built into the firmware (checked in CI).

### A run

| Method and path | Body | Answer |
|---|---|---|
| `GET /api/run` | | `{"run": <run> \| null}`: the running one, or the last one since boot |
| `POST /api/run/check` | `<run request>` | 200 `{"check": <run check>}` (also when `ok` is false); 409 `{"error", "check": <run check>}` when nothing could start now (link not `ok`, Local mode, STOP latched, another owner, a charge running, the output on): the check then has `ok: false`, the reason as `message`, and the request's own `problems`, so an editor can show them while the output is on |
| `POST /api/run/start` | `<run request>` | 200 `{"run": <run>}`; 422 `{"error", "check": <run check>}` when the check refuses; 409 as for check |
| `POST /api/run/stop` | none | 200 `{"run": <run> \| null}`; always accepted (like STOP, but the STOP latch is not set) |
| `GET /api/run/program` | | `{"run_id", "program": <program>}`: the program the running or last run executes (built ones included), as it runs, with every default filled in; 404 for constant power or when there is no run. The UI shows a run's steps from this, keyed on the run id, never from the library (which may have changed since). |
| `GET /api/run/results` | | `{"columns": ["t_s","step","v_set","i_set","v","i","p","samples","cc","at_stop"], "rows": [[...]...], "run": {"id", "name", "started_utc"}}` of the running or last run (constant power: `"rows": []`); 404 when there is none |
| `GET /api/run/results.csv` | | the same as CSV (`text/csv`, the header `t_s,step,v_set_V,i_set_A,v_V,i_A,p_W,samples,cc,at_stop`, `.` decimal point, UTF-8, CRLF line ends; `cc` and `at_stop` are `true` or `false`), with `Content-Disposition: attachment; filename="<name>_<YYYY-MM-DD_HHMMSS>.csv"` (UTC; without a clock `run_<t_ms>.csv`; the name in this header is the file's name, and the client does not build its own); 404 when there is none |

`<run request>` is exactly one of:
```json
{"program": <program>}
{"program_id": "p3", "revision": "1a2b3c4d"}
{"builder": {"kind": "soft_start", "v": 12, "i": 2, "ramp_s": 5}}
{"builder": {"kind": "timed_output", "v": 12, "i": 2, "on_s": 600}}
{"builder": {"kind": "sweep", "of": "v"|"i", "from": 0, "to": 3.4, "step": 0.05, "limit": 0.4,
             "settle_s": 0.5, "samples": 3, "stop_at_compliance": true, "compliance_for_s": 0.5,
             "stop_i_above": null, "stop_v_above": null, "stop_p_above": null, "name": ""}}
{"power": {"target_w": 25, "adjust": "v"|"i", "v_max": 30, "i_max": 3, "start": null,
           "duration_s": 0, "tolerance": 0.01, "abort_if": [<condition>...], "name": ""}}
```
The fields of the builders and of `power` are those of `build_soft_start`, `build_timed_output`,
`SweepSpec` and `RegulatorConfig` (`docs/spec/automation.md`), in seconds instead of ms. Not
exactly one of the four, an unknown `program_id`, builder kind or field: 422 with a sentence; a
body above 49 KB (48 KB for the program plus 1 KB for the request around it): 413 (the same as for saving, so "Run without saving" accepts every draft that
Save accepts). A program that does not validate, or a builder that cannot build, gives
`ok: false` with every problem (start: 422).

`revision` with a `program_id` is optional, and the UI always sends the one from the check it
passed. When it no longer matches the stored program, the start answers 409 `{"error": "The
program was changed since the check: check it again.", "check": <the check of the current
version>}`, so a program edited between the check and the start never runs unchecked. The check
itself ignores it.

A saved program's start counts as busy from the moment it reads the file until it has started or
was refused: a `PUT` or `DELETE` of that program meanwhile answers 409 "This program is starting
or running: stop it first.". One such start is on its way at a time; a second start of a saved
program meanwhile answers 409 "Another start is on its way. Try again in a moment."

`<run check>`:
```json
{"ok": true, "message": "Ready: 12 steps, at most 10 min, ends with the output off.",
 "problems": [], "program": <program> | null, "max_duration_s": 600, "rows_max": 0,
 "envelope": {"v_max": 12.0, "i_max": 2.0, "p_max": 24.0}, "revision": "1a2b3c4d" | null}
```
- `revision`: the checked program's for a `program_id` request, else `null`.
- `problems`: every validation problem as a sentence (`"steps[3].ramp: give either rate or
  time_s, not both."`); `message` sums up, or says why nothing can start.
- `program`: the program that would run (a builder's result too), or `null` for `power`.
- `envelope`: the highest V, I and V × I the run may set (checked against the limits and the
  power cap before it starts); for constant power `v_max`, `i_max` and their product.
- `program`, `max_duration_s` and `envelope` are `null` when the program does not validate.

`<run>`:
```json
{"id": 2718281828, "kind": "program"|"power", "name": "Burn-in cycle", "program_id": "builtin:burn-in-cycle" | null,
 "outcome": "running"|"finishing"|"ending"|"done"|"aborted", "end": null | "finished" | ...,
 "text": "Step 4 of 12 (hold 50 s), pass 3 of 10.",
 "started_utc": "...", "elapsed_ms": 123000, "max_duration_s": 3600,
 "step": {"index": 3, "count": 12, "kind": "hold", "repeat": [{"pass": 3, "times": 10}]} | null,
 "power": {"target_w": 25, "p_w": 24.9, "adjust": "v"} | null,
 "v_set": 12.0, "i_set": 2.0, "on": true, "v": 11.98, "i": 1.20, "p": 14.4,
 "ah": 0.12, "wh": 1.4, "missed_ms": 0, "rows": 0, "end_off": true}
```
- `id` is different for every start (a counter from a random value at boot), so two runs of the
  same program are told apart; `GET /api/run/results` carries it in its `run` object too.
- `max_duration_s` is `null` for constant power without a duration. `step.index` counts from 0
  (the flat list); messages and result rows count steps from 1.
- `end`: the `AutoEnd` key (`finished`, `stop_condition`, `stop`, `abort_condition`,
  `wait_timeout`, `max_duration`, `link_lost`, `probe_lost`, `front_panel`, `output_off`,
  `protection`, `external`, `reboot`, `no_load`) as soon as the end is decided, also while
  `finishing` or `ending`, else `null`; `text` is then the end's sentence.
- `started_utc` is fixed once: at the start, or, when the clock was set later, at the first moment
  it is valid (now minus the elapsed time). It does not change after that.
- `finishing`: an `"end": "hold"` program waiting for its last setpoints to be read back;
  `ending`: the "off" is on its way and not yet read back. The output stays owned in both.
- In an ended run `v`, `i`, `p` are `null`; `ah`, `wh`, `rows` keep their last values.
- `<state>` (WebSocket and `GET /api/status`) carries `"run": <run> | null` (the running one,
  `null` once it ended, as for `charge`) and `"auto_off": <auto_off>`.

### Auto-off (manual mode)

| Method and path | Body | Answer |
|---|---|---|
| `GET /api/auto_off` | | `{"auto_off": <auto_off>}` |
| `PUT /api/auto_off` | `<auto_off config>` | 200 `{"auto_off"}`; 422 with the sentence (`arm()`); 409 while the last auto-off's "off" is not yet read back. A change while `watching` keeps the time on and the Ah and Wh counted so far; only the conditions change. |
| `DELETE /api/auto_off` | | 200 `{"auto_off"}`; disarms (the "off" of one that already fired still finishes) |

`PUT`: an unknown key is 422; 409 while the supply's model is not known yet. `config` is `null`
while disarmed; `state.auto_off` is `null` only when the controller had no memory for the engines.

`<auto_off config>` (at least one; `null` or missing = not used):
`{"i_below_a", "i_below_for_s", "ah_above", "wh_above", "v_above", "temp_above_c", "at_utc",
"on_for_s"}`.

`<auto_off>`: `{"state": "disarmed"|"armed"|"watching"|"paused"|"off_sent", "config": <auto_off
config> | null, "text": "Watching the output: 1 h 12 min of 2 h on.", "on_since_utc": null,
"ah": 0.31, "wh": 3.7, "missed_ms": 0, "rearmed": false}`.

**After a controller reboot (D15)** an armed watcher is re-armed only when the output is still on
with the same setpoints as before; the time conditions keep their moments (the time off counts),
Ah and Wh go on from the stored count plus the time off at the last current. Otherwise it stays
disarmed and `autooff_not_rearmed` (warning) says why. `rearmed` is true until it fires or is
changed.

### Events

| Event | Level | When |
|---|---|---|
| `program_started` | info | at the start, with the engine's start sentence |
| `program_step` | info | a `measure` row or a repeat pass, not every step, and at most one every 30 s |
| `program_warning` | warning | the first "on" went ahead without the stored marker after 2 s; a `wait_until` timed out with `on_timeout: next` |
| `program_info` | info | reserved; not sent today |
| `program_done` | info | the program finished |
| `program_aborted` | warning for `stop`, alarm otherwise | the run was aborted |
| `program_off_unconfirmed` | alarm | the end's off was not read back within 30 s; STOP is latched |
| `program_resume_refused` | alarm | a run was in progress at the reboot; runs are never resumed, so the output is switched off |
| `setpoint_refused` | warning | the guard refused a setpoint of the run |

Constant power sends the same with `power_` instead of `program_`. It has no steps, so it never sends
`power_step`. Two firmware cases always use the `program_` name: a failed NVS write of the run
marker (`program_warning`), and a run found at boot when there is no memory for the engines
(`program_resume_refused`).

Auto-off: `autooff_fired` (info), `autooff_warning` (warning: no readings for 10 s, or a lost
probe), `autooff_unconfirmed` (alarm: the off was not read back within 30 s), `autooff_rearmed`
(info, D15), `autooff_not_rearmed` (warning: after a reboot the output or the setpoints had
changed).

## Recording (PLAN 5, `docs/spec/recording.md`)

Named recordings on the controller's flash, the long history, and the CSV export. The file format
is in `docs/spec/recording-format.md`.

| Method and path | Body | Answer |
|---|---|---|
| `GET /api/recordings` | | `{"recordings": [<recording>...], "running": "r12" \| null, "space": <space>}`, the newest first |
| `GET /api/recordings/<id>` | | `{"recording": <recording>}`; 404 |
| `PATCH /api/recordings/<id>` | `{"name"}` | 200 `{"recording"}`; 422 for an empty name or one above 48 characters |
| `DELETE /api/recordings/<id>` | | 200; 409 while it is recording ("Stop the recording first.") |
| `POST /api/recordings/start` | `<recording request>` | 200 `{"recording"}`; 409 while one is running, or with 64 recordings; 422 for an unknown channel, a time step not in the list, or a name above 48 characters; 507 when the space is less than 1 minute at this rate |
| `POST /api/recordings/stop` | none | 200 `{"recording": <recording> \| null}`; always accepted |
| `GET /api/recordings/<id>/data?from_s&to_s&channels&max_points=2000` | | the data for the chart (below) |
| `GET /api/recordings/<id>/markers` | | `{"markers": [{"t_s", "part", "kind": "note"\|"event", "level", "name", "text"}...]}` |
| `POST /api/recordings/<id>/markers` | `{"text", "t_s"?}` | 200; without `t_s` only while it is recording (409 otherwise); 409 at 1,000 markers; 422 for an empty text or one above 214 bytes |
| `GET /api/recordings/<id>/csv?delimiter&decimal&time&tz_offset_min&values&markers&bom&from_s&to_s` | | `text/csv`, streamed, with `Content-Disposition: attachment; filename="<name>_<YYYY-MM-DD_HHMMSS>.csv"`; 422 for a choice not in the list, or `decimal=comma` with `delimiter=comma` |
| `GET /api/recordings/<id>/parts/<k>.rec` | | the raw part file (`application/octet-stream`); 404 |
| `GET /api/history/long?from_utc&to_utc&max_points=2000` | | the long history (below); 409 "The clock is not set." when it is not; 503 with a sentence while its files are not made (too little free space at the start) |

`<recording request>`:
```json
{"name": "Bench test", "channels": ["out1.v", "out1.i", "out1.p", "out1.on"], "step_s": 1,
 "max_duration_s": null}
```
- `step_s` is `0` for "every reading", or one of 1, 2, 5, 10, 30, 60.
- `name`: `null` or missing gives the default (`recording.md`). The default name is
  "Recording YYYY-MM-DD HH:MM" in UTC ("Recording <n>" without a clock); a charge's or run's
  recording is "<battery or program name>, YYYY-MM-DD HH:MM", shortened to 48 characters.

`<recording>`:
```json
{"id": "r12", "name": "Bench test", "state": "recording"|"done",
 "source": "manual"|"charge"|"run", "source_name": null,
 "channels": [<channel>...], "step_s": 1, "started_utc": "..." | null, "duration_s": 11520.4,
 "bytes": 599040, "parts": 1, "gaps": 2, "gap_s": 41.0, "bad_records": 0, "dropped_readings": 0,
 "markers": 7, "end": null | "stopped" | "session_ended" | "full" | "max_duration" | "error" | "parts",
 "text": "Recording: 3 h 12 min, 585 KB.", "max_duration_s": null,
 "left_s": 23400 | null, "cover": [12.0, 12.1, ...]}
```
- `channels` are `<channel>` objects as in the WS `snapshot` (`{name, unit, label}`).
- `duration_s` is the sum of the parts' lengths. Restart gaps do not count.
- `left_s` is only set while recording: the time left at this rate in the space for recordings
  (`null` once the recording is done).
- `cover` holds 64 means of the first channel, for the small curve in the list, with `null` for
  gaps.

`<space>`:
`{"total": 1900544, "used": 712000, "reserve": 262144, "free_for_recordings": 926400, "long_history": 385024}`.
The UI estimates a recording's length from it: records per second × record size
(`recording-format.md`). `total`, `used` and `free_for_recordings` are null until the controller
has measured the flash, a few seconds after the boot. `long_history` is the flash the long
history's files take: 94 blocks of 4 KB (385,024 B) once they are made, less or 0 while they are not
(`recording.md` "Long history").

**Chart data:** `GET /api/recordings/<id>/data`.
- `from_s` and `to_s` count from the recording's start, as `t_s` does. The default is all.
- `channels` defaults to all of the recording's channels.

```json
{"parts": [{"k": 1, "t0_s": 0.0, "start_utc": "...", "dt_s": 1.0, "count": 3600,
            "bucketed": false, "ch": {"out1.v": {"min": [...], "max": [...], "mean": [...]}}}],
 "markers": [...]}
```
- **Each part is placed on the recording's time line:** with the clock set by its real start,
  with the restart gap in between; without a clock it follows the previous part with no gap, and
  `start_utc` is `null`. Only the parts that overlap the asked range are sent.
- **`t0_s`** is the time of the part's first point in this answer, on that time line: the part's
  start when the range includes it. Point (or bucket) i is at `t0_s + i × dt_s`.
- **Buckets:** with more points than `max_points`, buckets of several records are sent
  (`bucketed: true`, `dt_s` the bucket length). Clients draw each bucket at its middle.
- **"Every reading" recordings** send `"t": [...]` (seconds from `t0_s`) and `"v": [...]` per
  channel while not bucketed. Once bucketed they send buckets of equal time like the others
  (`t0_s + i × dt_s`, `min`/`max`/`mean`), and a bucket without readings is `null`.
- Gaps and bad records are `null`. In an unbucketed "every reading" part, records that cannot be
  read are left out; clients break the line wherever two points are more than 1 s apart.
- `dt_s` is `null` for an "every reading" part that is not bucketed (its points carry `t`).
  `max_points` is at most 5,000.
- Markers: `level` is `"info"`, `"warning"` or `"alarm"`; the recorder's own markers are named
  `recording_resumed` (after a restart) and `recording_part` (a new part after 49.7 days).
- Every recording endpoint answers 503 with a sentence while the file system is not available.
  Unknown keys in a `<recording request>` or a `record` object answer 422.

**Long history:** `GET /api/history/long`.
- The default is the last 2 days.
- The fine tier answers ranges within the last 2 days; the coarse tier answers older ones and
  ranges longer than 2 days.

```json
{"tier": "fine"|"coarse", "t0_utc": "...", "dt_s": 60, "count": 2880,
 "ch": {"out1.v": {"min": [...], "max": [...], "mean": [...]}, "out1.i": {...},
        "out1.p": {"max": [...], "mean": [...]}, "out1.on": {"mean": [...]},
        "temp.int": {"mean": [...]}, "temp.ext": {"mean": [...]}}}
```
A bucket without data is `null`. With more buckets than `max_points`, several are merged: the
minimum of the minima, the maximum of the maxima, and the mean weighted by the sample counts.

**`state.recording`** is in the WS state and in `/api/status`: `null`, or
`{"id", "name", "source", "elapsed_s", "bytes", "left_s", "step_s"}` while one is running.
`elapsed_s` is the time recorded, the clock of `max_duration_s`: restarts do not count, a supply
that does not answer does.

**Recording with a session:**
- `<charge request>` `options.record` is `false`, `null` (the default: on, `recording.md`) or
  `{"channels", "step_s", "name"}`.
- `<run request>` takes `"record"` next to its one key: `false` (the default) or the same object; what is
  missing in it is `out1.v`, `out1.i`, `out1.p`, `out1.on` and 1 s.
- The start answer carries `"recording": "r13" | null` and, when no recording could start, a
  `"record_note"` sentence.
- The check carries `"record_estimate_s"`: the length the space allows at this rate, and
  `"record_note"`: a sentence when that is less than 10 minutes ("There is room for only 8 min
  of recording; the charge starts without one.") or when a recording is already running, else
  `null`.

**Events:**

| Name | Level | Example text |
|---|---|---|
| `recording_started` | info | "Recording \"Bench test\" started: 4 channels every 1 s, room for about 6 h 30 min." |
| `recording_stopped` | info | "Recording \"Bench test\" stopped: 3 h 12 min, 585 KB." |
| `recording_resumed` | warning | "Recording \"Bench test\" goes on after a restart of the controller (part 2)." |
| `recording_low_space` | warning | "Recording \"Bench test\": room for only 10 more minutes." |
| `recording_full` | warning | "Recording \"Bench test\" stopped: the flash is full." |
| `recording_error` | alarm | "Recording \"Bench test\" stopped: writing to the flash failed (<reason>)." |

## Instrument interfaces (PLAN 8.2, `docs/spec/instruments.md`)

SCPI (raw socket 5025 and VXI-11), Modbus TCP (502) and the RTU bridge (8899). All off by
default; switching one on needs admin.

| Method and path | Body | Answer |
|---|---|---|
| `GET /api/interfaces` | | `{"interfaces": <interfaces>}` |
| `PUT /api/interfaces` | partial `<interfaces config>` | 200 `{"interfaces"}`; 401 without admin; 422 with a sentence for an unknown mode or a bad address in `allow`; 409 while the interfaces task is not running; 500 when the settings could not be stored |

`<interfaces config>`:
```json
{"scpi": {"mode": "off"|"read"|"control", "vxi11": true},
 "modbus_tcp": {"mode": "off"|"read"|"control"},
 "rtu_bridge": {"mode": "off"|"read"|"control"},
 "allow": ["192.168.1.0/24", "10.0.0.5"]}
```
- `allow`: IPv4 addresses or IPv4 networks in CIDR form, at most 8; empty means any client.
  422 with a sentence for: an entry that is not IPv4 (IPv6 is not supported), a network with
  host bits set (`192.168.1.7/24`: write `192.168.1.0/24` for the network or `192.168.1.7` for the
  one address; widening it silently would open access nobody asked for), a duplicate, more than
  8 entries, or an unknown field in the body. `10.0.0.5/32` is listed as `10.0.0.5`.
- A changed `allow` list disconnects at once the clients it no longer allows.

`<interfaces>` is the config plus what is live:
```json
{"scpi": {"mode": "control", "vxi11": true, "port": 5025, "vxi11_port": 9009,
          "clients": [{"address": "192.168.1.20", "since_ms": 81234, "since_utc": "..." | null,
                       "via": "socket"|"vxi11"}]},
 "modbus_tcp": {"mode": "off", "port": 502, "clients": []},
 "rtu_bridge": {"mode": "off", "port": 8899, "clients": []},
 "allow": [], "errors": 0}
```
- `errors`: SCPI errors and refused Modbus requests since boot, for the screen's "something
  asked and was refused" hint.

**Events:** `remote_connected`, `remote_disconnected` (info: the interface and the address),
`remote_refused` (warning, at most one a minute: a client not in `allow` tried to connect),
`interfaces_changed` (info: what changed, e.g. "SCPI: read only → control; allow list: 2 entries",
so there is a record of who opened a port).
Writes from an interface raise the same events as from the web UI, with the source named
("SCPI 192.168.1.20").

`<state>` and `/api/status` carry `"remote": {"clients": 1}`, the number of connected interface
clients, so the UI can show that something else may change the setpoints.

## MQTT (PLAN 5, 8.2, `docs/spec/mqtt-notify.md`)

The state, the charge, the run, the recording and every event to a broker, Home Assistant
discovery, and commands from the broker (off by default). Off until switched on; every change
needs admin.

| Method and path | Body | Answer |
|---|---|---|
| `GET /api/mqtt` | | `{"mqtt": <mqtt>}` |
| `PUT /api/mqtt` | partial `<mqtt config>` | 200 `{"mqtt"}`; 401 without admin; 422 with a sentence; 409 while the MQTT task is not running; 500 when NVS could not store it (nothing changed) |

`<mqtt config>` (every key optional):
```json
{"enabled": true, "broker": "mqtt://192.168.1.10", "user": "homeassistant", "password": "...",
 "ca": "-----BEGIN CERTIFICATE-----...", "root": "", "prefix": "", "discovery": true,
 "commands": false}
```
- `broker`: `mqtt://host[:port]` (plain, 1883) or `mqtts://host[:port]` (TLS, 8883); a name, an
  IPv4 address or an IPv6 address in brackets; at most 128 characters; no user name, password or
  path in it (`mqtt::parse_broker`). `""` is allowed while MQTT is off.
- `user`, `password`: at most 64 bytes each, no control characters. `password` and `ca` are
  **never sent back**: left out keeps them, `""` removes them.
- `ca`: the broker's own CA certificate as PEM, at most 6144 characters, read with mbedTLS. Without
  one, `mqtts://` checks the broker against the built-in CA bundle.
- `root`, `prefix`: the topic root and the Home Assistant discovery prefix, each checked by
  `mqtt::check_root` (at most 64 characters of visible ASCII, no `+` or `#`, no leading or
  trailing `/`, no `//`, not starting with `$`). `""` is the default (`rd6024/<device id>`,
  `homeassistant`). They must differ.
- 422 sentences (the same in the mock), for example: `Enter the broker's address first, such as
  mqtt://192.168.1.10.` (switched on without a usable broker), `The broker address must start with
  mqtt:// (plain) or mqtts:// (TLS), such as mqtt://192.168.1.10.`, `The topic root must not
  contain + or #: they are wildcards.`, `Unknown field "x".`, `"enabled" must be true or false.`,
  `"broker" must be text.`

`<mqtt>`:
```json
{"enabled": true, "broker": "mqtt://192.168.1.10", "user": "homeassistant",
 "password_set": true, "ca_set": false,
 "root": "rd6024/1a2b3c", "root_default": "rd6024/1a2b3c", "prefix": "homeassistant",
 "discovery": true, "commands": false, "client_id": "rd6024-1a2b3c", "device_id": "1a2b3c",
 "status": {"state": "connected", "text": "Connected to the MQTT broker 192.168.1.10:1883 as rd6024-1a2b3c; topics under rd6024/1a2b3c/.",
            "since_ms": 81234},
 "counts": {"published": 1234, "commands": 2, "refused": 1, "connects": 1}}
```
- `root` and `prefix` are the ones in force (the default when none was set).
- `status.state`: `off`; `waiting` (for the Wi-Fi: the broker is reached through it);
  `connecting`; `connected` (`since_ms`: since when, ms since boot); `error` (the last try failed:
  `text` says why in plain words, such as "The broker refused the user name or the password.",
  and when it tries again: after 2 s, doubled per failure up to 60 s).
- `counts`: since boot. `published`: messages handed to the client; `commands`: accepted;
  `refused`: refused by the parser (and messages dropped because they came faster than they could
  be handled); `connects`: successful connections.

`<state>` and `/api/status` carry `"mqtt": {"enabled": bool, "connected": bool}` for the status
bar.

The topics, the payloads, the discovery and the command rules are in
`docs/spec/mqtt-notify.md`. Commands run through the same calls as `POST /api/output`,
`POST /api/stop` and `POST /api/stop/release`; events name the source "MQTT" ("STOP from MQTT").

**Events:** `mqtt_connected` (info), `mqtt_disconnected` (warning: a connection was lost, with the
reason), `mqtt_failed` (warning: the first failed attempt after a start or a change; then quiet
until a connection succeeds), `mqtt_changed` (info: what changed, e.g. "MQTT: off → on; commands
off → on.", never a secret), `mqtt_command_refused` (warning: the parser's sentence, also for a
command that waited over 2 s; at most one per command topic every 10 s and one every 2 s in all;
the next one says how many were refused in between), `mqtt_retained` (warning: a retained
`set/output OFF` or `set/stop` ran at the connect; it repeats at every connect until an empty
retained message clears it), `mqtt_subscribe_failed` (warning: the broker refused the
subscription to `<root>/set/+`, so commands and STOP over MQTT cannot arrive; `status.text` says
so too).

Home Assistant: the readings and the commands that act on them are available only while the
supply link is `ok` (a second availability entry on `<root>/state`), so stale values show as
unavailable (`docs/spec/mqtt-notify.md`).

## Benchlink (PLAN 8.1, `docs/spec/benchlink.md`)

The connection to a Benchlink hub, through which AI agents and Benchlink's dashboard use the supply.
Off until switched on; every change needs admin. What the device offers there (actions, live values,
events) is in `docs/spec/benchlink.md`.

| Method and path | Body | Answer |
|---|---|---|
| `GET /api/benchlink` | | `{"benchlink": <benchlink>}` |
| `PUT /api/benchlink` | partial `<benchlink config>` | 200 `{"benchlink"}`; 401 without admin; 422 with a sentence; 409 while the Benchlink task is not running or a pairing runs; 500 when NVS could not store it (nothing changed) |
| `POST /api/benchlink/pair` | `{"link": "https://…/device/connect/pair#…"}` or `{"code": "1234 5678", "hub": "benchlink.example.com"}` | 202 `{"benchlink"}`: pairing runs, `pair` says how it goes; 401 without admin; 422 with a sentence (nothing was sent); 409 while one runs, or while the Benchlink task is not running; 503 without memory |

**Pairing** asks the hub for a device ID and a key with a link or code that works once (Benchlink's
`docs/PROTOCOL.md` 2.1). It waits up to 15 s for the hub in a task of its own. When it worked, address,
ID and key are stored together, Benchlink is switched on and connects; `off_after_s` stays. When not,
nothing changes. Meanwhile `PUT /api/benchlink` is refused with 409, and so is a restore of a backup
that holds Benchlink's settings (before any of it is applied). A restart that was asked for waits for the
pairing to end. If the power goes while the new connection is being stored, the controller may come up
without a key, and so with Benchlink off: pair again. The link, the code and the key are in no answer,
event, log or backup.

`<benchlink config>` (every key optional):
```json
{"enabled": true, "hub": "wss://benchlink.example.com", "device_id": "psu-rd6024", "key": "...",
 "off_after_s": null}
```
- `hub`: `wss://host[:port][/path]`, at most 200 characters. `https://` and a bare host name are
  stored as `wss://`, `http://` as `ws://` (not encrypted: for a test on the own network), without a
  trailing `/` (`bench::normalize_hub`).
- `device_id`: 1 to 64 lowercase letters, digits, `_` and `-`, starting with a letter or a digit.
- `key`: the device key, 8 to 128 visible ASCII characters. **Never sent back.** Left out keeps it,
  `""` removes it. It belongs to one hub and device ID: when either changes and no key comes with it,
  the stored one is removed, so it is never sent to another hub.
- `off_after_s`: whole seconds from 10 to 86400 without Benchlink after which the output is switched
  off, or `null` (the default): it goes on. The time counts from the moment the loss is noticed (at
  once without Wi-Fi or when the hub closes the connection, else after up to a minute), or
  from the controller's start or the last change of this setting when Benchlink was not reached since.
  The output goes off once per absence, whoever switched it on, and that ends a charge or a run. In
  Local mode the time does not count; it starts again afterwards.
- To forget the connection: `{"enabled": false, "hub": "", "device_id": "", "key": ""}`.
- A change is applied at once; a changed connection is closed and opened again.

`<benchlink>`:
```json
{"enabled": true, "hub": "wss://benchlink.example.com", "device_id": "psu-rd6024", "key_set": true,
 "off_after_s": null,
 "status": {"state": "connected", "text": "Connected to benchlink.example.com as psu-rd6024.",
            "since_ms": 81234, "connects": 1},
 "pair": {"state": "none", "text": "", "again": false}}
```
- `status.state`: `off`; `waiting` (for the Wi-Fi); `connecting`; `connected`; `error` (the last try
  failed or the connection was lost: `text` says why; the controller tries again by itself).
- `since_ms`: since when it is in this state (ms since boot), `null` before the first change.
  `connects`: successful connections since boot.

- `pair`: the last pairing since the start. `state`: `none`, `running`, `done` or `failed`; `text`: a
  sentence for the page; `again`: it failed, but the same link or code still works. A `PUT` that is
  accepted sets it back to `none`.

`<state>` and `/api/status` carry `"benchlink": {"enabled": bool, "connected": bool}` for the status
bar.

Commands run through the same calls as this API, as manual control, with the source "Benchlink" in
the events. **STOP** from Benchlink is `POST /api/stop`.

**Events:** `benchlink_connected` (info), `benchlink_disconnected` (warning: a connection was lost,
with the reason), `benchlink_failed` (warning: the first failed attempt after a start or a change;
then quiet until a connection succeeds), `benchlink_changed` (info, never the key),
`benchlink_action` (info: what somebody changed through Benchlink, and who, where no other event says so),
`benchlink_lost_off` (warning: the output was switched off after `off_after_s` and reads off; alarm,
once per absence: it is not confirmed off after 10 s, it is tried again every 10 s).

## Notifications (PLAN 5, `docs/spec/mqtt-notify.md` "Notifications")

| Method and path | Body | Answer |
|---|---|---|
| `GET /api/notify` | | `{"notify": <notify>}` |
| `PUT /api/notify` | partial `<notify config>` | 200 `{"notify"}`; 401 without admin; 422 with a sentence; 409 while notifications are not running; 500 when NVS could not store it |
| `POST /api/notify/test` | | admin; 200 `{"notify"}` with `test: "waiting"` on every channel that is on; 409 "Switch on ntfy or the webhook first: a test goes through every channel that is on." |

`<notify config>` (every key optional):
```json
{"ntfy": {"on": true, "server": "https://ntfy.sh", "topic": "rd6024-k3v9...", "token": "tk_..."},
 "webhook": {"on": true, "url": "http://homeassistant.local:8123/api/webhook/rd6024", "secret": "..."},
 "events": {"stop": false, "write_failed": true, "link_lost": null}}
```
- A channel that is **on** must pass the core's check (`notify::check_ntfy`,
  `notify::check_webhook`), with its sentence; an off channel keeps what was typed (within the
  lengths: server 190, topic 64, token 128, url 255, secret 128). A `server` of `""` is
  `https://ntfy.sh`. The `server` is sent back without admin, so it may never hold a user name or
  password: an `@` in it is refused with 422 whether the channel is on or off
  (`notify::check_ntfy_server_private`); the access token is for that.
- `token` and `secret` are never sent back: left out keeps them, `""` removes them.
- `events`: per known event `true` (send), `false` (do not), or `null` (the default). A choice
  equal to the default is stored as the default. At most 64 events can differ from the defaults.
  422 for a name the controller does not know.

`<notify>`:
```json
{"ntfy": {"on": true, "server": "https://ntfy.sh", "topic": "rd6024-k3v9...", "topic_set": true,
          "token_set": false,
          "sent": 12, "waiting": 0, "dropped": 0, "folded": 3,
          "test": "delivered", "test_error": null, "last_error": null},
 "webhook": {"on": false, "url": "", "url_set": false, "secret_set": false, "sent": 0, "waiting": 0, "dropped": 0,
             "folded": 0, "test": "none", "test_error": null, "last_error": null},
 "mqtt": {"enabled": true, "connected": true, "topic": "rd6024/1a2b3c/event"},
 "events": [{"name": "charge_done", "title": "Charge done", "level": "info", "default": true, "on": true}, ...],
 "device": "RD6024 (1a2b3c)"}
```
- `topic` and `url` work like passwords (anyone who knows a topic on ntfy.sh can read it; a Home
  Assistant webhook id is its only key): without admin they are `null`, and `topic_set` /
  `url_set` say whether one is set. The answers to `PUT` and `POST .../test` (admin) carry them.
- Counts since boot: `sent` (delivered), `waiting` (in the queue), `dropped` (given up after
  10 min of failures, pushed out of a full queue, or events the controller's event ring dropped
  before they could be read), `folded` (events folded into an "N more
  events" message by the rate limit of 6 a minute).
- `test`: `none`, `waiting`, `delivered`, `failed`; `test_error`: the HTTP client's sentence
  ("ntfy.sh refused it (HTTP 403): check the access token or the secret.", "No connection to
  ntfy.sh (no network, an unknown name, or nothing answers there).", or "It could not be sent
  within 30 s (no network?)."). `last_error`: the last failed try, `null` after a delivery. Its sentence names only the receiver's host and port (never a user name, password, path or query of the address), because it is readable without admin.
- `events`: every event the firmware knows (`notify::known_event`), in its order; `on` is what is
  sent now (the default rule and the owner's choice).
- `mqtt`: the `<root>/event` topic carries every event unfiltered while MQTT is on; the list does
  not apply to it.

**Events:** `notify_changed` (info: what changed, e.g. "Notifications: ntfy on; the events to
send changed.", never a token or a secret). A failed delivery raises no event (it would notify
about itself); it shows in `last_error` and the counts, and the next delivered message says how
many were dropped.

## Wi-Fi (VibraShock's Wi-Fi manager)

| Method and path | What |
|---|---|
| `GET /api/wifi` | `{"saved": [{"ssid", "enterprise": bool, "last_ok_utc", "wrong_password": bool, "connected": bool}], "sta": {...}, "ap": {..., "default_password": bool}, "reason": "plain text of the last disconnect", "tx_power_reduced": bool, "time_synced": bool, "mdns": {...}}` |
| `POST /api/wifi/scan` | 202; results via `GET /api/wifi/scan`: 200 with `[{"ssid", "rssi", "channel", "secure", "enterprise", "saved"}]` when done, 202 with `{"scanning": true, "results": [previous]}` while scanning |
| `POST /api/wifi/networks/<ssid>/connect` | connect to a saved network now, admin |
| `PUT /api/wifi/settings` | `{"ap_password"?, "mdns_shared"?}`, admin |
| `POST /api/wifi/networks` | `{"ssid", "password"?, "eap"?: {"method": "peap\|ttls", "identity", "username", "password"}}`, admin |
| `DELETE /api/wifi/networks/<ssid>` | admin |

## Firmware and system

| Method and path | What |
|---|---|
| `GET /api/info` | `{"name": "rd6024-controller", "version", "build", "idf", "chip", "flash_mb", "psram_mb", "device_id", "hostname", "partition": "ota_0", "ui_hash"}` |
| `POST /api/ota/upload` | raw body = the `.bin`; admin. Refused with 409 **before** the body is read while the output is on, or a charge or sequence owns it: network STOP cannot run during an upload. A whole upload may take at most 120 s. 200, then a reboot after 1.5 s. |
| `POST /api/ota/check` | 202; starts a check of GitHub Releases in the background |
| `GET /api/ota/check` | the last check: `{"state": "idle\|checking\|done\|error", "current", "latest", "newer": bool, "prerelease": bool, "prereleases": bool, "installable": bool, "size", "url", "error"}` (prerelease = `latest` is a pre-release; prereleases = the setting below; url = the release page; error = a sentence, e.g. when GitHub cannot be reached) |
| `PUT /api/ota/settings` | `{"prereleases": bool}`, admin; whether a check and an install also take GitHub pre-releases (default false: full releases only; not in the configuration backup). Forgets the last check. 409 while a check or an update runs. |
| `POST /api/ota/install` | `{"version"}` = the `latest` of the check, admin; 202; asks GitHub again and installs that version. If GitHub offers another one by then, nothing is installed and the status gets an error that says so. Progress in `GET /api/ota/status` |
| `GET /api/ota/status` | `{"state": "idle\|downloading\|writing\|done\|error", "progress": 0.42, "error": null, "source", "partition", "available"}` |
| `POST /api/time` | `{"unix_ms"}`: the browser's clock, used only while NTP has not synced |
| `GET /api/health` | `{"reset_reason", "boot_count", "last_crash": {"task", "pc", "backtrace"} \| null, "heap": {...}, "tasks": [...], "boot_stages_ms": {...}}` |
| `POST /api/system/reboot` | admin |
| `GET /api/config` | the whole configuration as JSON (backup; no passwords): `{"wifi": {"mdns_shared", "networks": [{"ssid", "enterprise"}]}, "psu": {"limits", "sim": {"enabled", "model", "load_ohms"}, "baud", "preset_names": {"1": "..."}}, "interfaces": <interfaces config>, "mqtt": <mqtt config without password and ca>, "benchlink": <benchlink config without the key>, "notify": <notify config without token and secret; events: every known event with its effective choice, so a restore brings back exactly this selection; without admin also without the ntfy topic, the webhook address and their "on">}` |
| `PUT /api/config` | restore; admin; applies limits, preset names, baud (reopens the UART) and sim, then `interfaces`, `mqtt`, `notify` and `benchlink` as their own PUTs would (each optional; the first refusal stops the restore with its status and sentence; Benchlink stays off when this controller has no key for that address and device ID). Secrets that are not in the backup stay as they are on this controller. 409 while a pairing with Benchlink runs, if the backup has `benchlink` (nothing is applied). |
| `GET /api/events?limit=100` | `[<event>...]`, newest first |
| `POST /api/sim` | `{"enabled": bool, "model"?: "RD6024", "load_ohms"?: 10}`, admin; switches to the simulated supply at runtime. 409 while the real output is on or unknown, or writes are still queued. In simulator mode STOP is still sent to a real supply on the UART as well. |

Unknown paths under `/api` answer a JSON 404.
