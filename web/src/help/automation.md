# Automation

The Automation screen lets the controller run the supply by itself: **quick starts** (soft start, timed output, sweep), **constant power**, **programs** (a list of steps, like the Riden software's list mode, with repeats, waits and measurements), and **auto-off** for when you work by hand. While a program or constant power runs it **owns the output**, like a charge: nobody else can change the setpoints, and every setpoint it writes passes the same limits as yours (Settings › Limits and the available power).

**STOP** (red, top right) always works and ends every run at once.

## What the screen shows

* **The running run** (on top while one runs, or after it ended until you tap **Close**): its name, what it is doing in the controller's words, where it is, the time against its maximum, the output now (voltage, current, power), its setpoints, the Ah and Wh delivered (time without readings is not counted, and shown), **Stop**, and the live chart. A sweep adds the **result table**. After a saved program or an example ended, **Run it again** checks and starts it once more.
* **Quick start:** four cards with **Check** and **Start**. Soft start and timed output have three fields; the sweep and constant power have a few more, the rarely needed ones folded away under *Measuring and stopping* and *Start value, tolerance, abort conditions*.
* **Programs:** the built-in **examples** (marked *example*, read-only) and your saved programs (at most 32). Tap one to see its steps, conditions, notes, what happens at the end and its maximum duration; check and run it under *Run it*, edit, copy or delete it (not while it runs). If the controller's storage cannot be read, a yellow note says *Programs cannot be saved now*: the examples and the quick starts still work, and a program can still be checked and run from the editor without saving it.
* **Auto-off:** switches the output off once, when a condition is met, while you work by hand. The Control screen shows the same in one line.

The status bar shows a running program as **Program · step 4 of 12** and constant power as **Constant power · 24.9 of 25 W** (on a phone: a line under the status bar). Tap it to come here.

## Check, then Start

Every run is checked by the controller first. **Check** switches nothing on; it shows:

* the controller's sentence: what will run, or why it is refused (for example *“Step 1 (set): 30 V x 5 A = 150 W is above the power limit of 100 W; lower V or I there.”*);
* **Highest voltage set**, **Highest current limit** and **Highest V set × I set**: the most the run may ever ask for. This is also what the supply could deliver if the controller stopped in the middle, so it must be within the limits and the available power;
* **At most:** the maximum duration (the run is stopped when it is over), and for a sweep the number of points.

**Start** is possible only after a check that passed for exactly these fields, this version of the program, and the supply as it was: change a field, save the program again, or let the output, its owner, STOP, Local or the link change, and the check is old (a yellow note says so); check again. A field whose text is not a number (marked red) blocks Check, Start and Save. When nothing can start now, the check still shows the program's own problems. Nothing starts while the output is on (a run starts from the output off), while a charge runs, while STOP is latched, in Local mode, or while the supply does not answer: the check then says so in one sentence.

## Record this run

Every quick start and program has **Record this run** above Check (off by default: a sweep already has its result table, a soft start is short). On, it records the voltage, current, power and output on every 1 s into the Files screen, with the run's steps as markers, until 60 s after the run ends; *Channels and time step* changes them. The check shows how long the free space lasts at that rate (“Recording: room for 6 h 20 min”). With room for less than 10 minutes, or while another recording runs, the run starts without its own and says so in a message (with another recording running, the run's events are marked in that one). The recordings are on the [Files](help:files) screen.

## Quick starts

| Card | Fields | What it does |
|---|---|---|
| **Soft start** | voltage, current limit, ramp time (0.1 s to 1 h) | Switches on at 0 V with the current limit and raises the voltage over the ramp time; then leaves the output **on** and hands it back to you. For motors, capacitor banks and lamps with a large inrush. |
| **Timed output** | voltage, current limit, time (1 s to 30 days) | On at the voltage and current limit, then off after the time. |
| **Sweep** | the voltage or the current; from, to, step; the other one as the fixed limit (the *compliance*) | Sets each point (at most 128) and measures it into the result table. See *Sweeps* below. |
| **Constant power** | target power, what to adjust, the voltage and current limits, how long | See *Constant power* below. |

## Sweeps and the result table

A sweep steps the voltage (or the current) from *from* to *to* in *step*; the last point is *to* itself when the step does not land on it. The other setpoint stays at the **limit**. At each point it waits the **settle time** (default 0.5 s), then averages **readings** (1 to 50, default 3, 8 to 9 a second) into a row. An optional **name** (up to 63 characters) names the run and its CSV.

