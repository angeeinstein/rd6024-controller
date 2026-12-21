# MQTT, Home Assistant and notifications

Phase 6 (PLAN 5, 8.2): the controller tells the rest of the house what the supply does.
- **MQTT:** live values, the state and every event to a broker, with Home Assistant discovery,
  so the supply shows up in Home Assistant without writing YAML. Commands from MQTT are possible
  but off by default.
- **Notifications:** a message on the phone when something worth knowing happens: a charge is
  done, a program aborted, the supply stopped answering. Through **ntfy** (a phone app, ntfy.sh or
  a self-hosted server), a **webhook** (Home Assistant's webhook trigger, Node-RED, anything that
  takes a POST) and **MQTT** (an event topic that a Home Assistant automation can turn into a
  notification).

Browser notifications are not used: browsers allow them only on HTTPS pages, and the controller
serves plain HTTP on the local network. The UI keeps its toasts.

Where it is built: the portable core (`src/core`, tested on the PC) holds every rule and every
byte that goes out: `mqtt_topics`, `mqtt_payloads`, `mqtt_commands`, `ha_discovery`, `notify`,
`sha256`, `json_writer`. The firmware adds the esp-mqtt client, the HTTP client, NVS, the tasks
and the endpoints, and calls the core for everything it decides or sends.

## MQTT

### Connection
- **Broker:** `mqtt://host:1883` or `mqtts://host:8883`; user name and password (optional); TLS
  with the built-in CA bundle, or the broker's own CA certificate pasted in (PEM, for a
  self-signed Mosquitto). The password and the certificate are stored in NVS and never sent back
  by the API (`"password_set": true`).
- **Device id:** the last three bytes of the MAC in lowercase hex, `1a2b3c` (the same as in the
  host name `rd6024-1a2b3c`). Below, `<device id>` is this.
- **Client id:** `rd6024-<device id>`.
- **Topic root:** `rd6024/<device id>` by default. A root the owner sets is checked
  (`mqtt::check_root`), and refused with a sentence when it:
  - is empty or longer than 64 characters;
  - contains `+` or `#` (wildcards);
  - starts or ends with `/`, or has an empty level (`//`);
  - starts with `$` (those topics belong to the broker);
  - has anything but visible plain ASCII (no spaces, no control characters, no umlauts).
  The longest topic is then the root plus `/set/stop_release` (81 bytes).
- **Clean session:** on. No command waits at the broker while the controller is away.
- **Last will:** `<root>/status` = `offline` (retained, QoS 1); `online` (retained, QoS 1) right
  after connecting.
- **Reconnect** with back-off from 2 s to 60 s. After every (re)connect the status, the
  discovery (when on), the state, charge, run and recording are published again at once
  (`PublishTimer::reset()`), and `<root>/set/+` is subscribed again.
- **Off by default.** Turning it on, and every change, needs admin.

### What is published
| Topic | When | Retained | QoS | Payload |
|---|---|---|---|---|
| `<root>/status` | connect, last will | yes | 1 | `online` / `offline` |
| `<root>/state` | every 2 s while something changes, else every 30 s; a change of a major field at once | yes | 0 | the state (below) |
| `<root>/charge` | on change, at most every 5 s; a major change at once | yes | 0 | the charge summary (below) |
| `<root>/run` | the same | yes | 0 | the run summary (below) |
| `<root>/recording` | the same | yes | 0 | `state.recording` of the API, or `null` |
| `<root>/event` | every event, unfiltered | no | 1 | the API's `<event>` |

**Missing data is `null`, never 0.** Every key is always present, so a Home Assistant template
never meets an undefined key.

**When it is due** (`mqtt::PublishTimer`, time passed in): due when nothing was published since
the (re)connect, when a major field changed, when the payload changed (its CRC-32 differs) and
the minimum interval passed, or when the maximum interval passed.

