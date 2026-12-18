# Battery charging: profile format and charge engine

This is the reference for the charge profiles (`profiles/*.json`) and for what the charge engine
(`src/core/charger.h`) does with them. It is written so that someone can add a chemistry from it
without reading the code. Background and decisions: [PLAN section 6](../PLAN.md) and D5.

- **A profile is data, not code.** The engine knows four charge **methods**; a profile is the set
  of parameters for one of them. Adding a chemistry means adding a JSON file.
- **Every value has a source.** Each file lists the datasheets or maker's guides it comes from.
  Anything that could not be checked says "to verify" in `notes`.
- **The engine keeps the supply safe on its own.** Its voltage setpoint is never above the final
  voltage of the session, so a crashed controller leaves a safe supply behind (PLAN section 3).
  Nickel is the one exception, explained below.

Contents: [Files](#files) · [Units](#units) · [Format](#format) · [Rules between fields](#rules-between-fields) ·
[Battery](#battery) · [What the engine does](#what-the-engine-does) · [Adding a profile](#adding-a-profile) ·
[Reference profiles](#reference-profiles)

## Files

| File | What it is |
|---|---|
| `profiles/<id>.json` | One profile. The file name is its id. |
| `tools/gen_profiles.py` | Checks every profile and writes `src/core/profiles_builtin.inc`. `--check` exits 1 when a profile is invalid or the generated file is stale. |
| `src/core/profiles_builtin.inc` | Generated, committed. C++ that fills an `rdc::Profile` per file, sorted by id. Do not edit. |
| `src/core/charge_profile.h` | `Profile`, `Battery`, `validate_profile()` (the same rules as the generator, for profiles edited at run time), OCV helpers, `builtin_profile()`. |
| `src/core/charger.h` | The charge engine. |
| `src/core/battery_model.h` | A battery for the simulated supply, used by the tests. |

After changing a profile:

```powershell
python tools/gen_profiles.py
python -m unittest discover -s tools/tests -v
cmake -S test_host -B build/host; cmake --build build/host -j; ctest --test-dir build/host --output-on-failure
```

## Units

**SI and per cell**, so one profile fits any number of cells in series:

| Kind | Unit | Field names end in | Example |
|---|---|---|---|
| Voltage | volts **per cell** | `_v` | `"v_cell": 4.2` |
| Current | C-rate: multiples of the capacity in Ah, per hour | `_c` | `0.5` = 5 A for a 10 Ah battery |
| Current, absolute | amperes for the whole battery | `_a` | `"max_a": 10` |
| Time | seconds | `_s` | `"max_time_s": 86400` |
| Temperature | °C | `_c` (after `temp`/`tc`) | `"temp_max_c": 45` |
| Temperature rate | °C per minute (as every datasheet gives it) | `_c_per_min` | `"dtdt_c_per_min": 1.0` |
| Temperature coefficient | V per °C **per cell** | `_v_per_c` | `"tc_v_per_c": -0.003` |
| Factors | plain numbers | `_factor`, `_eff` | `"max_ah_factor": 1.2` |

`null` and a missing optional field mean the same: "not set". Missing data is never taken as 0.

## Format

A complete example (`profiles/li-ion-nmc-4v20.json`, shortened):

```json
{
  "format": 1,
  "id": "li-ion-nmc-4v20",
  "name": "Li-ion NMC/NCA/LCO, 4.20 V",
  "family": "lithium",
  "chemistry": "NMC",
  "method": "cccv",
  "notes": "... To verify: ...",
  "sources": ["Battery University BU-409: Charging Lithium-ion", "Samsung SDI INR18650-25R datasheet: ..."],
  "cell": { "nominal_v": 3.6, "floor_v": 2.0, "full_v": 4.2, "abort_v": 4.25 },
  "current": { "charge_c": 0.5, "max_c": 1.0, "max_a": null },
  "limits": { "temp_min_c": 0, "temp_max_c": 45, "temp_rise_abort_c_per_min": 2.0,
              "max_time_s": 86400, "timer_factor": 2.5, "max_ah_factor": 1.2, "coulomb_eff": 0.99 },
  "ocv": [[0.0, 3.0], [0.5, 3.8], [1.0, 4.2]],
  "cccv": { "v_cell": 4.2, "term_c": 0.05,
            "precharge": { "below_v": 3.0, "c": 0.1, "max_s": 1800 }, "storage_v": 3.8 }
}
```

Unknown fields are refused (they are usually typos). Only the section of the profile's own method
may be present.

### Top level

| Field | Type | Required | Meaning |
|---|---|---|---|
| `format` | number | yes | Always `1`. A later incompatible format gets a new number. |
| `id` | text | yes | 2–31 characters `a-z`, `0-9`, `-`, not starting with `-`. Equals the file name. Stored in sessions and batteries, so never rename a published one. |
| `name` | text | yes | Shown in the UI. At most 63 bytes. |
| `family` | text | yes | `lithium`, `sodium`, `lead-acid`, `nickel`, `capacitor` or `custom`. Multi-cell `lithium`, `sodium` and `capacitor` batteries need `has_bms` (see [Battery](#battery)). |
| `chemistry` | text | yes | Short name used in sentences ("4 cells of NMC"). At most 23 bytes. |
| `method` | text | yes | `cccv`, `lead`, `nickel` or `stages`: which section below is used. |
| `notes` | text | no (default empty) | For people: what the profile is for, and every value marked "to verify". |
| `sources` | list of text | yes, 1–8 | Datasheets or maker's guides, each with the values it gives. |
| `cell` | object | yes | See below. |
| `current` | object | yes | See below. |
| `limits` | object | yes | See below. |
| `ocv` | list | yes | See below. |

### `cell`: voltages of one cell (all methods)

| Field | Unit | Range | Required | Meaning |
|---|---|---|---|---|
| `cell.nominal_v` | V | > 0 – 5 | yes | Nominal voltage, for display. |
| `cell.floor_v` | V | 0 – 5 | yes | Resting below this, the cell is deep-discharged and is **not charged**. 0 = no floor (supercapacitors). Also the lower bound of the plausible cell counts. |
| `cell.full_v` | V | > 0 – 5 | yes | The highest resting voltage of a healthy cell (just after a charge). Above it, the pre-check refuses ("too high for N cells"); also the upper bound of the plausible cell counts. |
| `cell.abort_v` | V | > 0 – 5 | yes | A terminal voltage above `cells × abort_v` + the supply's accuracy aborts the charge. Also the supply's OVP (backstop). |

### `current` (all methods)

| Field | Unit | Range | Required | Meaning |
|---|---|---|---|---|
| `current.charge_c` | C | > 0 – 200 | yes | Default charge current (CC, bulk, nickel). |
| `current.max_c` | C | > 0 – 200 | yes | Highest current the profile allows: a user's choice above it is refused, "finish by" stays below it. |
| `current.max_a` | A | > 0 – 1000 | no | An absolute cap for the whole battery, whatever its capacity. |

The charge current is the lowest of: the user's choice (or `charge_c`), `max_c`, `max_a`, the
battery's `max_charge_a`, the supply's I max, and the input power budget divided by the highest
voltage of the session. It is rounded down to the supply's 10 mA step.

### `limits` (all methods)

| Field | Unit | Range | Required | Meaning |
|---|---|---|---|---|
| `limits.temp_min_c` | °C | −40 – 60 | yes | Charging only from this temperature (probe). Below: refused at the start, aborted while charging. |
| `limits.temp_max_c` | °C | 0 – 100 | yes | Up to this temperature (probe). Above: refused or aborted. Also the supply's battery cut-off temperature (backstop). |
| `limits.temp_rise_abort_c_per_min` | °C/min | > 0 – 20 | no | A rise this fast (averaged over 5 min) aborts. A fault detector, not the nickel end of charge (that is `nickel.dtdt_c_per_min`). |
| `limits.max_time_s` | s | 60 – 604800 | yes | The charge (everything before float or trickle) is aborted after this. |
| `limits.timer_factor` | — | > 0 – 10 | no | Also limits the time to `timer_factor × (1 / C-rate used)` hours, if that is shorter. Nickel slow charges end (normally) at this time. |
| `limits.max_ah_factor` | — | 1 – 3 | yes | The charge is aborted above `max_ah_factor × capacity` Ah counted (before float or trickle). |
| `limits.coulomb_eff` | — | > 0.5 – 1 | no (1.0) | Charge efficiency, for the state-of-charge estimate. |

### `ocv`: resting voltage against state of charge (all methods)

A list of 2–16 pairs `[state of charge, volts per cell]`, at about 25 °C, at rest:

- the first state of charge is 0 and the last is 1, rising;
- the voltages never fall, and stay between 0 and `cell.full_v`.

The engine reads the state of charge from the resting voltage before the start (linear between
the points; on a flat part, the lowest matching state of charge). The simulator's battery model
uses the same table. Flat curves (LiFePO4) give a rough estimate only; the notes should say so.

### `cccv`: constant current, then constant voltage

Lithium-ion, LiFePO4, LTO, sodium-ion, supercapacitors, NiZn.

| Field | Unit | Range | Required | Meaning |
|---|---|---|---|---|
| `cccv.v_cell` | V | > 0 – 5 | yes | Charge voltage. The supply's voltage setpoint is `cells × v_cell` and never higher. |
| `cccv.term_c` | C | > 0 – 10 | yes | The charge ends when the current in CV falls below this (see [the measurement floor](#the-end-current-and-the-measurement-floor)). |
| `cccv.precharge` | object | | no | For deep-discharged cells; see the next three fields. |
| `cccv.precharge.below_v` | V | > 0 – 5 | yes (in it) | A resting voltage below `cells × below_v` (but above the floor) starts with a precharge. The precharge ends when the voltage under the small current is back above it (after at least 10 s). |
| `cccv.precharge.c` | C | > 0 – 10 | yes (in it) | Precharge current (at least the supply's 10 mA step). |
| `cccv.precharge.max_s` | s | 60 – 86400 | yes (in it) | Abort when the voltage has not recovered by then ("the battery may be damaged"). |
| `cccv.storage_v` | V | > 0 – 5 | no | Storage mode charges only to this voltage, then ends like a normal charge. Refused when the battery is already at or above it: the supply cannot discharge. |

### `lead`: bulk → absorption → float

Lead-acid (flooded, calcium, AGM, gel, deep cycle).

| Field | Unit | Range | Required | Meaning |
|---|---|---|---|---|
| `lead.absorption_v` | V | > 0 – 5 | yes | Bulk and absorption voltage at `tc_ref_c`. |
| `lead.absorption_end_c` | C | > 0 – 1 | yes | Absorption ends when the current falls below this ... |
| `lead.absorption_max_s` | s | 60 – 604800 | yes | ... or after this time in absorption. |
| `lead.float_v` | V | > 0 – 5 | yes | Float voltage at `tc_ref_c`, held until stopped (or the charge ends as done when the user turned "maintain" off). |
| `lead.float_c` | C | > 0 – 10 | yes | Current limit in float. Held at the limit for 30 min: a warning ("a load on the battery, or a damaged cell"). |
| `lead.tc_v_per_c` | V/°C | −0.01 – 0 | yes | Temperature compensation per cell: `V = V_ref + tc × (T − tc_ref_c)`. Only with the probe on the battery; without it, the reference voltages are used and the pre-check says so. |
| `lead.tc_ref_c` | °C | −20 – 50 | no (25) | The temperature the voltages are given for (Yuasa gives 20 °C). |
| `lead.tc_min_c` | °C | −40 – 60 | no (0) | The probe temperature is clamped to `tc_min_c` … `tc_max_c` before compensating. |
| `lead.tc_max_c` | °C | −40 – 80 | no (40) | |
| `lead.equalize_allowed` | bool | | no (false) | Only batteries whose maker allows equalizing (flooded). |
| `lead.equalize` | object | | no | An equalize stage after absorption, only when the user asks for it **and** `equalize_allowed` is true. |
| `lead.equalize.v_cell` | V | > 0 – 5 | yes (in it) | At `tc_ref_c`, compensated like the others. |
| `lead.equalize.c` | C | > 0 – 1 | yes (in it) | Current limit. |
| `lead.equalize.max_s` | s | 60 – 86400 | yes (in it) | Duration; then float. |

### `nickel`: constant current with a voltage cap

NiMH and NiCd.

| Field | Unit | Range | Required | Meaning |
|---|---|---|---|---|
| `nickel.v_cap` | V | > 0 – 5 | yes | The supply's voltage setpoint (a cap, not a charge voltage). Held in CV for 30 s: the charge stops ("the battery may be cold or worn"). |
| `nickel.minus_dv_v` | V | > 0 – 0.05 | no | −ΔV: the charge is full when the voltage (filtered, 20 s) has fallen this much per cell below its peak. Used only when `cells × minus_dv_v` is at least two voltage steps of the supply (20 mV on the RD6024); otherwise the pre-check says it cannot be seen. |
| `nickel.holdoff_s` | s | 0 – 3600 | no (300) | −ΔV, zero-ΔV and dT/dt are ignored for this long after the start of the charge. |
| `nickel.plateau_v` | V | 0 – 0.02 | no | Zero-ΔV: full when the voltage (1-minute averages) rose by no more than this per cell within `plateau_s`. Armed only once the estimated state of charge is at least 80 %, after the hold-off. |
| `nickel.plateau_s` | s | 60 – 3600 | no (600) | At most an hour: the charger keeps the last 64 one-minute averages. |
| `nickel.dtdt_c_per_min` | °C/min | > 0 – 10 | no | Full when the probe temperature rose this fast (over 3 minutes of 1-minute averages). Needs the probe. |
| `nickel.top_off` | object | | no | After a fast charge ended by −ΔV, zero-ΔV or dT/dt. |
| `nickel.top_off.c` | C | > 0 – 1 | yes (in it) | Top-off current. |
| `nickel.top_off.time_s` | s | 60 – 86400 | yes (in it) | Duration. |
| `nickel.trickle_c` | C | > 0 – 0.1 | no | After everything, a small current until stopped (when "maintain" is on and the current is at least the supply's 10 mA step). |
| `nickel.probe_required_above_c` | C | > 0 – 0.1 | no (0.1) | Charging faster than this needs the temperature probe. Without the probe the charge runs at this rate and ends by the timer; a user's explicit faster current is refused. At most C/10: a faster constant current without the probe can overheat the battery before the timer ends it, so no profile can allow it. |

**Nickel is the exception to "the supply stays safe on its own".** A constant current does not
stop by itself when the battery is full. What stands in for it: the voltage cap, the supply's
OVP and OCP and its cut-off temperature (backstop), the probe requirement for fast charges, the
timer and the Ah limit. The UI must say this.

### `stages`: a free list of stages

Custom charging. A list of 1–8 stages, run in order; the charge is done after the last one.

| Field | Unit | Range | Required | Meaning |
|---|---|---|---|---|
| `stages[].name` | text | ≤ 23 bytes | no | Shown in the status ("Stage 2 of 3 (absorb)"). |
| `stages[].kind` | text | | yes | `cc` (current constant, ends on a voltage or a time), `cv` or `cccv` (voltage held, current limited: ends on a current or a time). The supply does the same for all three; the kind decides which end conditions make sense. |
| `stages[].v_cell` | V | > 0 – 5 | yes | The voltage setpoint of the stage (for `cc`, the cap). Below `cell.abort_v`. |
| `stages[].c` | C | > 0 – 200 | one of c, a | Current as a C-rate (at most `current.max_c`) ... |
| `stages[].a` | A | > 0 – 1000 | one of c, a | ... or in amperes. |
| `stages[].end_below_c` | C | > 0 – 10 | at least one end | Ends when the current falls below this (raised to the measurement floor) while the supply is in CV; in CC a low current (a supply or power limit) is no end. |
| `stages[].end_time_s` | s | 1 – 604800 | at least one end | Ends after this time in the stage. |
| `stages[].end_v` | V | > 0 – 5 | at least one end | Ends when the voltage reaches this per cell (two readings in a row); at most `v_cell`. |

A `cc` stage needs `end_v` or `end_time_s`, because its current does not fall.

## Rules between fields

The generator and `validate_profile()` both check these (the sentences are the same):

- `cell.floor_v` < `cell.full_v` ≤ `cell.abort_v`; `floor_v` ≤ `nominal_v` ≤ `full_v`.
- `current.charge_c` ≤ `current.max_c`; `limits.temp_min_c` < `limits.temp_max_c`.
- OCV: starts at 0, ends at 1, state of charge rising, voltage not falling, within 0 … `full_v`.
- cccv: `nominal_v` ≤ `v_cell` < `abort_v`; `term_c` < `charge_c`; precharge `floor_v` < `below_v` < `v_cell`, `precharge.c` ≤ `charge_c`; `floor_v` < `storage_v` < `v_cell`.
- lead: `nominal_v` < `float_v` < `absorption_v`; `absorption_end_c` < `charge_c`; `float_c` ≤ `max_c`; `tc_min_c` < `tc_max_c`; the absorption voltage compensated at `tc_min_c` is below `abort_v`; `equalize` only with `equalize_allowed`, its voltage above `absorption_v` and (compensated at `tc_min_c`) below `abort_v`, its current ≤ `charge_c`.
- nickel: `full_v` ≤ `v_cap` < `abort_v`; `top_off.c` ≤ `charge_c`; a profile whose `max_c` is above `probe_required_above_c` needs at least one of `minus_dv_v`, `plateau_v`, `dtdt_c_per_min`.
- stages: exactly one of `c`/`a`; at least one end; `cc` needs `end_v` or `end_time_s`; `end_v` ≤ `v_cell`; `v_cell` < `abort_v`; `c` ≤ `max_c`.

## Battery

A battery in the library (`rdc::Battery`): `name`, `profile_id`, `cells` (in series),
`capacity_ah`, `max_charge_a` (optional, the battery's own limit), `has_bms`, `temp_probe`.

- **Supercapacitors:** `capacity_ah` = farads of one cell × rated volts per cell / 3600
  (100 F × 2.7 V: 0.075 Ah). C-rates then work as for batteries.
- **`has_bms`:** a BMS or a balancing circuit protects every cell. Multi-cell `lithium`,
  `sodium` and `capacitor` batteries without it are refused: this firmware cannot see single
  cells (until the balance input of PLAN 9.3 exists).
- **`temp_probe`:** the supply's probe is on the battery. Then a missing probe reading aborts
  after 10 s, and the temperature limits, dT/dt and the lead compensation are active.

## What the engine does

The firmware ticks `Charger` at 1–2 Hz with a `Measurement` (V, I, CV/CC, output on, probe
temperature, link OK, front-panel change, protection trip; every value optional). Missing data is
never taken as 0: without the voltage, the current or the output state the session holds (nothing
is decided) and aborts with `link_lost` after `link_timeout_ms`. Each tick
returns a `ChargeCommand`: the setpoints (V, I, on), the supply's backstop settings, the phase, a
status sentence, the end (done or aborted, with the reason) and the events of the tick.

### Pre-check (before anything is switched on)

From a resting measurement (output off), in this order, each with its own sentence:

1. The profile is valid; the battery has at least one cell and a capacity.
2. Multi-cell lithium/sodium/capacitor without `has_bms`: refused.
3. The highest voltage the session can set (`cells × max_setpoint_v_cell`, i.e. the charge
   voltage, equalize if asked, lead compensated at `tc_min_c`) above the supply's 60 V: refused
   ("a higher battery voltage damages the supply").
4. Storage asked but no `storage_v`, equalize asked but not allowed: refused.
5. No voltage measured, the output state unknown, or the output on: refused. A charge already
   running is never replaced: `start()` refuses until it is stopped.
6. Voltage above `cells × full_v` + accuracy, or below `cells × floor_v` − accuracy: refused,
   with the plausible cell counts ("It fits 2 to 3 cells").
7. With the probe: no reading, or outside `temp_min_c` … `temp_max_c`: refused.
8. Storage mode with the battery already at or above the storage voltage: refused.
9. Currents (see `current`), "finish by", and the measurement floor. A fast nickel charge needs
   an end the supply can see: −ΔV larger than two voltage steps, dT/dt, or zero-ΔV; the timer
   alone is no end for it.
10. Below `precharge.below_v`: the charge starts with a precharge.

Notes the UI should show: small lithium battery (below 3 Ah: a supply with 1 mA steps measures
the end better), termination raised, nickel limited to C/10 without a probe, −ΔV too small to see,
lead without temperature compensation, BMS pack on the green terminal, no-BMS battery on the red
terminal, current lowered by the supply or the power budget.

### Phases

```
cccv:    check → [precharge] → cc → cv → done
lead:    check → cc (bulk) → cv (absorption) → [equalize] → float (until stopped) | done
nickel:  check → cc → [top-off] → [trickle (until stopped)] | done
stages:  check → stage 1 → stage 2 → … → done
any phase → aborted (output off)
```

- **check:** the output is switched on; the phase waits until the supply reports it on (abort
  after 5 s).
- **cc → cv:** when the supply reports CV (or, without the flag, the voltage is at the setpoint)
  and the current is below 98 % of its setpoint, twice in a row, at least 3 s into the phase.
- **End by current:** the current, filtered with a 20 s time constant and as read, both below the
  end current, at least 30 s into the phase, while the supply is in CV (a current that falls in CC,
  e.g. at a power or input limit, is no end).
- **Voltage setpoint:** never above the final voltage of the session (cccv: `cells × v_cell` or
  the storage voltage; lead: the compensated absorption voltage, or equalize when asked; stages:
  the stage's voltage). Rounded **down** to the supply's 10 mV step.

### The end current and the measurement floor

The RD6024 measures current to ±(0.5 % + 50 mA) in 10 mA steps, so currents below about 0.15 A
(`SupplyCaps::i_floor`) are not reliable. When a profile's end current (`term_c × capacity`, or
`absorption_end_c × capacity`, or a stage's `end_below_c`) is below the floor:

- The end current is **raised to the floor**, and the pre-check and status say so.
- **cccv:** after the current falls below the floor, the charge continues for the time the
  current needs to fall on to the profile's end current: `τ × ln(floor / end)`, with τ from the
  current's decay over the last up to 10 minutes of CV (or, if it fell faster, from the time
  since CV began). At most `floor_extra_max_ms` (60 min). The status counts it down. When the supply leaves CV or the current rises past the raised end current again (a load
  came on), the timer is cancelled and the end is decided anew.
- **cccv:** it also ends when the current **stops falling** near the floor: below 2 × the floor
  and no more than max(2 %, 10 mA) lower than 10 minutes before (a load on the battery, a
  self-discharging cell), over a window the supply spent entirely in CV (a flat current in CC is a
  power or input limit, not an end); the live and filtered currents must be near the floor too and not
  rising (the minute averages lag behind a load that just came on).
- **lead:** absorption ends below the floor or at `absorption_max_s`.
- When even the raised end current is at least half the charge current, the charge is refused
  ("too small for this supply").

### Abort conditions

Each is checked every tick, on its own. Each switches the output off and gives its sentence.

| Reason | When |
|---|---|
| `stop` | STOP (`Charger::stop()`), from any source, always. |
| `protection` | The supply reports OVP/OCP/OTP. |
| `front_panel` | The firmware saw setpoints or the output change without a write. |
| `output_off` | The output went off without a command. Checked after the voltage and the temperature, so a stop with either out of range is that abort, never "charged". Exception: on the battery terminal, in the CV phase, with the last sample in CV (at the voltage) and its current at most 2 × the supply's cut-off + 50 mA, this is **done** (`supply_cutoff`): the supply's own cut-off ended the charge. |
| `over_voltage` | Above `cells × abort_v` + the supply's accuracy (0.3 % + 30 mV). |
| `over_current` | Above 110 % of the setpoint + the supply's accuracy (the higher of the old and new setpoint for 3 s after a change). |
| `over_temperature`, `under_temperature` | Probe outside `temp_min_c` … `temp_max_c`. |
| `temperature_rise` | Probe rising at `temp_rise_abort_c_per_min` or faster over 5 minutes. |
| `probe_lost` | The battery has a probe, but there is no reading for `link_timeout_ms` (10 s). |
| `max_time` | The charge (not float or trickle) took longer than its time limit (except a nickel slow charge, which ends there as done). |
| `max_ah` | The charge counted more than `max_ah_factor × capacity`. |
| `battery_removed` | A charge that ends (by current, at the nickel voltage cap, or into float, equalize, top-off or trickle) having counted less than 1 % of the capacity, from an estimated state of charge below 80 % (not in storage mode): nothing is connected (e.g. an empty supercapacitor terminal, where 0 V passes the check). Also, with no setpoint change in between: the voltage jumped up (by more than 3 % of the setpoint or 50 mV) to the setpoint and the current is below the floor; or (not for capacitors) the current collapsed from at least 2 × the floor to below 20 % of it and below the floor, at the setpoint. Also when the supply leaves battery mode (register 32) during a charge on the battery terminal ("The supply left battery mode…"). |
| `link_lost` | No valid voltage and current for `link_timeout_ms` (10 s). Until then the session holds: nothing is decided and nothing is counted. |
| `precharge_timeout` | The precharge did not bring the voltage back within `precharge.max_s`. |
| `resume_refused` | `resume()` found that the stored session does not fit (below). |
| `external` | The firmware aborted, e.g. because the guard refused a setpoint. |

### Backstop: what the supply does if the controller stops

Sent with every command (`backstop_changed` says when to write it). The firmware writes it
**before** the setpoints when both change.

| Setting | Value |
|---|---|
| Battery cut-off current (green terminal only) | max(10 mA, ½ × the profile's end current) while the current ends the phase: cccv up to the end, lead only when it ends without float, the last stage with `end_below_c`. Otherwise none: the firmware sets the supply's lowest value (float, trickle, nickel, the red terminal). Half, so that the engine's own end comes first. **To verify on the supply (phase 0, part C):** the lowest value (10 or 100 mA) and whether it can be switched off. A float or trickle current of a few mA is below it, so on the green terminal the supply would probably end the float; the engine then aborts with `output_off` (safe, but no float). |
| Battery cut-off temperature (green terminal) | `limits.temp_max_c`. |
| Max Power | `highest session voltage × highest session current × 1.05 + 1 W`, at most the power budget. |
| OVP (M0) | `cells × abort_v` + accuracy, rounded up. |
| OCP (M0) | 110 % of the highest session current + 50 mA. |

### The smart parts

- **Internal resistance:** in CC, 20 s after the start and then every `ir_interval_ms` (10 min),
  the current setpoint drops to 50 % for 2 s; R = ΔV / ΔI. Its uncertainty is one voltage step /
  ΔI + one current step's share + 0.5 %; results with an uncertainty above half the value are not
  kept ("the voltage step is too small"). An event is sent for the first value and when it
  changes by more than its uncertainty or 10 %. Not for capacitors. The step and the 30 s after
  it are kept out of the voltage filter and out of the nickel end detection: the lowered voltage
  would otherwise look like −ΔV. The same 30 s apply after a resume (the reboot may have come
  during a step).
- **State of charge:** from the resting voltage before the start (OCV table), plus the Ah the
  engine counts itself (trapezoid rule over the ticks while the output is on; across missing
  samples, up to `link_timeout_ms`, the higher of the two currents, so the count, and with it the
  Ah limit, errs high), times `coulomb_eff`. 100 % once charged (not in storage mode).
- **Time remaining:** before CV, the missing charge at the current, × 1.15 (cccv, for the CV
  part) or × 1.4 (lead); nickel adds the top-off. In CV, from the current's time constant. In
  absorption, at most the absorption time left.
- **Finish by:** an end time instead of a current: `current = (1 − SoC) × capacity / coulomb_eff × k / hours`,
  with k = 1.25 (cccv), 1.6 (lead), 1.0 (nickel). Kept within the profile's maximum ("it should
  end about … later") and above the lowest useful current (one current step above 2 × the end current, so the "too small for this supply" check passes; nickel 0.05C; never above what the profile and the battery allow)
  ("it will finish early"). At least 10 min ahead. Not for stage lists.
- **Storage mode** (cccv with `storage_v`): charges to the storage voltage only.
- **Maintain** (`ChargeOptions::maintain`, default on): lead floats and nickel trickles until
  stopped. Off: the session ends as done instead.

### Restart after a controller reboot

`Charger::save()` gives a `SessionState`: a plain struct (no pointers, versioned, times as
session-elapsed milliseconds) for an NVS blob. Save it after each phase change and every few
minutes. After a reboot, `resume(now, state, profile, measurement, off_ms)` continues only when
all of these hold, otherwise it aborts with `resume_refused`, a sentence, and an "output off"
command:

- same `SessionState` version and size; same profile id; the session had not ended;
- the time the controller was off is known (wall clock) and at most `resume_max_gap_ms` (10 min);
- the supply answers; no front-panel change or protection trip;
- the output is still on (unless the session was still in `check`);
- the supply reports its output state and both setpoints, and the setpoints are the ones the
  charger left (within 1.5 steps);
- the battery voltage fits the cells and is within 5 % (at least 0.2 V) of the last reading;
- the profile, the battery and the options still pass the pre-check's rules (valid profile, BMS,
  60 V, storage and equalize allowed), and the stored phase (and, for a session saved in
  `check`, the phase it was about to enter) exists in the profile;
- the profile still gives the same final voltage and the same highest session voltage, and the
  same charge current. A "finish by" session is planned again with the current it chose at the
  start, so its timer and the nickel slow/fast decision stay the same, and that current must still
  be within what the profile and the battery allow.

The time off counts towards the time limit, and `last current × time off` is added to the Ah
(an estimate, so the Ah limit stays on the safe side).

## Adding a profile

1. Pick the method. Copy the closest existing file to `profiles/<id>.json`.
2. Take every value from a datasheet or a maker's guide; list each source with the values it gives.
3. Write in `notes` what the profile is for, what the user must know, and **every value that
   could not be verified, marked "to verify"**.
4. Give a realistic OCV table (at rest, ~25 °C). If it is a typical curve, say so in `notes`.
5. Set `full_v` to the highest resting voltage just after a charge, and `abort_v` a little above
   the charge voltage (and above the compensated voltage at `tc_min_c` for lead).
6. Run `python tools/gen_profiles.py` and the three test commands above. The host tests check
   that every built-in profile is valid; add a simulated charge to `test_host/test_charger.cpp`
   when the chemistry behaves differently from the existing ones.

## Reference profiles

All 23 built-in profiles. The first five were written with the engine; the others follow them. Most values come from datasheet excerpts read through web search, because the makers' sites could not be read from the build machine: each file says so in `sources`, and lists in `notes` every value still to verify.

| Id | Method | Charge | End | Extras | To verify (see each file's `notes`) |
|---|---|---|---|---|---|
| `li-ion-nmc-4v20` | cccv | 4.20 V/cell, 0.5C (max 1C) | C/20 | precharge 0.1C below 3.0 V (30 min), storage 3.80 V, 0–45 °C | OCV curve, floor 2.0 V, precharge limit, rise abort 2 °C/min |
| `lifepo4-3v60` | cccv | 3.60 V/cell, 0.5C (max 1C) | C/20 | precharge below 2.5 V, storage 3.30 V | OCV curve, precharge threshold, storage voltage |
| `lead-agm` | lead | 2.45 V/cell at 20 °C, 0.25C | C/50 or 4 h | float 2.275 V/cell (C/20 limit), −3 mV/°C/cell, no equalize | OCV table, end current, absorption time, float limit, coefficient (−3 to −5 mV) |
| `nimh` | nickel | 0.5C (1C max), cap 1.60 V/cell | −ΔV 4 mV/cell, zero-ΔV 2 mV/10 min, dT/dt 1 °C/min, timer 1.5/C h | top-off 0.1C for 30 min, no trickle; probe needed above C/10 | −ΔV value (sources give 5 to 10 mV), plateau, top-off, OCV |
| `supercap-edlc` | cccv | 2.7 V/cell, 12C (max 120C) | 1C (raised to the floor) | floor 0 V, balancing needed for strings | charge rate and end current are our own choices |
| `custom-example-lead-3stage` | stages | 3 stages | per stage | 0–40 °C | see `notes` |
| `lead-agm-spiral` | lead | 2.4 V/cell at 25 °C, 0.2C (max 0.3C, 10 A) | C/50 or 4 h | float 2.25 V/cell, -4 mV/°C/cell, no equalize, -15–50 °C | see `notes` |
| `lead-calcium` | lead | 2.47 V/cell at 25 °C, 0.2C (max 0.5C) | C/50 or 4 h | float 2.25 V/cell, -6.3 mV/°C/cell, no equalize, -10–50 °C | see `notes` |
| `lead-deep-cycle-flooded` | lead | 2.45 V/cell at 25 °C, 0.1C (max 0.2C) | C/50 or 4 h | float 2.17 V/cell, -5 mV/°C/cell, equalize 2.55 V/cell, -18–49 °C | see `notes` |
| `lead-flooded` | lead | 2.45 V/cell at 25 °C, 0.1C (max 0.2C) | C/50 or 4 h | float 2.25 V/cell, -5 mV/°C/cell, equalize 2.55 V/cell, -18–49 °C | see `notes` |
| `lead-gel` | lead | 2.35 V/cell at 25 °C, 0.2C (max 0.25C) | C/50 or 8 h | float 2.25 V/cell, -4 mV/°C/cell, no equalize, -10–45 °C | see `notes` |
| `li-hv-4v35` | cccv | 4.35 V/cell, 0.5C (max 1C) | C/20 | precharge below 3 V, storage 3.85 V, 0–45 °C | see `notes` |
| `li-hv-4v40` | cccv | 4.40 V/cell, 0.5C (max 1C) | C/20 | precharge below 3 V, storage 3.85 V, 0–45 °C | see `notes` |
| `li-ion-lco-4v20` | cccv | 4.20 V/cell, 0.5C (max 1C) | C/20 | precharge below 3 V, storage 3.80 V, 0–45 °C | see `notes` |
| `li-ion-lmo-4v20` | cccv | 4.20 V/cell, 0.5C (max 1C) | C/20 | precharge below 3 V, storage 3.85 V, 0–45 °C | see `notes` |
| `li-ion-nca-4v20` | cccv | 4.20 V/cell, 0.5C (max 1C) | C/50 | precharge below 3 V, storage 3.80 V, 0–45 °C | see `notes` |
| `li-ion-nmc-4v10-longlife` | cccv | 4.10 V/cell, 0.5C (max 1C) | C/20 | precharge below 3 V, storage 3.80 V, 0–45 °C | see `notes` |
| `lifepo4-3v45-longlife` | cccv | 3.45 V/cell, 0.5C (max 1C) | C/20 | precharge below 2.5 V, storage 3.30 V, 0–45 °C | see `notes` |
| `lifepo4-3v65` | cccv | 3.65 V/cell, 0.5C (max 1C) | C/20 | precharge below 2.5 V, storage 3.30 V, 0–45 °C | see `notes` |
| `lto-2v80` | cccv | 2.80 V/cell, 1C (max 2C) | C/20 | -20–55 °C | see `notes` |
| `na-ion-4v00` | cccv | 4.00 V/cell, 0.5C (max 1C) | C/20 | 0–45 °C | see `notes` |
| `nicd` | nickel | 0.5C (max 1C), cap 1.60 V/cell | −ΔV 20 mV/cell, zero-ΔV, dT/dt 1 °C/min, timer | top-off 0.1C, trickle C/50, probe needed above 0.1C, 0–45 °C | see `notes` |
| `nizn` | cccv | 1.90 V/cell, 0.5C (max 1C) | C/20 | 0–40 °C | see `notes` |