It **stops at the compliance** (on by default): a voltage sweep ends when the supply goes into constant current (the device takes the full current limit), a current sweep when it goes into constant voltage. The compliance must hold 0.5 s, because a capacitive load can show CC for a moment after a step. Optional extra stops: above a current, a voltage or a power. A stop ends the sweep as **done**, and the reading that ended it is the last row (marked; one reading, not an average).

**Choose the limit so that the device can take it indefinitely:** if the controller stopped in the middle, the supply would keep the last point with that limit, and no stop condition would be watched any more.

The **result table** shows each row: time since the start, the step number (counted from 1, as in the messages), V set, I set, the measured voltage, current and power, the number of readings, and **CC** when a reading was in constant current. The chart above it shows *current over voltage* (the I–V curve), *V set → V measured* (or *I set → I measured*) and *power over voltage*; point at it to read a value. **CSV** downloads the table (named after the run and its start time, e.g. `Voltage_sweep_2.6_to_3.6_V_2026-12-18_101500.csv`; columns `t_s,step,v_set_V,i_set_A,v_V,i_A,p_W,samples,cc,at_stop` with the unit in each name, `true`/`false` for CC and the stop row, a `.` as the decimal point).

The RD6024 measures current to ±(0.5 % + 50 mA) in 10 mA steps: points below about 0.15 A are in the table, but only roughly right.

## Constant power

Holds P = V × I at the **target** by adjusting the **voltage** (heaters, lamps, resistors; the current limit stays fixed) or the **current** (Peltier elements, LEDs; the voltage stays fixed). It starts low (0.5 V or 0.1 A, or your start value), raises step by step (at most ×1.25 per step when it adjusts the voltage, ×1.15 when it adjusts the current; at most twice a second, waiting while the load still warms up), and lowers at once when it is above the target (at most ÷1.25 per step). Within the **tolerance** (0.1 to 20 %, default 1 %) it writes nothing; where one register step changes the power by more than that (a low voltage or current), the tolerance is wider, because the supply cannot set anything in between.

* **The limits:** the voltage limit × the current limit is what the supply could deliver if the controller stopped, so it must be within the available power (the card shows it, e.g. *“V × I limits = 90.0 W”*). The target must be reachable within them.
* **Below 0.15 A** the supply cannot measure the current well: it searches upward, and holding there is *approximate*. If the current stays below 0.15 A at the ceiling for 10 s, it stops: *“No load, or the load needs less current than the supply measures (0.15 A).”*
* **Run for:** empty means until you stop it; with a time it ends as done and switches off.
* **Abort when:** optional conditions, as for programs.

## Programs

A program is a list of **steps**, numbered in reading order: the steps inside a repeat count too (in a program `set`, `repeat` [`repeat` [`set on`, `hold 50 s`, `set off`, `hold 10 s`], `hold 300 s`], the inner repeat is step 3 and *Set output on* is step 4). The controller's messages use these numbers.

| Step | Fields | Example | What it does |
|---|---|---|---|
| **Set** | voltage, current limit, output (each optional) | *Set 12 V, 1.5 A, output on* | Sets them at once. Steps without time in between go out as one write. |
| **Ramp** | the voltage or the current, the target, and a rate (per second) **or** a time | *Ramp the voltage to 12 V over 5 s* | Moves from the value set before to the target in the supply's register steps (10 mV, 10 mA), about 4 times a second (at most twice with a supply that only answers short requests, or while the line has errors), never past the target. |
| **Hold** | a time | *Hold 50 s* | Waits. |
| **Wait until** | a condition, at most a time, and what then | *Wait until the current below 0.2 A for 1 min, at most 2 h; then stop the program* | Waits until the condition holds, decided on fresh readings; after the time it stops the program (output off) or goes on with a warning. |
| **Repeat** | times (1 to 10000), its steps | *Repeat 10 times* | Runs its steps that many times. Repeats nest up to 4 deep. |
| **Measure** | settle time, readings | *Measure: settle 0.5 s, average 3 readings* | Waits, then averages new readings into a row of the result table (the output must be on). |

**Rules** the controller checks (Check and Save show every problem at the step it names):

* **Step 1 is a Set with both the voltage and the current limit**: a program never starts from whatever the knobs were left at.
* A repeat needs a step that takes time (a hold, a wait, a measure, or a ramp that moves), or it would only spin.
* Every program has a **maximum duration**, from 1 s up to 30 days and 1 hour (2,595,600 s: a 30-day step plus the time to end it); the holds, ramps and measurements alone must fit in it.
* At most 256 steps and 256 result rows; every setpoint within the limits and the available power at every point.