| Topic | Minimum interval | Maximum interval (republish without change) | Major fields (published at once) |
|---|---|---|---|
| state | 2 s | 30 s | output on, CV/CC, protection, link, owner, STOP latched, Local, the limits |
| charge | 5 s | none | present, active, outcome, phase, reason, battery |
| run | 5 s | none | present, active, id, outcome, end, step |
| recording | 5 s | none | running or not, the recording's id |

The reason for each: a measurement that wobbles in its last digit would otherwise publish at the
poll rate (up to 10 Hz); 2 s is fast enough for a dashboard. 30 s keeps a retained topic fresh,
so a client sees that values still come. A start, an end or a change of phase is what an
automation waits for, so it does not wait.

**The state** (`mqtt::build_state`):
```json
{"on":true,"mode":"CV","v_set":12,"i_set":2,"v":11.998,"i":1.2034,"p":14.44,"v_in":36.12,
 "temp_int":31.5,"temp_ext":null,"ah":0.12,"wh":1.4,"protection":"none","link":"ok",
 "owner":"manual","stop_latched":false,"local":false,
 "limits":{"v_max":60,"i_max":24,"p_max":1440}}
```
- `mode`: `OFF` while the output is off, `CV`/`CC` while on, `null` when not known (as
  `state.out.mode` in the API).
- `protection`: `none`, `OVP`, `OCP`, `other`, `null`. `link`: `ok`, `stale`, `lost`, `local`,
  `none`. `owner`: `manual`, `charger`, `sequence`, `remote`.
- `limits`: the limits in force; each `null` while the model is not known.
- Decimals as in the API: `v_set`, `v`, `p` 3; `i_set`, `i` 4; `v_in` 2; temperatures 1; `ah`, `wh`
  3; limits 3, 4, 2. Numbers are written without trailing zeros (`12`, not `12.000`).
