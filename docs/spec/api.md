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
    cannot block the others);
  - 503 means the supply's write queue is full.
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
  "fw": {"version": "0.1.0", "ui_hash": "a1b2c3d4e5f6"},
  "wifi": {"sta": {"connected": true, "ssid": "home", "rssi": -61, "ip": "192.168.1.50"},
           "ap": {"ssid": "RD6024-1A2B3C", "ip": "192.168.4.1", "clients": 0}},
  "psu": {"link": "ok", "model": "RD6024", "firmware": "1.36", "sim": false},
  "out": {"on": false, "mode": "OFF", "v_set": 5.0, "i_set": 1.0, "v": 0.0, "i": 0.0, "p": 0.0},
  "owner": "manual",
  "stop_latched": false,
  "local": false,
  "admin": false,
  "security": {"default_pin": true, "default_ap_password": true},
  "sd": null,
  "heap": {"internal_free": 123456, "psram_free": 7654321}
}
```

`security` lists defaults still in use. The UI shows a warning until they are changed (can-tool).

| Field | Values |
|---|---|
| `psu.link` | `ok` (answers), `stale` (no good answer for over 1 s), `lost` (none for over 5 s), `local` (Local mode: no traffic on purpose), `none` (no supply found since boot) |
| `out.mode` | `CV`, `CC`, `OFF`, or `null` when unknown |
| `owner` | `manual`, `charger`, `sequence`, `remote` (benchlink) |
| `charge` | see "Battery charging": the running session, or `null` |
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
    `available_w` limits V set × I set;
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
| `PUT /api/protection` | `{"ovp"?, "ocp"?}` | Sets the supply's own OVP/OCP (M0, registers 82/83). OVP must be at least V set and within the model's range; OCP must be at least I set and at most 1.05 × the hardware maximum. 422 with a sentence otherwise; 409 while a charge owns the output (it sets them itself). Event `protection_changed`. |

STOP is idempotent. A second STOP within 2 s, or while already latched (for example the same
click over WS and REST), raises no second event; the answer is still 200.

## Supply

| Method and path | What |
|---|---|
| `GET /api/supply` | `{"info": {"model", "model_id", "serial", "firmware", "interface": "ttl"\|"sim"}, "settings": {...}, "presets": [{"n": 1, "v", "i", "ovp", "ocp", "name" (or null)}...], "calibration": {"raw": [8 values], "first_register": 55} or null (read only), "modbus": {"baud", "rate_hz", "ok", "transport_ok", "errors": {"timeout", "crc", "exception", "frame"}, "latency_ms_median", "latency_ms_p95"}}` |
| `PUT /api/supply/settings` | 409 for `boot_power` or `take_out` on while STOP is latched (they would switch the output on later). Partial settings object: `backlight` (0–5), `buzzer`, `boot_power`, `take_ok`, `take_out`, `logo` (booleans), `language` (raw number from register 71: 0 = English, 1 = Chinese; others unverified), and later `max_power`, `update_rate`, `cutoff_current`, `cutoff_temp`, `temp_unit` (once the registers are known) |
| `PUT /api/supply/presets/<n>` | `{"v", "i", "ovp", "ocp", "name"?}`, n = 1..9 |
| `POST /api/supply/presets/<n>/recall` | applies preset n through the guard. 409 while a changed preset has not been read back from the supply yet (the guard must check the values that will be recalled) |
| `POST /api/supply/clock/sync` | sets the supply's clock from the controller's |

## Limits and admin

- `GET /api/limits` returns `{"v_max", "i_max", "p_max", "hardware": {"v_max", "i_max", "p_max"}, "user": {"v_max", "i_max", "p_max"}, "budget"}`.
  - `user` holds the owner's own limits; `null` means the hardware value applies.
  - The limits in force are the minimum of the two, per field.
- `PUT /api/limits` takes `{"v_max"?, "i_max"?, "p_max"?}`. It needs admin; setpoints above
  new, lower limits are lowered; it raises the event `limits_changed`.
  - A number sets the owner's limit.
  - `null` removes it, so the supply's rating applies again.
  - A missing key leaves that limit unchanged.
- `POST /api/admin/unlock` takes `{"pin": "1234"}` and answers 200
  `{"admin": true, "expires_s": 600}` with an `HttpOnly` session cookie, or 401.
- `POST /api/admin/lock` ends the admin session.
- `POST /api/admin/pin` takes `{"old", "new"}` and changes the PIN.
- Five wrong PINs in a row give 429 and a lockout of 30 s, doubling with every further round up
  to 15 min; a correct PIN resets it. Changing the PIN ends every other admin session. The PIN
  is 4–12 digits. The unlock answer also carries `default_pin: bool`.
- Admin is needed for: limits, Wi-Fi changes, OTA, configuration restore, reboot, the debug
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
| `POST /api/charge/start` | `<charge request>` | 200 `{"charge": <charge>}`; 422 `{"error", "check": <check>}` when the check refuses; otherwise as for check |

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
| `GET /api/ota/check` | the last check: `{"state": "idle\|checking\|done\|error", "current", "latest", "newer": bool, "installable": bool, "size", "url", "error"}` (url = the release page; error = a sentence, e.g. when GitHub cannot be reached) |
| `POST /api/ota/install` | admin; 202; installs `latest`; progress in `GET /api/ota/status` |
| `GET /api/ota/status` | `{"state": "idle\|downloading\|writing\|done\|error", "progress": 0.42, "error": null, "source", "partition", "available"}` |
| `POST /api/time` | `{"unix_ms"}`: the browser's clock, used only while NTP has not synced |
| `GET /api/health` | `{"reset_reason", "boot_count", "last_crash": {"task", "pc", "backtrace"} \| null, "heap": {...}, "tasks": [...], "boot_stages_ms": {...}}` |
| `POST /api/system/reboot` | admin |
| `GET /api/config` | the whole configuration as JSON (backup; no passwords): `{"wifi": {"mdns_shared", "networks": [{"ssid", "enterprise"}]}, "psu": {"limits", "sim": {"enabled", "model", "load_ohms"}, "baud", "preset_names": {"1": "..."}}}` |
| `PUT /api/config` | restore; admin; applies limits, preset names, baud (reopens the UART) and sim |
| `GET /api/events?limit=100` | `[<event>...]`, newest first |
| `POST /api/sim` | `{"enabled": bool, "model"?: "RD6024", "load_ohms"?: 10}`, admin; switches to the simulated supply at runtime. 409 while the real output is on or unknown, or writes are still queued. In simulator mode STOP is still sent to a real supply on the UART as well. |

Unknown paths under `/api` answer a JSON 404.