**Conditions** (in *Wait until*, *Abort when* and *End as done when*): the voltage, current, power, probe temperature, internal temperature, the Ah or Wh counted since the start, above or below a value, or the mode (CC or CV), and optionally **for** a time it must hold without a break. **Missing readings never make a condition true**; a gap of more than 3 s starts its time again.

* **Abort when** (any of them): the program stops, output off (an alarm).
* **End as done when** (any of them): the program ends as **done**; the reading is added to the table. This is how a sweep stops, or how *Lowest start voltage* finds where a load starts.
* **At the end:** *output off*, or *leave it as it is*: the output stays as the program left it and goes back to manual control (a soft start).

### Edit a program

Built-in examples are read-only: tap **Copy to edit**. In the editor, tap a step to change its fields; **↑ ↓** move it within its list, the cross removes it. **Add** puts a new step after the chosen one (or at the end); on a chosen repeat, **Add inside the repeat** adds to its block. **JSON** shows the same program as text (the format is below; unknown fields are refused, they are usually typos; a saved program can be at most 32 KB). **Check** asks the controller without saving; problems appear in red at their step. **Save** stores it on the controller (the controller checks it again). **Run without saving** runs it once as it is (also when programs cannot be saved). The name has at most 63 characters (fewer with accents or symbols).

### The program as JSON

The **JSON** view shows the program as text, for copying it, keeping it in a file or writing it by hand. Units are volts, amperes, watts, seconds, °C, Ah and Wh; a missing field and `null` mean the same.