- The state is flat on purpose (not the API's nested `<state>`): the charge, the run and the
  recording have their own topics, and a flat object keeps every Home Assistant template short.

**The charge summary** (`mqtt::build_charge`): the running session, or the last one since boot (as
`GET /api/charge`).
```json
{"active":true,"outcome":"running","phase":"cc","phase_name":"constant current",
 "battery":"Drone pack 1","profile":"Li-ion NMC 4.20 V","reason":null,
 "text":"Charging at 2.50 A (constant current) up to 16.80 V.","soc_pct":48.3,"v":15.9,"i":2.5,
 "temp":null,"ah":0.86,"wh":13.4,"elapsed_s":1234,"remaining_s":3101}
```
- With no session since boot it is still an object: `"active":false` and every other value
  `null`, so `value_json.phase` is defined for Home Assistant.
- `active`: the session owns the output (running or ending). `outcome`: `running`, `done`,
  `aborted`. `reason`: `done_reason` or `abort_reason` once it ended. `soc_pct`: the state of
  charge in percent (1 decimal). `elapsed_s` and `remaining_s`: whole seconds.

**The run summary** (`mqtt::build_run`): the running program or constant power, or the last one
since boot.
```json
{"active":true,"id":2718281828,"kind":"program","name":"Burn-in cycle","outcome":"running",
 "end":null,"text":"Step 4 of 12 (hold 50 s), pass 3 of 10.","step":4,"steps":12,
 "step_kind":"hold","target_w":null,"v_set":12,"i_set":2,"v":11.98,"i":1.2,"p":14.4,
 "ah":0.12,"wh":1.4,"elapsed_s":123}
```
- `step` counts from 1, as messages and result rows do (the API's `step.index` counts from 0).
- `active`: `running`, `finishing` or `ending`. `end`: the `AutoEnd` key once decided.
- With no run since boot: `"active":false` and every other value `null`.

**The recording** (`mqtt::build_recording`): `null`, or
`{"id":"r12","name":"Bench test","source":"manual","elapsed_s":61.5,"bytes":4096,"left_s":23400,"step_s":0.2}`.

**An event** (`mqtt::build_event`): exactly the API's `<event>`,
`{"id":17,"t_ms":1000,"utc":null,"level":"warning","name":"setpoint_refused","text":"12.5 V is above the limit of 12 V."}`.

**Sizes:** every payload fits its buffer even when every byte of a name (48 bytes) or a sentence
(159 bytes) must be escaped as `\u00XX`: state 512, charge 2048, run 1536, recording 768, event
1280 bytes (`mqtt::k*Max`). Text that is not valid UTF-8 is written as U+FFFD, so a strict JSON
reader (Home Assistant's) never refuses a payload.

### Home Assistant discovery
Under `<prefix>/<component>/rd6024_<device id>/<object>/config` (retained, QoS 1); the prefix is
`homeassistant` by default and follows the topic root's rules. One device:
- `identifiers`: `["rd6024_<device id>"]`; `name`: `RD6024 (<device id>)` (or the name the owner
  set); `manufacturer`: `Riden`; `model`: the detected model, `RD60xx` until it is known;
  `sw_version`: the controller's firmware; `hw_version`: the supply's own firmware (`1.36`), left
  out while not known; `configuration_url`: the web UI, left out unless it is a valid http(s)
  URL (Home Assistant refuses the whole config otherwise).
- Every entity: `unique_id` `rd6024_<device id>_<object>` (stable: it never changes with the
  name, the root or the model), availability on `<root>/status` (the default payloads
  `online`/`offline` are ours), and an `origin` block (`rd6024-controller`, the version, the
  repository as `support_url`).
- **A stale reading never looks current** (`ha::link_gated`): the readings of the supply and the
  commands that act on them (`v`, `i`, `p`, `v_set`, `i_set`, `v_in`, `temp_int`, `temp_ext`,
  `ah`, `wh`, `output_on`, `cc`, `protection`, the `output` switch and the two numbers) have a
  second availability entry, `<root>/state` with the template
  `{{ 'online' if value_json.link == 'ok' else 'offline' }}`, and `availability_mode` `all`: they
  are unavailable in Home Assistant while the supply link is `stale`, `lost`, `local` or `none`.
  The others keep `availability_topic` `<root>/status` alone: the link itself (`link`,
  `link_ok`), `stop_latched` (the controller's own state), the charge, run and recording entities,
  and the STOP and Release STOP buttons (STOP always works).

| Object | Component | Name | Topic | device_class | state_class | Unit | Template |
|---|---|---|---|---|---|---|---|
| `v` | sensor | Output voltage | state | voltage | measurement | V | `{{ value_json.v }}` |
| `i` | sensor | Output current | state | current | measurement | A | `{{ value_json.i }}` |
| `p` | sensor | Output power | state | power | measurement | W | `{{ value_json.p }}` |
| `v_set` | sensor | Voltage set | state | voltage | measurement | V | `{{ value_json.v_set }}` |
| `i_set` | sensor | Current set | state | current | measurement | A | `{{ value_json.i_set }}` |
| `v_in` | sensor (diagnostic) | Input voltage | state | voltage | measurement | V | `{{ value_json.v_in }}` |
| `temp_int` | sensor (diagnostic) | Internal temperature | state | temperature | measurement | °C | `{{ value_json.temp_int }}` |
| `temp_ext` | sensor | Probe temperature | state | temperature | measurement | °C | `{{ value_json.temp_ext }}` |
| `ah` | sensor | Charge counter | state | – | total_increasing | Ah | `{{ value_json.ah }}` |
| `wh` | sensor | Energy counter | state | energy | total_increasing | Wh | `{{ value_json.wh }}` |
| `charge_phase` | sensor | Charge phase | charge | – | – | – | `{{ value_json.phase or 'none' }}`; the summary as attributes |
| `charge_soc` | sensor | Battery state of charge | charge | battery | measurement | % | `{{ value_json.soc_pct }}` |
| `charge_remaining` | sensor | Charge time left | charge | duration | – | s | `{{ value_json.remaining_s }}` |
| `run_step` | sensor | Program step | run | – | – | – | "4 of 12", `none` without a run; the summary as attributes |
| `link` | sensor (diagnostic) | Supply link | state | enum (`ok`, `stale`, `lost`, `local`, `none`) | – | – | `{{ value_json.link }}` |
| `output_on` | binary_sensor | Output on | state | power | | | `on` |
| `cc` | binary_sensor | Constant current | state | – | | | `mode == 'CC'` |
| `protection` | binary_sensor | Protection tripped | state | problem | | | `protection != 'none'` |
| `stop_latched` | binary_sensor | STOP latched | state | – | | | `stop_latched` |
| `link_ok` | binary_sensor (diagnostic) | Supply connected | state | connectivity | | | `link == 'ok'` |
| `charging` | binary_sensor | Charging | charge | battery_charging | | | `active` |
| `recording` | binary_sensor | Recording | recording | running | | | the payload is not `null` |
| `output` | switch (commands on) | Output | state, `set/output` | switch | | | `ON`/`OFF` |
| `v_set_cmd` | number (commands on, limits known) | Set voltage | state, `set/v_set` | voltage | | V | min 0, max V max in force, step the supply's V step, mode box |
| `i_set_cmd` | number (commands on, limits known) | Set current | state, `set/i_set` | current | | A | min 0, max I max in force, step the supply's I step, mode box |
| `stop` | button (always) | STOP | `set/stop` | – | | | `payload_press` `PRESS` |
| `stop_release` | button (commands on) | Release STOP | `set/stop_release` | – | | | `PRESS` |

- **Missing values:** a JSON `null` renders as `None` in a Jinja template, which Home Assistant
  takes as "unknown" for numeric sensors, binary sensors, switches and numbers (their
  `payload_reset` default). Text sensors would show `None` as text, so `charge_phase` and
  `run_step` render the word `none` (no charge, no run: a fact, not a missing value). The
  binary sensors' templates render `None` explicitly when the value is `null`.
- `ah` and `wh` are `total_increasing`: the supply's counters start again at 0, which Home
  Assistant takes as a reset. `wh` can feed the energy dashboard.
- **STOP is always there:** even with commands off the STOP button is published and works, as
  STOP always does (CLAUDE.md). Commands (switch, numbers, buttons) are sent with QoS 1.
- The numbers wait until the model is known (min and max come from the limits in force). The
  discovery is published again whenever `ha::discovery_digest()` changes: the limits, the
  commands setting, the model, the versions, the root, the prefix, the name or the URL.
- **Home Assistant restarts:** the controller subscribes to `<prefix>/status`; on `online`
  (`ha::is_birth`) it publishes the discovery and the state again.
- **Removal:** an entity that is no longer wanted (commands switched off) gets an empty retained
  config (a message without payload), which removes it. When discovery or MQTT is switched off,
  every config is removed the same way before the client disconnects (at most 3 s in all, and
  only while connected). `ha::plan` decides per entity: a config, a removal, or nothing when the
  config could not be built, so a removal never carries a payload and a failed build never
  removes an entity.
- Each config is at most 1176 bytes (a 64-byte root and a 48-byte name that is all quotes), about 800 usually; the buffer is 1280 (`ha::kConfigMax`).

### Commands (off by default)
| Topic | Payload | Accepted with commands off | Accepted retained |
|---|---|---|---|
| `<root>/set/output` | `ON` or `OFF` (exactly, in capitals) | `OFF` only | `OFF` only |
| `<root>/set/v_set` | a number in V | no | no |
| `<root>/set/i_set` | a number in A | no | no |
| `<root>/set/stop` | anything, even empty | yes | yes |
| `<root>/set/stop_release` | `PRESS` | no | no |

- **Strict numbers:** JSON number syntax, nothing before or after (no spaces, no unit, no comma),
  at most 24 characters, finite, at most 10⁶ in size and not negative. `-0` is 0.
- **Retained messages** (the broker hands out a stored message when the controller subscribes)
  are refused unless the command only makes the supply safer: a stored `ON` must never switch
  the output on at the next connect. A retained `set/output OFF` or `set/stop` is accepted and
  therefore runs again at **every** connect; each time the event `mqtt_retained` (warning) says
  so and how to clear it: publish an empty retained message to that topic (for `set/stop` that
  presses STOP once more, as any message there does).
- **STOP always works:** any payload, retained or not, commands on or off. The firmware runs it in
  esp-mqtt's event handler itself, as the message arrives (`psu_service_stop` is lock-free): it
  never waits behind a queue, a busy task or a change of the settings.
- **No late commands** (`mqtt::check_age`): `set/output ON`, `set/v_set`, `set/i_set` and
  `set/stop_release` that waited more than 2 s between their arrival and their turn are refused
  ("Ignored a late output ON command: it waited more than 2 s to run, so it may no longer be
  meant. Send it again."). `set/output OFF` and STOP always run.
- **STOP always wins** (`mqtt::check_stop_order`): a command that arrived before a STOP (from any
  source: MQTT, the web UI, the button, an instrument interface, a charge or run that latched it)
  but would run after it is refused ("Ignored a stop_release command that arrived before a STOP:
  STOP always wins. Send it again if it is still meant."). Because STOP runs at once in the
  handler, a `set/stop_release` or `set/output ON` still waiting in the queue would otherwise undo
  it. The firmware takes `psu_service_stop_seq()` on arrival and compares it at run time.
  `set/output OFF` and STOP still run.
- An accepted command goes through the guard **exactly as the web UI's request**: source
  `manual` (an MQTT client is one more screen of manual control; `remote` is benchlink's, which
  takes ownership of the output first). The firmware calls the same path as `POST /api/output`,
  so `set/output OFF` also ends a charge or a run that owns the output, and a value above a limit
  is refused with the usual `setpoint_refused` event, which is published on `<root>/event`.
  `set/stop` is `POST /api/stop`, `set/stop_release` is `POST /api/stop/release`.
- A command the parser refuses (commands off, retained, a bad payload, an unknown `set/...`
  topic) raises `mqtt_command_refused` (warning) with the parser's sentence, for example "MQTT
  commands are off: only set/output OFF and set/stop are accepted. An admin can turn them on in
  the MQTT settings." Topics that are not under `<root>/set/` are ignored without a word. At most
  one such event per command topic every 10 s and at most one every 2 s in all; the next event
  says how many were refused in between.
- Subscription: `<root>/set/+`, QoS 1. If the broker refuses it (its access rules), the status
  says so and the event `mqtt_subscribe_failed` (warning) is raised: commands and STOP over MQTT
  then cannot arrive.

## Notifications

### Channels
- **ntfy:** server URL (default `https://ntfy.sh`; `http(s)://host[:port][/path]`, at most 190
  characters, no query), topic (1 to 64 of `A–Z a–z 0–9 _ -`, as ntfy allows), optional access
  token (plain text without spaces, at most 128 characters).
- **Webhook:** an `http(s)://` URL (at most 255 characters, no spaces) and an optional secret
  (at most 128 characters) that signs the body.
- **MQTT:** the `<root>/event` topic (above) is always there while MQTT is on. It carries every
  event: the filter, the rate limit and the queue below are for ntfy and the webhook only (an
  MQTT client filters for itself, and the broker queues for it).
Tokens and secrets are stored in NVS and never sent back.

### What is sent
A list of event names, each on or off. **On by default:**
- `charge_done`, `charge_aborted`, `charge_resume_refused`, `program_done`, `program_aborted`,
  `program_resume_refused`, `power_done`, `power_aborted`, `power_resume_refused`,
  `autooff_fired`, `protection_tripped`, `link_lost`, `stop`, `recording_full`,
  `recording_error`;
- every `*_off_unconfirmed` (`charge_`, `program_`, `power_`) and `autooff_unconfirmed`;
- **every event of level alarm**, also one this list does not name (`model_unknown`,
  `output_on_during_stop`, `button_stuck`, a future alarm).

Everything else is off by default. The owner's choice per event overrides the default either way
(also for an alarm). The choices are stored as text, `+write_failed,-stop` (at most 64 entries;
`notify::Filter::to_text`/`from_text`). The API lists every known event with its title, its usual
level and its default (`notify::known_event`).

A **test** button sends "Test from RD6024: notifications reach you on this channel." through every
channel that is on, and says per channel whether it was delivered (`waiting`, `delivered`,
`failed`, with the HTTP client's sentence). A test goes before everything that waits, is tried
once, and counts as failed when it was not sent within 30 s. The filter and the rate limit do not
apply to it.

### The message
| | ntfy | Webhook |
|---|---|---|
| Request | `POST <server>/<topic>` | `POST <url>` |
| Title | header `X-Title: <device name>: <event title>` ("RD6024 (1a2b3c): Charge done") | `"title"` |
| Text | the body (`text/plain; charset=utf-8`): the event's sentence | `"text"` |
| Priority | header `X-Priority`: alarm `high`, warning `default`, info `low` | `"level"` |
| Tags | header `X-Tags`: an emoji and the event name, `rotating_light,protection_tripped` | `"name"` |
| Link | header `X-Click`: the web UI, when its address is known | `"url"` |
| Auth | header `Authorization: Bearer <token>`, when set | header `X-RD6024-Signature`, when a secret is set |

- **Titles:** each known event has one ("Protection tripped", "Supply not answering", "Charge
  done"); an unknown one takes its level ("Alarm", "Warning", "Note").
- **Emoji tags:** alarm `rotating_light`, warning `warning`, info `information_source`; a few
  events have their own (`white_check_mark` for done and auto-off, `battery` for charge info,
  `octagonal_sign` for STOP, `electric_plug` for link lost), except at level alarm. A test has
  `test_tube`.
- **Header text:** a title that is not plain ASCII (an umlaut in the device name, `°C`) is sent
  RFC 2047 encoded (`=?UTF-8?B?...?=`), which ntfy decodes; control characters become spaces, so
  no text can add a header. The title is cut at 120 bytes before the encoding.
- **The webhook body** is the `<event>` JSON plus the device, the UI link, the title and the
  counts:
  ```json
  {"device":"RD6024 (1a2b3c)","device_id":"1a2b3c","url":"http://192.168.1.50/","kind":"event",
   "id":17,"t_ms":1000,"utc":"2026-12-18T10:00:00Z","level":"alarm","name":"protection_tripped",
   "title":"Protection tripped","text":"OCP tripped at 2.5 A.","count":1,"dropped":0}
  ```
  `kind`: `event`, `more` (a fold, below) or `test`; `id` is `null` for `more` and `test`;
  `count`: the events it stands for (1, N, 0 for a test); `dropped`: messages on this channel
  that were given up since the last delivered one. Headers: `Content-Type: application/json`,
  `X-RD6024-Event: <name>`, and with a secret
  `X-RD6024-Signature: sha256=<HMAC-SHA256 of the exact body bytes, keyed with the secret, 64 lowercase hex digits>`.
  A receiver computes the same HMAC over the raw body and compares.

### Rate limit
At most **6 messages a minute per channel** (any 60 s window, counted when a message is queued).
Events beyond that are folded: counted, the highest level and the newest kept. As soon as the
window has room again, one message goes out instead of them, title "7 more events", text
"…and 7 more events within a minute; the event log has them all. The newest: <title>: <text>",
at the highest folded level. A single folded event goes out as itself. While events are folded,
a new one joins them, so the order is kept. The fold message takes a place in the window.

### Delivery
- **One queue of 16 messages** for both channels; a message waits for each channel it is for, and
  each channel sends its messages in order, one at a time.
- **Retry:** after a failure the next try is 2 s later, then 10 s, then every 60 s. A message is
  given up when its next try would be more than 10 min after it was queued, or when it waited 10
  min without being tried (network down).
- **Full queue:** the oldest message of the lowest level makes room; a new message lower than
  everything waiting is dropped itself. A message being sent is never pushed out.
- **Never silently:** every message given up or pushed out is counted per channel (`dropped`),
  and the next message that gets through on that channel says so: "(2 earlier messages could not
  be delivered and were dropped.)" (ntfy) or `"dropped": 2` (webhook).
- **Never blocking:** the queue is a state machine in fixed memory with time passed in
  (`notify::Queue`); every call is bounded work. Only the sending task waits for the network; the
  psu task, STOP and the web server only add to the queue.
- Turning a channel off removes its waiting messages (not counted as dropped).

## API
The endpoints are in `docs/spec/api.md`, sections "MQTT" and "Notifications": `GET`/`PUT
/api/mqtt`, `GET`/`PUT /api/notify`, `POST /api/notify/test`, and `"mqtt": {"enabled",
"connected"}` in `<state>` and `/api/status`.

## Firmware
- `src/app/mqtt_service.cpp` (the header is `mqtt_service.h`: ESP-IDF's esp-mqtt already has a
  `mqtt_client.h`): one task, PSRAM stack, owns the esp-mqtt client. esp-mqtt's own task (internal
  RAM, 6 KB, the TLS handshake) runs STOP itself (it matches `<root>/set/stop`, set before the
  client starts) and otherwise only copies: connection events in their order (a connect and a loss
  in one tick are replayed in that order, so the controller reconnects), SUBACK failures, and the
  other incoming messages with their arrival time (a queue of 8; a full queue drops the message
  and counts it as refused). Reconnects are ours (esp-mqtt's auto reconnect is off): 2 s, doubled
  per failure up to 60 s, at once when the Wi-Fi comes back. Before a connected client is replaced
  (another broker, user, password or certificate) it publishes `offline` there; with a new root it
  clears the old root's retained topics instead.
- Every publish goes into esp-mqtt's outbox (`esp_mqtt_client_enqueue`, also QoS 0), which is in
  PSRAM (`CONFIG_MQTT_OUTBOX_DATA_ON_EXTERNAL_MEMORY`), and esp-mqtt's task sends it: a stalled
  socket never blocks the MQTT task. esp-mqtt sends one queued message per loop and polls for
  incoming data in between; `CONFIG_MQTT_POLL_READ_TIMEOUT_MS` is 20 ms (default 1000), so up to
  50 messages a second go out. The discovery walk and event bursts are paced to keep the outbox
  under 6 KB (limit 16 KB). Events: from the oldest in the ring at boot (so the boot's own alarms
  go out), and none older than 5 min (after a long disconnect they are in the event log only).
- `src/app/notifier.cpp`: one sending task, PSRAM stack, esp_http_client with the CA bundle for
  https, 10 s per try, no redirects. The core's `Notifier` lives in PSRAM under a mutex; the API
  reads and changes it there, the task sends outside the lock. It reads the event ring from the
  oldest event at boot; events the ring dropped before they were read are counted as dropped on
  every channel that is on (`Queue::lost`), so the next message says so. A send whose channel was
  switched off meanwhile ends as `stale`: no error is recorded for it.
- The ntfy topic and the webhook address work like passwords (anyone who knows a topic on ntfy.sh
  can read it; a Home Assistant webhook id is its only key): `GET /api/notify` and the backup show
  them only with admin.
- A PUT writes the secrets, the event choices and then the settings; when a later write fails,
  the earlier ones are written back as they were, so a 500 means nothing changed.
- `src/app/psu_mqtt.h`: the typed snapshot of the psu service for the payloads and discovery.
- NVS: `mqtt/cfg`, `mqtt/pass`, `mqtt/ca`, `notify/cfg`, `notify/ntfy_token`, `notify/wh_secret`,
  `notify/events` (`src/app/store.h`).
- Not done yet: a device name the owner sets (Home Assistant and the messages use
  "RD6024 (<device id>)"); the removal of the discovery configs when MQTT is switched off while
  the broker is not reachable (they stay until the next connection with discovery on, or until
  removed in Home Assistant).
