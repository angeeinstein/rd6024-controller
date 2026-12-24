# Automation: programs, constant power, auto-off

This is the reference for what the controller can do on its own beyond the front panel (PLAN
section 5): **programs** (sequences of steps, which also cover ramps, soft start, timed output and
sweeps), **constant power**, and the **auto-off watcher** for manual mode. It says what each engine
takes, what it does, how each run ends and with which sentence, the numbers and why, and what the
supply does if the controller stops in the middle. Charging has its own reference,
[charging.md](charging.md); the safety around a run is the same code as around a charge.

Contents: [Files](#files) · [The three engines](#the-three-engines) · [The numbers](#the-numbers) ·
[Program format](#program-format) · [Rules](#rules) · [What the runner does](#what-the-runner-does) ·
[Ends](#how-a-run-ends) · [Builders](#builders-the-short-programs) · [Sweeps](#sweeps-and-the-result-table) ·
[Constant power](#constant-power) · [Auto-off](#auto-off-in-manual-mode) · [The session](#the-session-around-a-run) ·
[If the controller stops](#if-the-controller-stops-in-the-middle) · [Examples](#example-programs) ·
[Not tested yet](#what-needs-the-real-supply)

## Files

| File | What it is |
|---|---|
| `programs/*.json` | Example programs, checked by `test_host/test_program.cpp` (each must be valid and fit an RD6024 with a 100 W budget), and built into the firmware as the built-in programs (`tools/gen_programs.py` writes `src/core/programs_builtin.inc`; `src/core/program_builtin.h` reads it). |
| `src/core/program.h` | The program format: `Program`, `Step`, `parse_program()`, `validate_program()` (the one authoritative check), `check_program_supply()`, `write_program_json()`, the builders, the result table. |
| `src/core/sequencer.h` | The program runner. |
| `src/core/regulator.h` | Constant power. |
| `src/core/auto_off.h` | The auto-off watcher for manual mode. |
| `src/core/automation.h` | What the three share: the reading, conditions, Ah/Wh counting, the checks every tick, ends and status. |
| `src/core/automation_session.h` | A run from start to the confirmed end: ownership, writes, read-back, the end, the marker. |
| `src/core/session_core.h` | The part every session shares, the charge session too: the read-back check, the front-panel latch, the commit wait, the end with its STOP write, deadline and STOP latch. |
| `src/core/json_reader.h` | A small JSON reader without heap, so that the core can read programs on the PC and in the firmware alike. |
| `src/core/sim_loads.h` | A lamp, a Peltier element and a diode for the simulated supply. |

## The three engines

| Engine | Owns the output? | Started by | Ends |
|---|---|---|---|
| Program runner | yes, as `sequence` | a program (JSON or a builder) | at its last step, a `stop_if` (done); an `abort_if`, a timeout, the maximum duration, STOP and the safety checks (aborted) |
| Constant power | yes, as `sequence` | a `RegulatorConfig` | its duration (done); STOP, an `abort_if` and the safety checks (aborted) |
| Auto-off watcher | **no**: the output stays manual | arming it with one or more conditions | it switches the output off once, then disarms |

Only one run (a program or constant power) owns the output at a time, and never while a charge
owns it: the guard's single owner decides (PLAN section 3). STOP always works and ends every run.

## The numbers

| Number | Value | Why |
|---|---|---|
| Engine tick | every status read (8 to 9 a second), at the latest 250 ms after the last tick | Steps, conditions and ramps decide on the freshest reading; without readings the timeouts still run. |
| Setpoint writes | only when no write is outstanding (the last one was read back), and at most one every 500 ms. A program on a fast bus (the supply answers the wide reads, and no errors: `PollScheduler::fast_bus()`) writes sooner, at the earliest after 200 ms: in practice after each status read that confirms the last write, about 4 times a second. One write is one Modbus transaction for V and I (registers 8–9 together), plus one for the output when it changes as well (a `set` with `on`). | The stock firmware answers about 9 requests per second (PLAN 4.2), and STOP must always find room. With short reads the status block takes 5 of them and the slow groups need the rest. The wide read brings the temperatures and the battery group along, so a write (143 ms) and a read (105 ms) can take turns: a ramp of 4 V in 6 s goes in steps of about 0.17 V instead of 0.38 V, with still about 4 readings a second. Constant power keeps the 500 ms, because its steps are tuned to them. Waiting for the read-back also means the read-back check always gets a moment to compare. |
| Ramp resolution | the model's register step (RD6024: 10 mV, 10 mA) | The supply cannot hold anything finer; a smaller change is never written. |
| Ramp lead | the ramp's value is at most 1 s of its rate (or one register step) ahead of the value last written | On a slow bus (writes outstanding, back-off) the ramp gets longer instead of jumping. |
| Readings missing → stop | 5 s (V, I or the output state) | The scheduler calls the link "lost" after 5 s. A charge waits 10 s because it changes its setpoints slowly; a program may change them several times a second, so it must not run blind as long. |
| A needed temperature missing → stop | 10 s | Temperatures come with the slow groups (every 1–2 s, or the probe at 1 Hz in fast mode); 10 s allows a few missed rounds. |
| Temperature age | a reading is used up to 5 s old | The same slow groups. |
| Status age | up to 1.5 s (`Freshness`, as for the charger) | One missed status read and some delay. |
| Ah/Wh gaps | trapezoid up to 3 s between samples, the higher of the two up to 10 s, nothing beyond (counted as missed time) | The charger's rule: bridging errs high, so an "Ah above" limit fires early rather than late; a longer gap is not guessed. |
| A condition's "for" time | starts again after a gap of more than 3 s between real samples (judged by when each value was read: a cached value seen again is not a new sample); it counts from when the condition began watching at the earliest, never from a sample read before that; a condition without a duration (`for_s` 0) fires on the first present, matching sample, also one read just before the watch began, so a threshold already passed stops a run before its output goes on | Missing data is not "still below". |
| Read-back tolerance | 1.5 register steps | Rounding of the guard and the registers, but less than two steps. |
| End confirmation | 30 s, then STOP is latched and an alarm says so | As for a charge: the output is never left on unwatched. |
| Commit wait | the first "on" waits up to 2 s for the stored marker | As for a charge: after a reboot the controller must know a run had the output. |
| Program size | 256 steps (blocks included), 256 result rows (plus the row of the reading that ended it, which is never dropped), repeats 4 deep, 1–10000 passes, 8 `abort_if` and 8 `stop_if` conditions, 1–50 samples per measure, a step's time up to 30 days, `max_duration_s` up to 30 days and 1 hour (a 30-day timed output plus its 60 s fits), ramp rates from 0.000001 to 1000 per second, JSON objects with at most 64 keys | Fixed memory (no heap in the core): about 19 KB per program and 10 KB for the table, 35 KB for the whole session, in PSRAM in the firmware. 256 steps cover the Riden software's 200-step list mode and a 128-point sweep. |
| Measurement floor | 0.15 A (`SupplyCaps::i_floor`, RD6024 ±(0.5 % + 50 mA)) | Constant power searches upward until the current is above it, because the power below it is not known well enough to regulate. |
| Constant power | gain 0.6 / n of the error's logarithm per step, at most ×1.25 up (I mode ×1.15), tolerance 1 % or 1.25 register steps, no load after 10 s | See [Constant power](#constant-power). |

## Program format

A program is JSON. A complete example (`programs/burn-in-cycle.json`, shortened):

```json
{
  "format": 1,
  "name": "Burn-in: 3 x 10 on/off cycles",
  "notes": "For people: what it is for and what it needs.",
  "max_duration_s": 3000,
  "end": "off",
  "abort_if": [{"what": "temp", "above": 70}, {"what": "i", "above": 1.4, "for_s": 5}],
  "stop_if": [],
  "steps": [
    {"set": {"v": 12, "i": 1.5, "on": false}},
    {"repeat": {"times": 3, "steps": [
      {"repeat": {"times": 10, "steps": [
        {"set": {"on": true}}, {"hold": {"time_s": 50}},
        {"set": {"on": false}}, {"hold": {"time_s": 10}}
      ]}},
      {"hold": {"time_s": 300}}
    ]}}
  ]
}
```

Units are SI: volts, amperes, watts, seconds, °C, Ah, Wh. Unknown fields are refused (they are
usually typos). `null` and a missing field mean the same, everywhere. Numbers longer than 39
characters are refused ("a number with too many digits"). `write_program_json()` writes every
number in the shortest form that reads back as the same value.

### Top level

| Field | Type | Required | Meaning |
|---|---|---|---|
| `format` | number | yes | Always `1`. |
| `name` | text | yes | Shown in the UI and in the sentences. At most 63 bytes. |
| `notes` | text | no | For people; the controller does not keep it. |
| `max_duration_s` | number | yes | 1 s to 30 days and 1 hour. The run aborts when it is over. Every program has one, so that none runs forever. |
| `end` | text | no (`"off"`) | `"off"`: the output goes off at a done end. `"hold"`: the output stays as the program left it and goes back to manual control (soft start), but only once a status read after the last write shows the last V, I and output state as set; a refusal, a failed write, a mismatch (also an "off" the supply acknowledged but ignored) or 30 s without that read-back ends the run aborted (`external`) with the output off. An abort always switches off. |
| `abort_if` | list of conditions | no | Any of them true: the run aborts, output off. |
| `stop_if` | list of conditions | no | Any of them true: the run ends as **done** (a sweep's compliance). A row with that reading goes into the result table. |
| `steps` | list of steps | yes | See below. |

### Steps

Each step is an object with one field, its kind:

| Step | Fields | What it does |
|---|---|---|
| `set` | `v`, `i` (0–1000), `on` (true/false); at least one | Sets them at once. Steps without time in between go out as one write. |
| `ramp` | `v` **or** `i` (the target), and `rate` (0.000001 to 1000 per second) **or** `time_s` (above 0, at most 30 days) | Moves V (or I) from the value set before to the target, in register steps. Over a time: the rate is the distance divided by the time. |
| `hold` | `time_s` (above 0) | Waits. |
| `wait_until` | a condition (below), `timeout_s` (above 0, longer than the condition's `for_s`), `on_timeout`: `"abort"` (default) or `"next"` | Waits until the condition holds, at most the timeout; then aborts, or goes on with a warning. |
| `repeat` | `times` (1–10000), `steps` (a list, at least one) | Runs its steps `times` times. Repeats nest up to 4 deep. |
| `measure` | `settle_s` (0–3600, default 0.5), `samples` (1–50, default 3) | Waits `settle_s`, then averages `samples` new readings taken after its write into a row of the result table. |

### Conditions

```json
{"what": "i", "below": 0.05, "for_s": 30}
{"what": "temp", "above": 60}
{"what": "mode", "is": "cc"}
```

| `what` | Value | Source |
|---|---|---|
| `v` | V | the output voltage (status block) |
| `i` | A | the output current |
| `p` | W | V × I of the same reading |
| `temp` | °C | the probe (registers 34/35), −40 to 125 |
| `temp_int` | °C | the supply's internal temperature (registers 4/5) |
| `ah`, `wh` | Ah, Wh | counted by the engine since its start (only while the output is on) |
| `mode` | `"cc"` or `"cv"` (`is`) | the supply's mode (its CV/CC flag) when the measurement backs it: CC only with the current within 10 % (at least 0.02 A, at most half the limit) of the current limit, CV only with the voltage within 10 % (at least 0.05 V, at most half) of the voltage set. A flag the measurement contradicts counts as neither mode (a `for_s` starts again). False while the output is off. The RD6024 reports CC at 0 V with nothing connected and no current flowing. |

`above` or `below` (one of them; for `mode`: `is`), and `for_s` (0 to 86400): the condition must
hold that long without a break. **Missing data never makes a condition true**: a value that is not
fresh is no value, and a gap of more than 3 s starts the `for_s` time again.

### Step numbers in messages

Messages count every step in reading order, the steps inside repeats included, from 1: in the
example above the outer repeat is step 2, the inner repeat step 3, `{"set": {"on": true}}` step 4.
Errors found while reading the JSON give the JSON path instead (`steps[1].repeat.steps[0]...`).

## Rules

`validate_program()` (C++, the one authoritative check; the UI may check early, but the controller
decides) refuses, each with a sentence:

1. A missing name; `max_duration_s` outside 1 s to 30 days; no steps; more than 256 steps.
2. **Step 1 is not a `set` with both `v` and `i`.** A program never starts from whatever the knobs
   were left at, and every later ramp starts from a known value.
3. Numbers out of their range (the tables above); a `set` with no field; a ramp without exactly one
   target and exactly one of `rate` and `time_s`.
4. A repeat whose block is empty, more than 4 deep, or holds no step that takes time (`hold`,
   `wait_until`, `measure`, or a `ramp` that moves; a ramp to the value already set, after
   rounding to the register grid, takes none) in any pass: such a loop would only spin.
5. A `measure` where the output is off.
6. More than 256 result rows over all passes; a `wait_until` whose `for_s` is not shorter than its
   `timeout_s` (it could never end in time).
7. Steps that alone take longer than `max_duration_s` (holds, ramps at their rate, settling and
   0.12 s per sample; a `wait_until` counts 0).

At the start, `check_program_supply()` walks the program as it runs (each repeat's block twice, so
that the step from its end back to its start is seen), with every value rounded to the register grid
as the runner writes it (20.006 V × 4.997 A becomes 20.01 V × 5.00 A = 100.05 W, refused under
100 W), and refuses any V set above the voltage limit,
any I set above the current limit, and any point where V set × I set is above the power cap (the
limit or the input budget, whichever is lower): the guard would refuse that write in the middle of
the run, so it is refused before anything starts. The start also refuses: the link not ok or Local
mode, no fresh reading, **the output on** (a run starts from the output off), another run or a
charge owning the output, and a condition on a temperature that has no reading now.

## What the runner does

Every tick, in this order:

1. Ah and Wh from the reading (while the output is on).
2. The checks every owning engine makes (`AutoWatch`), each with its own end: a front-panel change,
   the supply's protection, readings missing for 5 s, the output off without a command (commanded
   on, nothing outstanding, a fresh reading shows it off), each `abort_if`, a temperature an
   `abort_if` needs missing for 10 s, the maximum duration.
3. Each `stop_if`, judged only with the output commanded on and on a settled reading taken after
   the last write was read back: not at switch-on or right after a step (a capacitive load can show
   CC for a moment), not with the output off. Otherwise its `for_s` time starts again. A
   tick without a new reading changes nothing. The sweep
   builder gives its compliance condition `for_s` 0.5 s.
4. The steps, from where it is, until one needs time:
   - `set` steps and the start of a repeat take no time; their setpoints go out as **one** write.
     A `set` that changes something waits for the write budget.
   - `ramp`: moves while the supply is seen; writes when the budget allows, at most one register
     step per write when the ramp is slow, never past the target; done when the target is written.
   - `hold`: done when its time is over.
   - `wait_until`: decides only on new status reads taken after its start and after the last
     write, with nothing outstanding (the reading of the tick it starts in was taken before that
     tick's write; a late tick without a new read decides nothing).
   - `measure`: after `settle_s`, counts each new status read taken after its start and after the
     last write, with nothing outstanding (also with `settle_s` 0);
     with `samples` of them, writes a row (time, step, V set, I set, mean V, I, P, the count, and
     whether a reading was in CC).
5. No writes while the supply is not seen (no fresh V, I and output state): they would only wait
   in the queue or fail, and the run stops after 5 s anyway.

## How a run ends

Every end has a key (`AutoEnd`, in the API), an outcome and a sentence (shown in the status, and
as the event's text). Numbers are written as the code writes them ("60.0 °C", "2 h 05 min").

| Key | Outcome | Sentence (example) | Output |
|---|---|---|---|
| `finished` | done | "The program ran to its end. The output was switched off." (with `"end": "hold"`: "... The output stays as the program left it.") / "Constant power ran its 10 min; the output was switched off." | off, or as left |
| `stop_condition` | done | "Ended because of the current above 0.2 A (it was 0.21 A), at 2.95 V and 0.210 A measured. The output was switched off." | off (or as left with `hold`) |
| `stop` | aborted (a warning) | "Stopped by STOP or "output off"; the output is off." | off |
| `abort_condition` | aborted | "Stopped because of the probe temperature above 70.0 °C (it was 75.0 °C)." | off |
| `wait_timeout` | aborted | "Step 3: the current below 0.02 A for 1 min did not happen within 2 h 00 min; the program stopped." (`"next"`: "...; the program goes on.", a warning, and it goes on) | off |
| `max_duration` | aborted | "The maximum duration of 50 min is over; the program stopped." | off |
| `link_lost` | aborted | "No readings from the supply for 5 s; the program stopped. The supply keeps its last setpoints; switch it off at the supply if it does not answer." | off (sent until it lands) |
| `probe_lost` | aborted | "No reading of the probe temperature for 10 s, so "the probe temperature above 70.0 °C" cannot be watched; the program stopped." | off |
| `front_panel` | aborted | "A setpoint or the output was changed at the supply itself; the program stopped." | off |
| `output_off` | aborted | "The output went off without a command (at the supply, or by its own cut-off); the program stopped." | off |
| `protection` | aborted | "The supply's own protection (OVP, OCP or temperature) switched the output off; the program stopped." | off |
| `external` | aborted | "The supply's output is still on, not off as the program set it; the program stopped." (an "off" the supply acknowledged but ignored, seen once nothing is outstanding) / "A write to the supply failed; the run stopped." / "A setpoint was refused: (the guard's sentence)" / "The supply holds 5.00 V and 0.50 A, not the 5.00 V and 1.00 A that were set; the run stopped." / for lowered limits, the firmware's sentence | off |
| `no_load` | aborted | "No load, or the load needs less current than the supply measures (0.15 A); constant power stopped." | off |
| `reboot` | aborted | "A program ("Burn-in") was running when the controller restarted. Runs do not resume after a restart; the output is switched off." | off |

For constant power the sentences say "constant power stopped" instead of "the program stopped".
Events: `program_started`, `program_info`, `program_warning`, `program_step`, `program_done`
(info), `program_aborted` (a warning for `stop`, else an alarm), `setpoint_refused` (warning),
`program_off_unconfirmed` and `program_resume_refused` (alarms); for constant power the same
with `power_` (`power_started`, `power_done`, ...). `program_step` is a note for a measure row
("Step 2: row 1, 2.950 V and 0.210 A (0.620 W) at 2.95 V and 0.4 A set.") or the start of a
repeat pass ("Step 2 (repeat): pass 3 of 10."), **at most one every 30 s**: a sweep or a burn-in
with thousands of passes must not push everything else out of the event ring (128 events); the
status and the result table hold every row and pass.

## Builders: the short programs

The UI makes these from two or three fields; the controller builds the program (and checks it like
any other):

| Builder | Fields | Program |
|---|---|---|
| `build_soft_start(v, i, ramp_ms)` | target voltage, current limit, ramp time (0.1 s to 1 h) | `set` 0 V, `i`, on → `ramp` to `v` over the time; `"end": "hold"`: the output stays on, back in manual control. `max_duration_s` = ramp + 60 s. |
| `build_timed_output(v, i, on_ms)` | voltage, current limit, time (1 s to 30 days) | `set` v, i, on → `hold`; `"end": "off"`. `max_duration_s` = time + 60 s. |
| `build_sweep(SweepSpec)` | V or I, from, to, step, the other limit, settle, samples, stop limits | See below. |

## Sweeps and the result table

A sweep is a program with a `set` and a `measure` per point: V (or I) from `from` to `to` in
`step` (and `to` itself as the last point when the step does not land on it), with the other
setpoint fixed at `limit`, the **compliance**. At most 128 points. Its `stop_if`:

- **compliance** (on by default): a voltage sweep ends when the supply goes into constant current
  (the device takes the full current limit); a current sweep ends when the supply goes into
  constant voltage (the voltage limit is reached);
- optional `stop_i_above`, `stop_v_above`, `stop_p_above`.

The result table holds a row per point: time since the start, the step, V set, I set, the mean
V, I and P (P is the mean of V × I per reading), the number of readings, whether a reading was in
CC, and `at_stop` for the row of the reading that ended the run. The table is the run's result
(GET it while it runs and after); the firmware integration adds the CSV.

The "lowest start voltage" search is a ramp with a `stop_if` on the current
(`programs/lowest-start-voltage.json`): the row at the stop has the voltage it took.

## Constant power

Holds P = V × I at `target_w` by adjusting V (or I), within the guard's limits.

| Field | Meaning |
|---|---|
| `target_w` | above 0, and at most `v_max × i_max` |
| `adjust_i` | false: adjust V, I set fixed at `i_max` (heaters, lamps, resistors). true: adjust I, V set fixed at `v_max` (Peltier elements, LEDs). |
| `v_max`, `i_max` | above 0 and within the supply's limits; **`v_max × i_max` within the power cap**: that is what the supply could deliver if the controller stopped |
| `start` | the first value of the adjusted quantity (default 0.5 V or 0.1 A): a soft start |
| `duration_ms` | then done, output off; 0 = until stopped |
| `tolerance` | 0.1–20 %, default 1 % |
| `abort_if` | as for programs |

**The loop.** On a fresh status read taken after the last write was confirmed, and when the write
budget allows a write (so at most every 500 ms): P is measured and the adjusted value x changes by a
factor of (target / P)^(0.6 / n), rounded to the register step. n = dln P / dln x is how steeply the
load's power follows x: V mode takes n = 2 (a resistor); I mode learns n from each settled response
(1.5 to 8, starting at 6). The ceiling (`v_max` or `i_max`) and the fixed setpoint are rounded
**down** to the register grid, so rounding never ends above a limit or the power cap.

| Rule | Value | Why |
|---|---|---|
| Tolerance | `tolerance` (1 %) or what 1.25 register steps change (n × 1.25 × step / x), whichever is larger; the wider band only where one register step towards the target would pass it | Inside it nothing is written: no hunting between two steps. Near zero (a tiny start value) the step-based band can exceed 100 %; it then never counts 0 W, or several times the target, as holding. |
| Step up | at most ×1.25 (I mode ×1.15), and only once P has settled since the last write (it moves less than 2 % between two readings, 0.5 % in I mode); while P still rises, more slowly each reading, from where that rise is going (extrapolated as an exponential) | A filament or a Peltier element keeps responding after a step; a step on top of a response still under way overshoots. |
| Never up | while P is at or above the target, whatever the floor | Above the target there is no reason to raise anything. |
| Step down | at once; more than 10 % above the target in one step, to where a resistor would be at the target, from the value the load actually sees (the output voltage in CC); else the normal gain, at most ÷1.25 | A load that comes back after an open circuit sees the high setpoint for one step only. Lower is always safe. |
| Below the floor | 0.15 A, with a band: once measured, the current counts as measured down to 0.12 A | Below it the power is only roughly known: x rises by ×1.25 (at least 10 register steps), but never past where a resistor would reach the target; holding there is called "approximate". The band keeps a load near the floor from switching between the two rules. |
| No load | below the floor at the ceiling (or with the other limit holding the output) for 10 s: ends (`no_load`) | It cannot do anything useful there, and must not wait with the ceiling voltage for a load to come back. |
| Which readings count | at least 180 ms after the last one used, 500 ms in I mode; one more than 10 % above the target at once, unless the loop's own last step is that recent | The settling forecast compares neighbouring readings, and in I mode one 10 mA step of the reading hides a slow rise. Too much power is never waited out. |
| Anti-windup | V mode in CC, or I mode in CV: x is not raised | The other limit holds the output; the status says which. |

**Why it is stable.** Each step removes 0.6 × n_true / n of the error's logarithm. For a resistor in
V mode that is 60 %, from below, without overshoot. A lamp in V mode has n below 2 (its resistance
rises as it warms): slower, never faster. A Peltier element in V mode has n = 1 + V / (V − back-EMF),
2.4 with a back-EMF of 30 % of V (72 % per step). Every step lands short of the target while
n_true < 3.3 n / 2, and the loop is stable up to twice that. In I mode a warm lamp has n near 6,
which is why n is learned there. The tests show it settling within 2–4 % without oscillation on a
10 Ω resistor, a 12 V 21 W lamp (filament time constants 0.4 s to 4 s, V mode and I mode, at most
4.5 % above the target on the way in I mode, whenever the other reads fall), and a Peltier element (1.5 Ω, back-EMF growing over
20 s, V mode and I mode); and holding 1 W on 1 kΩ and 2 W on 100 Ω (both below the floor) without
climbing past the target.

**Its other rules.** The same checks every tick as programs (front panel, protection, missing
readings, the output off, `abort_if`). The end `no_load` says: "No load, or the load needs less
current than the supply measures (0.15 A); constant power stopped."

## Auto-off in manual mode

The watcher does not own the output: the knobs stay with the person, and the watcher only ever
switches the output off, once, then it is disarmed. Conditions (any number, at least one):

| Condition | Fires | Sentence |
|---|---|---|
| `i_below_a` for `i_below_for_ms` (1 s to 24 h) | the current stayed below x for t | "The current stayed below 0.2 A for 5 s (last 0.05 A); the output was switched off." |
| `ah_above`, `wh_above` | counted by the watcher from the output on | "0.010 Ah went out since the output came on, more than the 0.01 Ah set; the output was switched off." |
| `v_above` | one fresh reading above | "The voltage was 13.0 V, above the 12.5 V set; the output was switched off." |
| `temp_above_c` | the probe above | "The probe read 55.0 °C, above the 50.0 °C set; the output was switched off." |
| `at_unix_ms` | an absolute wall-clock time (Unix ms): the clock must be set and the time in the future, else arming is refused. A correction of the clock (NTP, the browser) moves the moment it fires with it. | "The switch-off time set was reached; the output was switched off." |
| `on_for_ms` (1 s to 30 days) | the output on this long: the timed output in manual mode | "The output was on for 10 min, the time set; the output was switched off." |

- **Counting** starts at the first reading that shows the output on (or when armed while it is on),
  and ends when it goes off; the next "on" starts from zero. Arming again while it watches changes
  only the conditions: the time on, Ah and Wh go on (an "off after 2 h" set again after 1 h 50 min
  switches off 10 minutes later).
- **Missing data never fires a condition by itself.** Current, voltage and temperature decide only
  on fresh readings; a gap of more than 3 s starts the `for` time of `i_below` again; Ah and Wh
  bridge up to 10 s with the higher sample and count nothing across a longer gap (`missed_ms`
  says how long, and the status names it).
- **A long gap:** after 10 s without readings a warning comes once ("Auto-off has no readings from
  the supply. Its current, energy, voltage and temperature conditions wait for readings; its timer
  and clock time still switch off."). The timer and the clock time need no readings: they fire,
  and the STOP write waits for the link.
- **Firing:** the output off as the scheduler's STOP write, retried until the supply confirms it.
  The watcher is done only once a status read sent after that confirmation shows the output off; a
  read that still shows it on (a write the supply acknowledged but ignored) sends the off again.
  STOP is not latched: once off, the person may switch on again. If the output is not read off
  within 30 s, STOP is latched and an alarm says so (`autooff_unconfirmed`). The watcher stays in
  `off_sent` after that, its stored record included: the off is sent again whenever a read shows
  the output on, until one shows it off. The STOP latch is only in RAM, so a reboot before the
  supply answers again must still find the record and switch off. Arming again is refused until
  the off is confirmed.
- **Only in manual control:** while a program, constant power or a charge owns the output, the
  watcher pauses (they have their own conditions), and counts from zero once the output is manual
  and on again.
- Events: `autooff_fired` (info), `autooff_warning`, `autooff_unconfirmed` (alarm),
  `autooff_rearmed` (info), `autooff_not_rearmed` (warning).

- **After a controller reboot (D15):** an armed watcher is stored and re-armed after a reboot,
  but only when the output is still on with the same setpoints as before the reboot; otherwise
  it is not re-armed and an event says so. The time conditions keep their original moments
  (`on_for_ms` counts from the stored start, so the time off counts); Ah and Wh continue from
  the stored count plus the time off at the last current and voltage (on the safe side: a limit
  fires early rather than late). In detail (`AutoOffSaved`, `save_due()`, `stored()`, tested in
  `test_host/test_auto_off.cpp`):
  - **Stored** (NVS `auto/auto_off`, one blob with a CRC): on every change of the state, the
    configuration or the setpoints read (more than half a register step), and every 60 s while
    watching (Ah and Wh move), but not for the setpoint changes of an engine while the watcher is
    paused. Kept while a fired auto-off's off is not confirmed yet, erased once it is disarmed or
    its off is confirmed; marked saved only once NVS has it (a failed write is tried again after
    5 s). The on-since moment is stored as wall-clock time, so it needs the clock set at the save.
  - **A fired off over a reboot:** a record stored while the off was still unconfirmed switches
    the output off at once after the boot (`autooff_fired`), and that off is confirmed as any other
    (30 s, then STOP is latched). The record stays until a read shows the output off, also when the
    controller boots without memory for the watcher: that fallback sends the same off, resends it
    while the output reads on, latches STOP after 30 s, and erases the record only once the output
    reads off. Any other record is erased at once in that case, so a later boot with memory does
    not re-arm an old one.
  - **Decided** after the boot at the watcher's polls, within 60 s, on a status read taken after
    the decision began: it is re-armed only when the record was **watching** (the output on, in
    manual control), the wall clock was set at the save and is set again, the output reads **on**
    in manual control, and **V set and I set are the stored ones within 1.5 register steps**. A
    clock time that passed while the controller was off fires at once after the re-arm.
  - **Otherwise** `autooff_not_rearmed` says why: the record could not be read; the output was
    off or not in manual control at the restart; the clock was not set before the restart, or not
    within 60 s after it; no reading of the supply within 60 s; a program, constant power or a
    charge controls the output; the output is off now; the setpoints changed (with both pairs).
  - `rearmed` (in the API) is true from the re-arm until it fires or is changed.

## The session around a run

`AutomationSession` is to a program or constant power what `ChargeSession` is to a charge, and the
safety part is the **same code** (`SessionCore`):

- **Ownership:** the output is taken for `Source::sequence` before the start; every setpoint passes
  the guard as that source. STOP (the output no longer owned) ends the run at the next poll.
- **Writes:** only the fields that differ from what is in effect, V and I also while the output is
  off (a program may set them before it switches on). A refused write (the guard) or a failed one
  (the supply, the wire) ends the run (`external`).
- **Read-back:** once nothing is outstanding, the setpoints read must be the commanded ones within
  1.5 register steps, else the run ends: a lost write never leaves the supply at a setpoint the
  run did not mean.
- **The front panel:** a changed setpoint or the output switched on at the supply ends the run.
  During a fast ramp every status read follows a write of our own, so such a change is not told apart
  from it: it ends the run as `external` (the read-back does not match), or the ramp's next write
  replaces it. Output off at the supply always ends the run. The keypad is locked while the
  controller reads the supply, so this needs someone who unlocked it on purpose.
  The output switched off is the engine's own end (`output_off`).
- **The end:** "output off" as the scheduler's STOP write, retried until the supply confirms it.
  The output stays owned until a status read sent after the confirmation shows it off; if a later
  read shows it on again, the off is sent again, within the same deadline. After 30 s without
  that, STOP is latched and an alarm says so; the stored marker then stays until a read shows the
  output off. The deadline also holds when the output is no longer owned while the STOP write is
  still unconfirmed (STOP pressed on a dead link).
- **A "hold" end:** a program that ends done with `"end": "hold"` sends its last setpoints, no off,
  and keeps the output until they are read back (nothing outstanding, a status read after the
  write, the setpoints as set), then gives it back to manual. If that last write is refused or
  fails, the read-back does not match, or nothing is confirmed within 30 s, the run ends aborted
  (`external`) with the output off, as any other abort.
- **A second start** while a run owns the output (running, finishing or ending) is refused as
  `busy`, and must not touch the output: the caller checks `owns_output()` and that the guard's
  owner is manual before it takes the output, and gives it back after a refusal only when the
  refusal is not `busy` (the guard's `take_ownership()` changes nothing for the source that
  already owns the output).
- **Stored:** a small marker (`AutoMarker`: kind, name, start time) is saved before the first "on";
  the first command waits until it is committed, at most 2 s (then a warning). **A run is never
  resumed after a reboot:** a stored marker is refused at the first poll, with an alarm and the
  output off (owned until read back), then erased. Unlike a charge (D12), a program cannot know
  what its device did meanwhile, and a ramp or a sweep cannot continue from where it was.
- **Lowered limits:** the firmware ends a run when a limit in force is lowered, as for a charge
  (`abort(..., external, sentence)`); a guard refusal ends it anyway at the next write above the
  new limit.

## If the controller stops in the middle

The RD60xx keeps its last setpoints and its output state when the ESP32 crashes, loses power or
reboots (PLAN section 3). Every setpoint a run writes passed the guard and the start check, so it is
within the limits and the power cap. What that means for each engine:

| Engine / step | The supply then holds | Why that is safe, or what limits it |
|---|---|---|
| `set`, `hold` | the step's V and I, output as set | Checked against the limits before the start. A timed output stays on instead of going off: on reboot the marker switches it off; if the controller does not come back, it stays on at V and I. |
| `ramp` | the last value written, between the start and the target | Never past the target, and the whole range was checked. A soft start stops part-way up. |
| `wait_until` | the setpoints before it | The condition is no longer watched: the current limit set before it is what bounds the device. |
| `measure`, sweeps | the point's setpoints, with the compliance limit | The compliance (the current limit of a voltage sweep) bounds the device; a `stop_if` below it is not enforced any more. **Choose the compliance so that the device can take it indefinitely** (the LED example: 0.4 A for a 350 mA LED, briefly). |
| `repeat` | whatever the block had set at that moment, on or off | The cycling stops; a burn-in may stay on continuously. |
| `abort_if`, `max_duration` | — | Not watched. A program whose safety depends on an `abort_if` (a temperature) must have setpoints that are safe without it, or the device's own protection. |
| Constant power, V mode | the last V set and I set = `i_max` | Power at most V × `i_max` ≤ `v_max` × `i_max`, which was checked against the power cap. On a resistor it stays at the target; a lamp likewise; a Peltier element's back-EMF changes slowly, so its power drifts, bounded by `i_max`. |
| Constant power, I mode | V set = `v_max`, the last I set | Power at most `v_max` × I. |
| Auto-off | — | Nothing switches off while the controller is down: auto-off is a convenience, not a limit. The setpoints and the supply's own OVP/OCP are the limits. After a reboot it is armed again only as D15 allows (above). |

On a reboot, a stored marker always switches the output off (above); with the controller dead, only
the setpoints and the supply's protection limit what happens.

## Example programs

| File | What it shows |
|---|---|
| `soft-start-12v.json` | `set` + `ramp` over a time, `"end": "hold"` |
| `timed-output-10min.json` | `set` + `hold`, then off |
| `led-iv-sweep.json` | a 21-point voltage sweep of a 1 W power LED with `measure` steps and `stop_if` (compliance for 0.5 s, current above 0.35 A) |
| `burn-in-cycle.json` | nested `repeat`, `abort_if` on the probe and on the current for 5 s |
| `lowest-start-voltage.json` | a `ramp` with a `stop_if` (above 0.2 A): the row at the stop is the answer |

No example decides on, or claims, a current below 0.15 A: the RD6024 measures current to
±(0.5 % + 50 mA) in 10 mA steps (docs/hardware/rd6024.md).

## What needs the real supply

Tested only against the simulated RD6024 (`test_host/`): every step, condition and end, the sweeps
on a resistor and a diode, constant power on the three load models, STOP, the front panel, link
loss, failed and refused writes, the read-back, the reboot refusal and auto-off. Not tested yet:

- The poll budget with 4 setpoint writes per second on the real bus (since 0.1.11): an answer takes
  about 105 ms and a write 143 ms, so about 4 readings a second should remain during a ramp. The
  engines' tests run with these times too (`RDC_WIDE=1`). Measured with 2 writes per second
  (0.1.10, 2026-12-23): 5.6 to 7.8 readings a second.
- Whether the supply keeps every new setpoint in its own memory, and what such a write costs it, is
  not known. A fast ramp now writes up to twice as often as before; a slow one (up to 20 mV or 20 mA
  a second) writes as often as before, because it only writes when the value changes by a register step.
- How fast the RD6024's own measurement follows a new setpoint. Constant power reads only after the
  write was confirmed and at least 500 ms after it, a `measure` after its `settle_s`; a slower
  measurement would make them read early. A program's `stop_if` without a `for_s` is judged on the
  very read that confirms a write, so during a ramp it may see the value of the step before. `settle_s` covers sweeps; constant power may need a
  longer wait on the real supply.
- Whether the supply reports CC for a moment when the output comes on or a setpoint steps up
  (capacitive loads): a sweep's compliance `stop_if` would end early. A `for_s` of 0.5 s on it is
  the remedy if it does.
- Real lamps, Peltier elements and LEDs (the models are simplified), and the probe and internal
  temperature registers on the owner's unit.
- The firmware around the engines (`src/app/psu_service.cpp`, `api_run.cpp`, `program_lib.cpp`,
  `auto_store.cpp`) builds but has not run on a board: a run in the psu task next to the charge
  session (one owner at a time), the run marker and the auto-off record in NVS (written by the
  store worker), the reboot refusal and the D15 re-arm after a real restart, the programs library
  on LittleFS, the check/start worker and the CSV download.