```json
{
  "format": 1,
  "name": "Burn-in: 3 x 10 on/off cycles",
  "notes": "What it is for and what it needs.",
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

| Field | Meaning |
|---|---|
| `format` | Always `1`. |
| `name` | Required, at most 63 bytes. |
| `notes` | Optional text for people. |
| `max_duration_s` | Required: 1 s to 30 days and 1 hour (2,595,600). |
| `end` | `"off"` (the default) or `"hold"` (leave the output as it is). |
| `abort_if`, `stop_if` | Lists of up to 8 conditions each: *Abort when* and *End as done when*. |
| `steps` | The steps, each an object with one field, its kind. |

| Step | Fields |
|---|---|
| `set` | `v`, `i` and `on` (true or false); at least one. |
| `ramp` | `v` **or** `i` (the target), and `rate` (per second, 0.000001 to 1000) **or** `time_s`. |
| `hold` | `time_s`. |
| `wait_until` | the fields of one condition (below), `timeout_s` (longer than its `for_s`), and `on_timeout`: `"abort"` (the default: the program stops) or `"next"` (go on with a warning). Example: `{"wait_until": {"what": "i", "below": 0.2, "for_s": 60, "timeout_s": 7200}}`. |
| `repeat` | `times` (1 to 10000) and `steps`. |
| `measure` | `settle_s` (0 to 3600, default 0.5) and `samples` (1 to 50, default 3). |

A condition is `{"what": …, "above": …}` or `{"what": …, "below": …}`, with `"for_s"` (0 to 86400) for how long it must hold. `what` is `v`, `i`, `p`, `temp` (the probe), `temp_int`, `ah` or `wh`; for the mode it is `{"what": "mode", "is": "cc"}` (or `"cv"`). The example programs (*Copy to edit*, then **JSON**) show every kind of step.

## What ends a run, and what it means

The card shows the end in plain words and the controller's own sentence under it.

| You see | What happened | What to do |
|---|---|---|
| **Done: it ran to its end.** | The last step finished. *“The output was switched off.”* or *“The output stays as the program left it.”* | Nothing. |
| **Done: a stop condition was met** | An *End as done when* condition held, e.g. *“Ended because of the current above 0.2 A (it was 0.21 A), at 2.95 V and 0.210 A measured.”* | Read the last row of the table. |
| **Done** (constant power) | *“Constant power ran its 10 min; the output was switched off.”* | Nothing. |
| **Stopped: it was stopped** | STOP, **Stop**, or *output off*: *“Stopped by STOP or "output off"; the output is off.”* | Nothing (a warning, not an alarm). |
| **Stopped: an abort condition was met** | *“Stopped because of the probe temperature above 70.0 °C (it was 75.0 °C).”* | Check the device under test. |
| **Stopped: a “wait until” did not happen in time** | *“Step 3: the current below 0.02 A for 1 min did not happen within 2 h 00 min; the program stopped.”* | Check the load, or give the wait more time. |
| **Stopped: … maximum duration** | *“The maximum duration of 50 min is over; the program stopped.”* | Raise the maximum duration if the program needs longer. |
| **Stopped: the supply stopped answering** | No readings for 5 s. The supply keeps its last setpoints. | Check the cable; if it does not answer, switch the output off at the supply. |
| **Stopped: the temperature probe stopped reporting** | A condition on the probe had no reading for 10 s. | Check the probe. |
| **Stopped: someone changed the supply on its front panel** | A setpoint or the output changed at the supply itself. | Leave the front panel alone while a run owns the output. |
| **Stopped: the output went off without a command** | At the supply, or by its own cut-off. | Check the supply. |
| **Stopped: the supply’s own protection tripped** | OVP, OCP or over-temperature switched the output off. | Find the cause; reset the protection (red bar). |
| **Stopped: the supply did not hold what was set** | A write failed, a setpoint was refused, or the supply holds other setpoints than were set (the sentence names them), or a limit was lowered. | Read the sentence; check the limits. |
| **Stopped: there was no load** | Constant power found no current above 0.15 A at its ceiling for 10 s. | Check the load and its wires. |
| **Stopped: the controller restarted** | A run is never continued after a restart: the output is switched off. | Start it again if you still need it. |

**The result of this run could not be fetched** (yellow): the controller says no run owns the output any more, but its end did not arrive within about 3 minutes of tries. **Try again** asks once more; **Close** puts the card away.

**Ending, waiting for the supply to confirm the off** (greyed): the run has ended and the "off" is on its way; the output stays with the run until a reading shows it off. If that takes more than 30 s, STOP is latched and an alarm says so. **Finishing** is the same for a program that leaves the output on: it waits until the supply shows the last setpoints, then hands the output back to you, still on.

## Auto-off (manual mode)

You keep the knobs; auto-off only switches the output **off**, **once**, when **any** of its conditions is met, then disarms (STOP is not latched: you may switch on again). Arm it here or on the Control screen (**Auto-off · Set up**).

| Condition | Switches off when |
|---|---|
| **Current below** a value **for** a time (1 s to 24 h) | the current stayed below it that long (it is near 0 for a moment whenever the output comes on, hence the time) |
| **On for** a time (1 s to 30 days) | the output has been on that long: a timed output by hand |
| **At a time of day** | the clock reaches it (needs the controller's clock; a clock correction moves it) |
| **Charge** or **energy delivered above** | more Ah or Wh went out since the output came on |
| **Voltage above** | one fresh reading is above it |
| **Probe temperature above** | the probe reads above it |

**Disarm** switches it off without switching the output off. Counting starts when the output comes on and starts again at the next "on". **Change** while it is watching sets the new conditions only: the time on and the Ah/Wh so far are kept. While it is **switching off…** it cannot be changed or disarmed: the off of one that fired always finishes. **Watching** shows the time on and the Ah and Wh since then; **paused** means a program, constant power or a charge owns the output (they have their own conditions); **switching off…** means the off is on its way. Missing readings never switch off by themselves; after 10 s without readings a warning says so, and the timer and the clock time still work.

**After a controller restart:** an armed auto-off is armed again only when the output is still on with the same setpoints as before; its time conditions keep their moments (the time of the restart counts), and Ah and Wh go on from the stored count plus the time off at the last current, on the safe side. The card then says **Armed again after a controller restart**. Otherwise it stays disarmed and an event says why.

Auto-off is a convenience, not a limit: if the controller stops, nothing switches off. The setpoints and the supply's own OVP and OCP are the limits.

## If the controller stops in the middle

The supply keeps its last setpoints and its output state when the controller crashes, loses power or restarts. Every setpoint of a run passed the limits and the start check, so:

| While | The supply then holds |
|---|---|
| a Set or Hold | the step's voltage and current, output as set. A timed output **stays on** instead of going off. |
| a Ramp | the last value written, between the start and the target (a soft start stops part-way up). |
| a Wait until | the setpoints before it; the condition is no longer watched. |
| a sweep or Measure | the point's setpoints with the limit (the compliance): choose a limit the device can take indefinitely. |
| a Repeat | whatever the block had set at that moment, on or off. |
| constant power | the last voltage with the fixed current limit (or the fixed voltage with the last current): at most the limits' product, which was checked against the available power. |

Abort conditions and the maximum duration are not watched while the controller is down: a program whose safety depends on a temperature condition must also have setpoints that are safe without it. When the controller comes back, a run that was going on is not continued: the output is switched off and an alarm says so.
