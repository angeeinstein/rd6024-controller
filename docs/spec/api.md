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
| `POST /api/output` | `{"v_set"?, "i_set"?, "on"?}` | 200 `{"state": <state>}`; 422 when above a limit or the budget (limits in force are rounded down to the supply's register step); 409 when another owner holds the output, in Local mode, when STOP is latched, or when the link is not `ok`. Switching the output off always passes. |
| `POST /api/stop` | none | 200; the output goes off, every engine stops, `stop_latched` becomes true |
| `POST /api/stop/release` | none | 200; clears the latch; the output stays off |
| `POST /api/local` | `{"on": true\|false}` | 200; 409 when an engine owns the output, or while a STOP has not reached the supply yet |
| `POST /api/protection/reset` | none | 200; clears OVP/OCP/OTP; the output stays off |
| `PUT /api/protection` | `{"ovp"?, "ocp"?}` | Sets the supply's own OVP/OCP (M0, registers 82/83). OVP must be at least V set and within the model's range; OCP must be at least I set and at most 1.05 × the hardware maximum. 422 with a sentence otherwise. Event `protection_changed`. |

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
