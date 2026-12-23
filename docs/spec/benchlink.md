# Benchlink: design and suggested changes

**Status: agreed with the owner (2026-12-23). The controller's side is built, with library 0.10.0, and
tested on a PC. First test on the board with a real hub and the real supply, with nothing connected:
2026-12-23 (see "How it will be tested").**

| Built | Version |
|---|---|
| The connection, its settings page, the setting for a lost connection, 44 actions (STOP is one of them), live values, events; releasing a STOP and resetting a protection as actions of their own (`explicit`) | 0.1.7 |
| Pairing with a link or a code of 8 digits (B7, [issue 24](https://github.com/angeeinstein/rd6024-controller/issues/24)), faster live values while somebody watches (B4), large buffers in the external memory (B8) | 0.1.8 |
| STOP answers with what the supply confirms (B1), `save_sequence` and whole programs in a call (B2), events that clear alarms (B3), `wait_until` beside other actions (B5), the panels for programs, charging and recordings (B9 to B11), lists and checks in the dashboard's forms (B12, B13), who asked (B15), ranges that follow the limits (B17), a link to the controller's page (B18) | 0.1.9 |

The code: `src/bench/bench_device.cpp` (actions, live values, events; portable),
`src/bench/bench_shapes.cpp` (the controller's answers in the form of Benchlink's panels),
`src/app/benchlink_service.cpp` (tasks, settings), `src/core/bench_rules.cpp` (the checks and the rule
for a lost connection), `test_bench/` (the tests).

Part A is what this controller will offer to Benchlink. Part B lists what should change in
Benchlink itself. All of them are handed over, in order of priority, as
[angeeinstein/benchlink#85](https://github.com/angeeinstein/benchlink/issues/85), and the Claude
Code session that works on Benchlink builds them. The issue is what counts from now on. Nothing in the
Benchlink repository is changed from here (D4).

It was written from Benchlink's code at commit `cf12c4b` (2026-12-22): the protocol, the ESP32
library 0.2.0, the hub and the dashboard.

## Part A: what the controller offers

### Connection

- **Settings › Benchlink**: paste a pairing link from the Benchlink dashboard, or type its code of 8
  digits and the address. By hand, the lines with the address, device ID and key work too. The page
  also shows the connection state, switches it off and forgets it. The key is stored in the
  controller, is never shown again and is not in the configuration backup.
- It runs in its own task. A slow or missing connection never holds up the supply, the charger or
  the web page.
- When the connection is lost, the output and everything running **go on by default**, because the
  charger and the programs supervise themselves in the controller. A setting can switch the output
  off after a chosen time instead. That "off" is given again every 10 s until the supply is read back
  as off, and the event says so only then. A lost connection is noticed at once without Wi-Fi or when
  the hub closes it, otherwise after up to a minute; the time counts from then. In Local mode it does
  not count, because somebody works at the front panel; it starts again afterwards.

### Rules that stay in the controller

- Every setpoint passes the same guard as everywhere else, with the same limits.
- **STOP** from Benchlink does exactly what the STOP button does: output off, everything ends, and
  the output stays locked until somebody releases it. It is given first, before anything else is
  looked at. The answer then waits up to 2 s for the supply: "the output is off, confirmed", or an error
  that says that STOP is active but the output is not known to be off.
- A STOP can be released only while the supply answers, reads "off", and nothing is still on its way to it.
- While a charge or a program controls the output, `set_output` is refused with a sentence that
  says why.
- **Releasing a STOP or a tripped protection** is always its own action, for people and AI agents
  alike. No other action does it on the way: `set_output` is refused while one is active, and says
  what is active and since when. After a release the output is still off; switching it on is a second
  action. Both are in the event list, with who did it. The supply itself forgets a trip at the next
  "output off"; the controller remembers it for Benchlink, so an "off" or a STOP is not a hidden reset.
  It ends with `reset_protection`, a reset from the web page or an instrument program, or when somebody switches the
  output on again there or at the supply.
- An action says "the output is off", "stored" or "reset" only once the supply was read back so, for up
  to 5 s. Otherwise the answer says that the supply has not confirmed it.
- A value that is not known is sent as "unknown", never as 0.
- **Who asked** is in the controller's events: "Benchlink (Claude)", or the person's login name. What
  has no event of its own (output on or off, a changed battery, a started program, …) gets one,
  `benchlink_action`. It stays in the controller: Benchlink has its own log.

### Actions

Who may use them: **free** (AI agents too), **ask first** (an AI agent only when you asked for
exactly this), **dashboard** (only a person). A person in the dashboard may always use all of them.

| Area | Actions | AI agents |
|---|---|---|
| Output | `get_status`, `set_output`, `set_protection` (OVP, OCP), `get_presets`, `save_preset`, `recall_preset`, `get_auto_off`, `set_auto_off` | free |
| | `emergency_stop` | always |
| | `release_stop`, `reset_protection` | ask first (Benchlink's level `explicit`), each an action of its own |
| Limits | `get_limits` | free |
| | `set_limits` | ask first |
| Charging | `list_charge_profiles`, `list_batteries`, `check_charge`, `get_charge_status`, `get_charge_history`, `stop_charge` | free |
| | `start_charge`, `save_battery`, `delete_battery` | ask first |
| Programs | `list_sequences`, `get_sequence`, `save_sequence`, `delete_sequence`, `check_sequence`, `run_sequence`, `run_constant_power`, `get_sequence_status`, `get_sequence_results`, `stop_sequence` | free |
| Recording | `list_recordings`, `start_recording`, `stop_recording`, `add_marker`, `get_recording_data`, `get_recording_csv`, `get_history` | free |
| | `delete_recording` | ask first |
| Waiting | `wait_until` (a charge, a program or the readings are done or settled; up to 280 s) | free |
| Supply and controller | `get_info`, `get_health` | free |
| | `set_supply_settings` (backlight, buzzer, output on at power-up, …) | ask first |
| | `check_update`, `install_update` (refused while the output is on) | dashboard |

A sweep is a program. `check_sequence` and `run_sequence` take a stored one (`sequence_id`) or a whole
program in the call (`program`), in the form of [automation.md](automation.md) "Program format".

**`wait_until`** changes nothing and runs beside the other actions. `what` is `charge_end`,
`program_end`, `output_off`, or a reading of `get_status` (`voltage_v`, `current_a`, `power_w`,
`battery_v`, `temp_probe_c`). A reading has `above`, `below` and/or `within` (its highest and lowest
value over `for_s` are at most this far apart), and `for_s` says how long it must hold. After `timeout_s`
(1 to 280, normally 60) it answers `"reached": false` and can be called again. A reading that is missing
or old never counts. A STOP or a protection that trips meanwhile ends the waiting for a reading.

**Answers in Benchlink's form** (`battery_charger/1`, `sequencer/1`, `recorder/1`, in its
`docs/traits/README.md`): times in seconds, `active` in each status, the results of a program as named
columns with units. The controller's own API is unchanged.

**Ranges** in the description (such as 0 to 30 V for `set_output`) end at the limits in force and follow
them at once. The guard checks every setpoint all the same.

**Not offered on purpose:**

- *Wi-Fi, MQTT, notification and interface settings:* they hold passwords, and one mistake cuts the
  connection they came in through. They stay on the controller's own page.
- *Calibration and the supply's boot loader:* never written by anything (hardware safety rules).
- *Raw SCPI:* it would go around the levels in the table, and it can do nothing the actions cannot.

### Live values and events

- Channels: `out1.v`, `out1.i`, `out1.p`, `out1.on`, `out1.v_set`, `out1.i_set`, `out1.cc`, `in.v`,
  `temp.int`, `temp.ext`, `bat.v`, `bat.ah`, `bat.wh`, `charge.soc`, `run.progress`. One sample a
  second, four a second while somebody watches (B4).
- Events: everything in the controller's own event list from "info" up, with the same names and
  levels, except `benchlink_*` ones about the connection and who asked. An event that ends a condition
  clears its alarm in the dashboard (B3): `protection_reset` clears `protection_tripped`,
  `stop_released` clears `stop`, `link_restored` clears `link_lost`, the start of a charge or a
  program clears how the last one ended, and so on. `protection_reset` comes only when the supply
  confirms the reset, or when somebody has switched the output on again. This is only a display and releases nothing.

## Part B: suggested changes in Benchlink

"Why" says what goes wrong or is missing without the change. The order is the suggested priority.

### Needed for a complete and honest integration

**B1. STOP reports what really happened (library).** `onEmergencyStop` takes a function without an
answer, and the library always replies "safe state applied". Here the "off" still has to travel to
the supply and be read back, which takes 0.1 to 0.4 s, and the supply may not answer at all.
Somebody pressing STOP must not be told it worked when it did not.
*Suggestion:* a second form, `onEmergencyStop([](Reply& r) {...})`, that may `defer()` and then
answer "output off, confirmed" or an error. The library answers with an error by itself after about
2 s. The existing form keeps working.

**B2. Structured arguments (library).** Actions can only take numbers, switches, text and choices.
A program, a battery and a charge request are structures with lists. The hub and the dashboard
already accept `object` and `array`.
*Suggestion:* `.object(name, schemaJson)` and `.array(name, schemaJson)`, with the schema passed
through as it is. The library checks the type, and the action checks the content.

**B3. Fields the protocol has but the library cannot set (library).** `category`, `access_min`,
`history` and `outputs` in the manifest, and `clears` in events. Without `clears`, an alarm such as
"protection tripped" stays on the dashboard after it has been reset.
*Suggestion:* one builder call for each, and a `clears` list for `event()`.

**B4. Live values (library).** Protocol section 3.12 exists in the PC agent and the Android app, not
in the ESP32 library, so the power panel would move only every 5 s.
*Suggestion:* announce `telemetry_live` in `hello` and follow the hub's `period_s` and `for_s`.

**B5. Actions that may run beside another one (protocol, hub, library).** The hub sends a device one
request at a time. While an AI agent waits for a program to finish (up to 5 minutes), nobody else
can change the output or stop the charge normally; only the emergency stop gets through.
*Suggestion:* `"concurrent": true` on an action in the manifest. The hub sends such a request at
once, outside the queue, at most two at a time per device. Everything else stays one after the
other. The library already has room for four open requests.

**B6. "Unknown" is shown as unknown (dashboard).** When a device sends `null` for `out1.on`, because
its supply does not answer, the power panel keeps showing the last ON or OFF and says "measured just
now" (`applyTelemetry` in `worker/src/panels.ts`).
*Suggestion:* `null` clears the switch, the mode and the setpoints to "–", as it already does for
voltage and current.

**B7. Pairing for own firmware (library, small text in the dashboard).** Phones and the PC agent pair
with a link that works once. An ESP32 needs the long key typed or copied. This controller has a web
page where a link can be pasted.
*Suggestion:* `benchlink::pair(platform, link, name, label)` in the library, which returns the
address, ID and key, and a line in **Add device** saying that own firmware can use the link too.

**B8. Memory (library).** Messages are built with the normal allocator. On an ESP32-S3 the scarce
memory is the internal one, and a manifest with 45 actions is about 25 to 30 KB, built as a document
and as text.
*Suggestion:* let the platform supply the allocator for the JSON documents and the big buffers, so
they go into external memory where there is some. Default: as today.

**B19. The rule for a lost connection (documents).** `docs/PROTOCOL.md` (section 8, point 6) and
`docs/DEVICE_SDK.md` say that every device goes to its safe state when the connection is lost. This
controller goes on, because the charger and the programs supervise themselves (decided by the owner).
*Suggestion:* the rule stays the default, with an exception for a device that supervises itself and
says in its description what it does when the connection is lost.

**B20. Who may reset a protection (documents, dashboard).** The roadmap sets `reset_protection` to
"only a person". The owner wants AI agents to be able to do it, as an action of its own.
*Suggestion:* `reset_protection` and `release_stop` may be `explicit`; the device chooses. "Only a
person" stays the suggestion for devices without this rule. The description of the trait says that a reset never switches the output on.

### Makes it good to use from the dashboard

**B9. `sequencer/1` as a real trait, with a panel.** The roadmap only sketches it. *Suggestion:* the
names in part A, a common status (`state`, `name`, `step`, `steps`, `progress`, `elapsed_s`,
`remaining_s`, `text`) and results as columns and rows. The panel: choose a program, check, start,
progress, stop, results as a table and a curve. The program's own format stays the device's.

**B10. `battery_charger/1`, with a panel.** New. *Suggestion:* the charging actions from part A and a
common status (`phase`, `text`, `v`, `i`, `ah`, `wh`, `soc`, `remaining_s`, `outcome`). The panel:
choose a battery, read the check, confirm, then phase, progress and STOP.

**B11. Files as results (protocol, hub, dashboard).** A recording as CSV can only be sent as text:
the dashboard shows it as a wall of text, and an AI agent gets the first 200,000 characters.
*Suggestion:* a content item `file` with a name and a type. The dashboard offers **Download**; an AI
agent gets the size and the first lines. With it a small `recorder/1` trait: list, start, stop, data.

**B12. Choices that come from the device (dashboard).** Which battery or program is meant depends on
what is stored in the device. In a form that is now a text field for an ID such as `b3`.
*Suggestion:* the hint `ui.options_from: {"action": "list_batteries", "items": "batteries",
"value": "id", "label": "name"}` on an argument; the form then shows a list.

**B13. A question that shows the check (dashboard).** For `confirm` the dashboard asks "Run
start_charge?" and lists the arguments. What a person must read before charging is "4 cells of NMC,
to 16.80 V at 2.50 A".
*Suggestion:* `"check_action": "check_charge"` on an action. The dashboard runs that one first with
the same arguments and shows its text in the question, or the refusal.

**B14. More in the power panel (trait `power_output/1`, dashboard).** All optional:
- `out1.cc` as a channel. Today the panel guesses CV or CC from the numbers.
- `locked` in the status, with a sentence: STOP is active, a charge controls the output, the front
  panel is in use. The panel shows it and offers **Release STOP** when the device has
  `release_stop`.
- `ovp` and `ocp` next to the setpoints.

**B15. Who asked (library).** The hub sends who made a request (`by`), but the library drops it.
*Suggestion:* `r.by()`. The controller's event list then says "Output on, by Claude".

### Nice to have

**B16. A shorter first answer for AI agents (hub).** `describe_device` returns every action with its
full schema, for 45 actions roughly 8,000 to 10,000 tokens each time. *Suggestion:* above about 20
actions, names and descriptions only, and the schemas on request
(`describe_device(device_id, actions: [...])`).

**B17. A new manifest without a new connection (protocol, hub, library).** Ranges depend on the
connected supply and on the limits. *Suggestion:* a `manifest` message from the device. Without it,
the controller reconnects, which works, but shows it offline for a moment.

**B18. A link to the device's own page (manifest, dashboard).** *Suggestion:* `local_url`, shown as
**Open its own page**. It only works in the same network.

### Considered and not suggested

- **The controller's whole web page through Benchlink.** It would bring every function at once, but
  as a second way around Benchlink's access levels and its log, and with much more traffic than the
  ESP32 should carry.

## Decided by the owner (2026-12-22)

- **AI agents may release a STOP and reset a protection**, but only as an explicit action of its own
  (level `explicit`: a separate, deliberate call).
  Most trips are a wrong setting or a short touch, and nobody should have to walk to the device for
  that.
- **The output goes on when Benchlink is gone**, with the setting to switch it off after a time.
- **All of B1 to B20 are wanted**, the most important first (2026-12-23).

## Open

- Is anything missing in the table, or in the wrong column?

## How it will be tested

- The part that translates between Benchlink and the controller is portable and runs on the PC
  against the simulated supply, checked by Benchlink's own test tool (`benchlink_agent.conform`) and
  by `test_bench/test_bench.py`: `cmake -S test_bench -B build/bench && cmake --build build/bench -j`,
  then `pip install websockets` and `python test_bench/test_bench.py`. CI runs both.
- On the board with the real hub and the real supply (RD6024, 0.1.9), nothing connected, at most 5 V and
  0.5 A, with the owner's OK, 2026-12-23. Passed: pairing, setpoints, on and off, a value above the limit
  refused, a whole program with its results and recording, a change during it refused, `wait_until`, STOP
  (confirmed by the supply), switching on refused during it, `release_stop` with the output off
  afterwards, the CSV file, and who asked in the events. The connection's task left 30 KB of its 40 KB
  unused. Found and fixed in 0.1.10: `get_status` did not say whether the supply is simulated
  (only `get_info` did, as its interface `sim`), and a program's
  recording had a step of 10 s. The second test (0.1.10, with an oscilloscope on the output) showed
  two more, fixed in 0.1.11: a recording read before its first 30 s were over came back empty, and a
  ramp went in steps of 0.57 s.
- Still open: Benchlink's test tool against the board, the rule for a lost connection, a tripped
  protection, a load, and a charge.
