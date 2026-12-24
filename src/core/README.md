# `src/core`: the pure logic

Plain C++17 with no ESP-IDF or Arduino calls, so it builds and is tested on a PC (PLAN section
3: "pure logic is separate and tested on a PC"). The firmware in `src/app` (later) uses it for
everything that talks to the supply or decides about the output.

Rules for code in here:

- **C++17, no exceptions, no RTTI, no iostream, no threads.** The host tests build with
  `-fno-exceptions -fno-rtti` to prove it. `std::optional::value()` is not used (it would throw).
- **No clock reads.** Time is passed in: `now_ms` (`int64_t` milliseconds) or a `Clock` object
  (microseconds, for the Modbus gap).
- **No heap in the hot paths.** Frames, replies and queues are fixed-size `std::array`s. Only
  `History` and `EventLog` allocate, once, in their constructors (or use the caller's memory).
- **Missing data is never 0.** Values that may be unknown are `std::optional`; missing samples
  in the history are NaN (the API sends `null`).
- **Not thread-safe.** The firmware owns each object in one task or guards it with a mutex.
- Everything is in `namespace rdc`.

The Python twin is `tools/rdlib.py` and `tools/rd_sim.py`: the same model table, register map,
decoding, framing and simulator. Change both together; the host tests use the same test vectors
as `tools/tests/test_rd_tools.py`.

## Tests

```bash
cmake -S test_host -B build/host && cmake --build build/host -j && ctest --test-dir build/host --output-on-failure
```

`test_host/` builds this directory with `-Wall -Wextra -Werror -pedantic -Wshadow`, AddressSanitizer
and UndefinedBehaviorSanitizer (`-DRDC_SANITIZE=OFF` turns those off), and a small test framework
of its own (`test_host/testing.h`, nothing is downloaded). `test_integration.cpp` shows how the
pieces fit together, as the firmware's `psu` task will use them.

## Modules

| Module | What it is for |
|---|---|
| `modbus_rtu` | Modbus RTU bytes: CRC-16, request frames, a parser for the answers |
| `rd_models` | Riden models (scaling by register 0), register map, groups, decoding into `SupplyState`, encoding setpoints |
| `sim_rd60xx` | A simulated RD60xx at register level, with a pluggable load |
| `transport` | `Transport` (byte pipe) and `Clock` interfaces, `ManualClock`, `SimTransport` (master ↔ simulator in-process) |
| `modbus_master` | One synchronous Modbus transaction at a time, with statistics |
| `poll_scheduler` | Which transaction comes next: STOP, writes, status, slow groups; Local mode; link state |
| `guard` | Limits, power budget, STOP latch, Local, output owner: accept or refuse a setpoint, with a sentence |
| `tz_rule` | The controller's time zone (a POSIX rule) and when the supply's clock needs setting |
| `input_source` | Where the supply's own power comes from (none, by hand, USB-C chip) and the budget that follows for the guard |
| `pd_sink` | Reads what a USB-C power delivery chip agreed on (HUSB238, STUSB4500, AP33772S) |
| `soft_i2c` | I2C master in software for the expansion bus: every wait has an end |
| `history` | Ring buffer of samples per channel, `since` queries and min/max/mean buckets |
| `events` | Ring of events with increasing ids |
| `charge_profile` | Charge profiles (data for one of four methods), batteries, validation, OCV helpers, the built-in profiles |
| `charger` | The charge engine: pre-check, phases, end of charge, abort conditions, IR, state of charge, resume |
| `battery_model` | A battery for the simulated supply (a `LoadModel`) |
| `charge_link` | The glue between the charger and the supply side: measurement, front-panel changes, backstop, session summary, resume rule |
| `session_core` | What every session that owns the output shares: `OutputPort`, the read-back check, the front-panel latch, the commit wait, the end (STOP write, read back, 30 s deadline, STOP latch) |
| `charge_session` | A charge session from start to the confirmed end, on a `ChargePort` (the psu service in the firmware) |
| `json_reader` | A JSON reader without heap (tokens in caller memory), for programs |
| `automation` | What the automation engines share: the reading, conditions, Ah/Wh counting, the checks every tick, ends and status |
| `program` | The program format (docs/spec/automation.md): parse, validate, check against the supply, write JSON, builders, result table |
| `program_builtin` | The example programs of `programs/`, embedded as text (`programs_builtin.inc`, written by `tools/gen_programs.py`) |
| `sequencer` | The program runner |
| `regulator` | Constant power |
| `auto_off` | The auto-off watcher for manual mode |
| `automation_session` | A program or constant-power run from start to the confirmed end, on an `AutoPort` |
| `sim_loads` | A lamp, a Peltier element and a diode for the simulated supply |
| `text_buf` | Plain sentences in fixed buffers (numbers without float printf, durations) |
| `rec_format` | The recording file format: part header, records, markers, the long history's header and records, CRC-16/CRC-32 |
| `rec_writer` | Folds readings into the records of a recording part (every reading, or min/max/mean per time step, gaps); no I/O |
| `rec_reader` | Reads a part through a `ByteSource`: seek by time, bad records, buckets for `max_points`, statistics, the cover curve |
| `long_history` | The two-tier long history: 1-min and 10-min buckets, the write queue and its flush per file, the pre-clock hold, reading a range back |
| `lfs_layout` | Where LittleFS's blocks begin inside a file (its CTZ skip-list), so writes end on a block |
| `rec_session` | One recording's life on a `RecFiles` layer: start, writes, space, limits, the tail after a session, restart parts, markers, failures |
| `rec_csv` | The CSV export: header, rows, markers, file name, the streaming of a part (the same bytes as `tools/rec2csv.py`) |
| `remote` | What the instrument interfaces share: the mode (off, read, control), `RemoteSupply` (the supply as typed requests, no register writes), `RemoteResult`, the register copy and its freshness rules |
| `scpi` | SCPI for one client: parser, command table, error queue, IEEE 488.2 status registers, `*OPC?` waits |
| `modbus_view` | The Modbus register view: served ranges from the copy, forwarded ranges, the write map to requests, the exception for each refusal |
| `modbus_tcp` | Modbus TCP framing (MBAP) over a byte stream |
| `rtu_frame` | Modbus RTU request frames over a byte stream (by length or the inter-frame gap) |
| `oncrpc` | XDR, ONC RPC, TCP record marking, the portmapper and the VXI-11 core channel |
| `netmask` | The allowed-clients list: IPv4 addresses and CIDR networks, at most 8 |
| `json_writer` | Builds JSON in a caller's buffer (no heap): escaping, U+FFFD for bad UTF-8, rounded numbers, null for missing values |
| `sha256` | SHA-256 and HMAC-SHA256 (FIPS 180-4, RFC 2104), for the webhook signature |
| `mqtt_topics` | The MQTT topic tree, the default root and client id, the root rules, the broker address, user name and password rules |
| `mqtt_payloads` | The MQTT payloads (state, charge, run, recording, event) and when each is due (`PublishTimer`) |
| `mqtt_commands` | An incoming `set/...` message as a typed request or a refusal with a sentence |
| `ha_discovery` | Home Assistant discovery: every entity's config topic and payload, what is published, the digest |
| `notify` | Notifications: the event filter, the messages, the rate limit and fold, the delivery queue, the ntfy and webhook requests |

### `modbus_rtu.h` (`rdc::modbus`)

- `uint16_t crc16(const uint8_t*, size_t)`, `bool crc_ok(const uint8_t* frame, size_t len)`
- `Frame` (fixed 256-byte buffer, `len == 0` = no frame)
- `Frame build_read(addr, start, count)`, `build_write_single(addr, reg, value)`,
  `build_write_multiple(addr, start, const uint16_t* values, count)`; an empty frame for counts
  out of the Modbus limits (1..125 read, 1..123 write).
- `size_t request_length(buf, len)`: length of the first complete request (for a device side).
- `enum class Result { ok, timeout, crc, exception, frame, refused }`, `result_name()`,
  `exception_name()`.
- `ResponseParser`: `begin(request)`, `feed(byte)` / `feed(data, len)`, `done()`,
  `bytes_wanted()`, `result()`, `exception_code()`, `register_count()`, `register_at(i)`.
  Checks in rdlib's order: unknown function → `frame` at once; CRC → `crc`; address, function,
  byte count, write echo → `frame`; exception answers → `exception`. Incomplete → `timeout`.

### `rd_models.h`

- `struct Model { name, id_first, id_last, v_div, i_div, p_div, v_max, i_max, v_in_div,
  i_div_by_range, range_count; has_ranges(); p_max() }`. `p_max()` is `v_max × i_max` (1440 W for
  the RD6024) until the table gets rated powers.
- `const Model* model_for_id(uint16_t)` (nullptr for an unknown id: never guessed),
  `model_by_name(const char*)`, `models()`, `model_count()`, `sim_id(model)`.
- `std::optional<uint16_t> current_divisor(model, std::optional<uint16_t> range)`: register 20 on the
  RD6012P; nullopt when the range is unknown.
- `namespace reg`: register addresses (`kVSet = 8`, `kOutput = 18`, `kPreset = 19`, ...).
- `bool never_write(reg)`, `bool touches_never_write(start, count)`: calibration 55–62 and 256.
- `enum class GroupId { identity, temperature, status, battery, clock, calibration, settings, presets }`,
  `Group group(GroupId, const Model* = nullptr)`: status is 8–18, or 8–20 for range models.
- `struct SupplyState`: every field optional (V/A/W as float, flags as bool, `Protection`,
  `OutputMode`, `ClockValue`, `SettingsValue`, `presets[10]`, raw `calibration`).
- `void decode_block(const Model*, uint16_t start, const uint16_t* regs, size_t count, SupplyState&)`:
  fills only what the block contains. Without a model only unscaled values are set. Range models
  without a known range leave the currents empty.
- `std::optional<uint16_t> encode_voltage(model, volts)`, `encode_current(model, amps, range)`,
  `encode_scaled(value, divisor)`: rounded to the nearest step, nullopt outside 0..65535 or for NaN.
- `clock_registers(ClockValue)`, `format_firmware(raw, buf, size)` ("1.36"), `protection_name()`,
  `mode_name()`.

### `sim_rd60xx.h`

- `SimRd60xx(const Model&, uint16_t firmware = 136, uint8_t address = 1)`: the start values of
  `rd_sim.SimRiden` (RD6024: id 60241, 5 V / 1 A, V in 65 V, ...).
- `std::optional<modbus::Frame> handle(const uint8_t* frame, size_t len, int64_t now_ms)`:
  nullopt = no answer (wrong address, bad CRC).
- Behaviour: CV/CC with the load, keypad lock (register 15) while accessed within the last 2 s,
  preset recall via register 19 (copies Mn into the setpoints and M0), exception 4 for writes to
  55–62 and 256, exception 2 for reads past register 299, exception 1 for unknown functions and,
  with `refuse_write_multiple = true`, for function 16.
- `LoadModel` interface (`OperatingPoint solve(v_set, i_set, now_ms)`; optional
  `has_own_voltage()` / `idle_voltage(now_ms)` for a battery, which then fills registers 32/33 also
  with the output off, and `probe_temp_c()`, which fills the probe registers 34..37),
  `ResistiveLoad`; `set_load(LoadModel*)` (not owned; `BatteryModel` is one).
- `set_external_temp_c(c)`: the probe registers (sign and whole degrees, °C and °F).
- `reg(r)`, `set_reg(r, v)` (front-panel changes in tests), `update(now_ms)`, counters.

### `transport.h`

- `class Clock { virtual int64_t now_us(); virtual void sleep_us(int64_t); now_ms(); }` and
  `ManualClock` (time moves only by `sleep_us` / `advance_ms`).
- `class Transport { write(data, len); read(buf, max, timeout_us); flush_input(); baud(); }`:
  the firmware implements it for UART1 (D7).
- `SimTransport(SimRd60xx&, Clock&, int64_t latency_us = 40000, uint32_t baud = 115200)`: the
  answer is readable after latency plus wire time. Fault injection: `drop_next(n)`,
  `corrupt_next(n)`, `inject_noise()`.
- `int64_t wire_time_us(n_bytes, baud)`.

### `modbus_master.h`

- `ModbusMaster(Transport&, Clock&, MasterConfig{address = 1, timeout_us = 500000, min_gap_us = 0})`
- `Reply read_holding(start, count)`, `write_single(reg, value)`,
  `write_multiple(start, values, count)`, `transact(frame)`.
- `struct Reply { Result result; exception_code; latency_us; count; regs[125]; ok(); answered(); }`
- One transaction: wait out the gap (3.5 characters, 1.75 ms above 19200 baud, or `min_gap_us`),
  flush input, send, read until complete or the timeout. **No retries.** Writes to never-write
  registers return `Result::refused` and send nothing.
- `MasterStats`: `count(Result)`, `total()`, `latency_ms_median()`, `latency_ms_p95()` over the
  last 64 good transactions.

### `poll_scheduler.h`

- `PollScheduler(SchedulerConfig{status_hz = 5, stale_after_ms = 1000, lost_after_ms = 5000, ...})`
- `PollTx next(int64_t now_ms)` → `{kind: none/read/write/stop, group, start, count, values, seq}`;
  `TxOutcome on_result(const PollTx&, Result, int64_t now_ms)` → `done / retry / failed`;
  `int64_t next_due_ms(now_ms)` for sleeping.
- `QueueResult queue_write(start, values, count)` / `queue_write(reg, value)` →
  `queued / coalesced / full / refused`; `request_stop()`; `set_local(bool, now_ms)`;
  `refresh_all()`, `refresh(GroupId)`; `set_model(const Model*)`; `set_status_hz(float)`;
  `set_battery_fast(bool, now_ms)` (while a charge runs), `battery_period_ms()`.
- `wide` (config, the firmware's normal way, D21): the status read takes 4..41 in one request, so
  temperature and battery come with it and the rotation holds only clock, settings, presets and the
  identity, one per `slow_ms` (1 s). `tx.covers(group)` says what a read brought. After 3 pairs of an
  unanswered long read and an answered short one, or a refused long read, it goes on with short reads
  at `narrow_hz` (5); a lost link tries the long read again. `wide()` says which way it is.
- `LinkState link(now_ms)` → `none / ok / stale / lost / local`; `last_answer_ms()`,
  `identity_known()`, `backoff()`, `effective_status_hz()`.
- Order: STOP (retried until confirmed, also in Local mode, which it ends) > writes (FIFO; only
  the newest queued write is merged with a new one to the same registers, so the order of writes
  never changes) > status (identity until the model is known) > one slow group per cycle (a
  start-up/Remote refresh of every group including calibration, then temperature, battery,
  clock, settings, presets, and the identity every 10th rotation). At most 2 writes in a row
  while the status is overdue. **Battery fast mode** (a charge runs): the battery group (32–41:
  battery mode and voltage, probe temperature) on its own timer once per `battery_fast_ms` (1 s;
  with the back-off, once per status period), after the status and before the slow rotation,
  which then skips the battery group; only with the identity known and the link ok. Its reads count
  as due reads, so a stream of writes cannot starve them; STOP and writes keep their priority. Errors halve the rate (down to 1/8); 10 good transactions undo
  one step. A failed write is retried up to 3 times; an exception drops it. A lost link that comes
  back re-reads the identity and everything else.

### `guard.h`

- `Guard()` (model unknown: everything but "output off" is a 409) or `Guard(Limits hardware, float i_step)`;
  `set_hardware(Limits, i_step)` when the model is known; `Limits hardware_limits(const Model&)`.
- `Decision check(Source, const Setpoints& request, const Setpoints& current)`;
  `Setpoints { optional v_set, i_set, on }`; `Source { manual, charger, sequence, remote }`.
- `Decision { Verdict verdict (accept/conflict/refused); Setpoints setpoints; message; ok(); text(); http() }`:
  409 for "not now" (Local, STOP latched, another owner, model or setpoints not known), 422 for
  values (limits, V × I above min(P max, budget), not a number). Example text:
  "12.5 V is above the limit of 12.0 V."
- `set_limits(v?, i?, p?, current)` and `set_budget(w?, current)` return the setpoints that must be
  lowered (voltage keeps priority; currents are rounded down to `i_step`); `enforce(current)` does
  the same at any time (e.g. after a front-panel change). `UserLimits`, `user_limits()`,
  `restore_user_limits()` for NVS.
- `stop()` (always; latches, owner back to manual, ends Local), `release_stop()`,
  `set_local(bool)` (409 while an engine owns the output), `take_ownership(Source)`,
  `release_ownership(Source)`.
- `format_number(value, buf, size)`: "12.0", "0.125" without float printf.

### `history.h`

- `History(channels, capacity, dt_ms)` or with caller storage (e.g. PSRAM).
- `append(t_ms, const float* values)`: nearest slot; skipped slots become NaN.
- `Span since(since_ms)` (samples with t ≥ since_ms), `float at(channel, index)`.
- `static Buckets plan(span, max_points)`; `Bucket bucket(channel, span, plan, b)` → min, max,
  mean of the finite values (all NaN for an empty bucket). For `GET /api/history`.

### `events.h`

- `EventLog(capacity = 64)`; `uint32_t add(t_ms, EventLevel, name, text)` (ids 1, 2, 3, ...).
- `since(after_id, Event* out, max)` (oldest first), `newest(out, max)` (newest first),
  `last_id()`, `oldest_id()`.
- `Event { id, t_ms, level (info/warning/alarm), name[32], text[160] }`; texts are cut at a
  UTF-8 character boundary.

### `charge_profile.h`

The format and every field are documented in [`docs/spec/charging.md`](../../docs/spec/charging.md).

- `Profile { id, name, family, chemistry, method, notes, sources[], cell, current, limits, ocv,
  cccv | lead | nickel | stages }`: SI units **per cell** (V/cell, C-rates, s, °C); optional
  values are `std::optional`. `notes` and `sources` point to text the profile does not own
  (static for built-ins).
- `ChargeMethod { cccv, lead, nickel, stages }`, `ChemFamily { lithium, sodium, lead_acid, nickel,
  capacitor, custom }`, `StageKind { cc, cv, cccv }`, with `*_name()` / `*_from_name()`.
- `Battery { name, profile_id, cells, capacity_ah, max_charge_a?, has_bms, temp_probe }`.
- `size_t validate_profile(const Profile&, ProfileProblem* out, size_t max)`: ranges and the rules
  between fields, one sentence per problem; the same rules as `tools/gen_profiles.py`. Returns the
  number of problems (0 = valid).
- `ocv_voltage(table, soc)`, `soc_from_ocv(table, v_cell)` (linear, clamped), `final_v_cell(p,
  storage)`, `max_setpoint_v_cell(p, equalize)` (lead: compensated at the coldest clamp).
- `builtin_profile_count()`, `builtin_profile_id(i)`, `builtin_profile_name(i)`,
  `builtin_profile(i, out)`, `find_builtin_profile(id, out)`: from `profiles_builtin.inc`,
  generated from `profiles/*.json` by `tools/gen_profiles.py` (committed; `--check` in CI). A
  profile is filled on demand, so no table of profiles sits in RAM.

### `charger.h`

- `Charger`: `precheck(now, battery, profile, options, rest)` (nothing starts),
  `start(...)`, `ChargeCommand tick(now, Measurement)` at 1-2 Hz, `stop(now)` (STOP, always),
  `abort(now, reason, text)` (e.g. the guard refused a setpoint), `last_command()`,
  `status()`, `save(now)` → `SessionState`, `resume(now, state, profile, measurement, off_ms)`.
- `ChargeOptions { terminal (battery/output), supply { v_max, i_max, p_available, i_floor = 0.15 A,
  steps, accuracies }, current_a?, storage, equalize, finish_by_ms?, ir_interval_ms, link_timeout_ms,
  settle_ms, floor_extra_max_ms, resume_max_gap_ms, maintain }`.
- `Measurement { v?, i?, mode?, output_on?, temp_c?, v_set?, i_set?, link_ok, front_panel_change,
  protection_tripped }`: missing values hold the session; they are never 0.
- `ChargeCommand { setpoints {v_set, i_set, on}, setpoints_changed, backstop {cutoff_current_a?,
  cutoff_temp_c?, max_power_w, ovp_v, ocp_a}, backstop_changed, phase, outcome, done, abort,
  status (sentence), events[4] }`. Write the backstop before the setpoints; pass the setpoints
  through the guard as `Source::charger`.
- `CheckResult { ok, message, plausible (cell counts), soc?, first_phase, i_charge_a, v_final_v,
  term_a, term_raised, notes[4] }`; `plausible_cell_counts(v, profile, supply)`.
- `ChargeStatus`: phase, elapsed, Ah/Wh counted by the engine, SoC estimate, IR and its
  uncertainty, time remaining, end current in force (raised or not), stage, temperature.
- `SessionState`: trivially copyable, versioned (`kVersion`, `size`), times as session-elapsed ms.
- Sizes (64-bit host): `Charger` about 4.3 KB, `Profile` 1.1 KB, `SessionState` 370 B,
  `ChargeCommand` 740 B, `CheckResult` 880 B. Keep the `Charger` in static memory (not on a task
  stack); `start()`/`resume()` need about 2.5 KB of stack.
- No heap, no clock reads, not thread-safe.

### `battery_model.h`

- `BatteryModelParams::for_profile(profile, cells, capacity_ah, soc)`: typical resistance by
  capacity, the profile's OCV table, thermal mass, nickel and lead effects; every field can be
  changed (e.g. `load_a`, `probe`, `ambient_c`).
- `BatteryModel : LoadModel`: OCV(SoC) + R0 + one R1‖C branch; near-full charge overpotential
  (only while charging); coulomb counting; heating (I²R and unstored energy) and cooling; nickel
  −ΔV from heating after full; lead gassing current (voltage and temperature dependent); a load on
  the battery; `set_connected(false)` for "battery removed". Time is passed in.
- Plugged into `SimRd60xx::set_load()`; `test_host/charge_bench.h` ticks the charger against it
  through the simulator's registers (10 mV / 10 mA steps).

### `charge_link.h`

The decisions the firmware makes around a charge session, so they are tested on the PC
(`test_host/test_charge_link.cpp` also runs a whole charge through the psu loop: scheduler in
battery fast mode → master → simulated RD6024 with a battery model → `make_measurement` → charger
→ guard as `Source::charger` → write queue).

- `Measurement make_measurement(LinkSnapshot, Terminal, Freshness)`: `LinkSnapshot { state*, link,
  now_ms, status_read_ms?, battery_read_ms?, front_panel_change, fast_bus }`. Battery terminal: `v` = register
  33 only with battery mode on (register 32) and the battery group fresh (2.5 s); output terminal:
  the output voltage. Status values only while the status block is fresh (1.5 s) and the link is
  ok. Stale, unread or NaN values stay empty; a probe value outside −40…125 °C counts as missing;
  `battery_mode_off` is set when the fresh battery group reports battery mode off (battery
  terminal), so the engine ends with its own sentence ("the supply left battery mode",
  `battery_removed`) instead of `link_lost`.
- `detect_front_panel(prev, now)` → `FrontPanel { kind (output_on/output_off/v_set/i_set), text }`;
  `front_panel_counts_for_engine(kind)`: the output going off is not a front-panel change for an
  engine (the supply's own cut-off or protection; the charger decides about it itself).
- `rest_problem(snapshot, terminal)`: the sentence why no pre-check can be made (link, Local, no
  fresh reading, output state unknown, battery mode off on the green terminal), or nullptr.
- `supply_caps(model, limits, power_cap)`, `ovp_ceiling(model)` (v_max × 62/60),
  `ocp_ceiling(model)` (i_max × 1.05).
- `plan_backstop(backstop, ovp_max, ocp_max)` → `BackstopWrite { ovp_v?, ocp_a?, not_set }`: OVP/OCP
  (M0, registers 82/83) clamped down to the ceilings; Max Power, battery cut-off current and
  cut-off temperature are reported in `not_set` (their registers are not known yet; nothing is
  written to a guessed register). `backstop_not_set_names()`.
- `changed_setpoints(want, current, v_step, i_step)`: only what differs; a command that switches
  off gives only "off". `off_only(setpoints)`.
- `phase_key()`, `outcome_key()`: the API names.
- `SessionTracker` (trivially copyable, stored with the session in NVS): `begin(start_unix_ms,
  profile_id, v_start)`, `observe(measurement)` (last voltage, highest temperature),
  `finish(status, end_unix_ms)` → `SessionSummary` (api.md `<session>`); a start time that was not
  known follows from the end time and the length. `status_from_saved(SessionState, reason, text)`
  for a session that is not resumed.
- `decide_resume(ResumeInputs { saved_unix_ms, now_unix_ms, uptime_ms, readings_ready, wait_ms = 60 s })`
  → `wait` / `refuse` (sentence) / `resume` (off_ms = wall-clock time since the last save).
- `parse_utc_iso8601(text)` → Unix ms ("Z" or "±hh:mm", fractions of a second).

### `charge_session.h`

The whole session around the engine, so the firmware's psu service only implements the port
(`test_host/test_charge_session.cpp` runs it through the psu loop on the simulated supply, and on a
fake port).

- `ChargePort : OutputPort` (virtual): the common part (`session_core.h`) with `set_setpoints()`
  passing the guard as `Source::charger`, plus `set_protection()` (M0 OVP/OCP), `model_known()`,
  the OVP/OCP ceilings, `battery_fast()`, `save()`/`save_committed()`/`erase()` (NVS),
  `history()`.
- The read-back check, the front-panel latch, the commit wait and the end are `SessionCore`
  (shared with the automation session); `ChargeSession` keeps what only a charge has (the
  backstop, M0 put back, the battery fast mode, resume, the history).
- `ChargeSession`: `start(port, now, battery, profile, options, rest, SessionIdentity)` (saved
  before the first "on"), `stored(state?, meta?, invalid_text)` at boot, `poll(port, snapshot,
  owner_is_charger, status_read)` every loop, `write_failed()`, `abort()`.
  Modes: `idle → running → ending → idle`, `resume_pending → running | ending | idle`.
  - Ticks at 1 Hz (after a status read; at the latest after 1.25 s). Each command: events (api.md
    names and levels), backstop, setpoints; a refused or failed write aborts (`external`).
  - Once no write is outstanding, the read-back setpoints must be the commanded ones within 1.5
    register steps, else it aborts (a lost write never leaves an unmeant setpoint).
  - STOP (the guard took the output) ends it at the next poll; a front-panel change is kept until
    the next tick.
  - **ending**: "off" as a STOP write; the session is saved as ended; ownership and NVS stay until
    a status read sent after the confirmed STOP shows the output off, then release, battery fast
    off, NVS erase, M0 OVP/OCP put back (once the model is known; a warning when the old values
    were not known). After `kEndConfirmMs` (30 s) without it: alarm `charge_off_unconfirmed`,
    released anyway (the STOP write keeps going).
  - A refused resume (any reason, also a blob of another format): alarm
    `charge_resume_refused`, its summary into the history (when the meta was read), the output off
    when it is on or not known (stored as ended until it is read back).
- `SessionMeta` (NVS blob "meta", trivially copyable, versioned), `RequestEcho`, `SessionIdentity`.
- Size on the ESP32-S3: about 5 KB (the `Charger` is 4.3 KB); the firmware keeps it in PSRAM.

### `session_core.h`

- `OutputPort` (virtual): `current()`, `v_step()`/`i_step()`, `writes_outstanding()`,
  `set_setpoints(sp, why, len)` (the guard as the port's source, then the queue), `stop_write()` /
  `stop_write_pending()` (the scheduler's STOP write, STOP not latched), `latch_stop()`,
  `release_output()`, `event()`, `unix_ms()`.
- `SessionCore(off_unconfirmed_event)`: `send(port, want, why, len, all_fields = false)` (only what
  differs; `all_fields`: V and I also with the output off), `readback(port, v_set?, i_set?,
  front_panel)` → `Mismatch?` (1.5 register steps, only with nothing outstanding),
  `note_front_panel()` / `take_front_panel()`, `begin_commit_wait()` / `poll_commit()` → `wait /
  go / go_late` (2 s), `begin_ending()` / `resend_off()` / `poll_ending(port, snapshot, owner)` →
  `waiting / confirmed / taken / unconfirmed` (30 s: STOP latched, the alarm, `erase_pending`),
  `poll_erase()`.

### `json_reader.h`

- `JsonDoc::parse(text, len, JsonToken* tokens, max)`: strict RFC 8259, nesting up to 24, duplicate
  keys refused; `error()` with the byte offset.
- `find(obj, key)`, `first(container)`, `next(k, container)`, `next_pair(k, obj)`, `equals()`,
  `string()` (unescaped to UTF-8), `number()`, `boolean()`, `type()`.

### `automation.h`, `program.h`, `sequencer.h`, `regulator.h`, `auto_off.h`, `automation_session.h`

The reference is `docs/spec/automation.md`. In short:

- `AutoReading make_auto_reading(snapshot, status_read, settled)`; `Condition { what (v, i, p, temp,
  temp_int, ah, wh, mode), above, value, mode, for_ms }`, `ConditionWatch`, `EnergyCounter`,
  `AutoWatch` (front panel, protection, readings missing 5 s, output off, `abort_if`, a needed
  temperature missing 10 s, maximum duration), `AutoCommand`, `AutoStatus`, `AutoEnd`.
- `Program { name, max_duration_ms, end, abort_if, stop_if, steps[256], step_count }` (flat; a
  repeat is followed by its block of `body` steps), `parse_program(json, len, tokens, max, out,
  problems, max)`, `validate_program()`, `check_program_supply(p, caps)`, `program_facts()`,
  `write_program_json()`, `build_soft_start()`, `build_timed_output()`, `build_sweep(SweepSpec)`,
  `ResultTable` (256 rows); `parse_conditions()` reads a list of conditions alone (constant power's
  `abort_if`) with the same rules and sentences.
- `builtin_program_count()`, `builtin_program_id(k)`, `builtin_program_json(k, &len)`,
  `find_builtin_program(id)`: the examples of `programs/` (test_program parses and validates each).
- `Sequencer`: `start(now, program, caps)`, `tick(reading, write_ready)`, `stop()`, `abort()`.
- `Regulator`: `validate_regulator(config, caps)`, `start()`, `tick()`, `stop()`, `abort()`.
- `AutoOffWatcher`: `arm(config, unix_now, caps, why, len)`, `disarm()`, `poll(port, snapshot,
  manual, status_read)`. Over a reboot (D15): `save_due(now)`, `save(now, unix_now)` (an
  `AutoOffSaved`, a trivially copyable blob), `mark_saved(now)`; at boot `stored(saved?)`, decided at
  the polls within 60 s (`restore_pending()`, `rearmed()`).
- `AutomationSession`: `check_program()` / `check_regulator()`, `start_program()` /
  `start_regulator()` (the caller refuses while `owns_output()` or the guard's owner is not manual,
  then takes the output for `Source::sequence`, and gives it back on a refusal unless the result
  is `busy`), modes `idle → running → ending | finishing ("end": "hold", owned until the last
  setpoints are read back) → idle`, `stored(marker?)`
  at boot (always refused, output off), `poll(port, snapshot, owner_is_sequence, status_read)`,
  `write_failed()`, `abort()`. Events `program_*`, or `power_*` for constant power; `program_step`
  (a measure row, a repeat pass) at most every 30 s. `AutoPort : OutputPort` adds `probe_fast()`, `save_marker()`,
  `marker_committed()`, `erase_marker()`. Sizes (64-bit host): `Program` about 19 KB, the session
  with both engines and the table about 35 KB; the firmware keeps it in PSRAM.

### `sim_loads.h`

- `LampLoad(rated_v, rated_w, cold_ratio = 10, tau_ms = 400)`, `PeltierLoad(ohms, seebeck_v_per_k,
  k_per_a, tau_ms)`, `DiodeLoad(i_s, n_vt, r_series)` (a white LED by default); `LoadModel`s for
  `SimRd60xx::set_load()`.

### Recording: `rec_format.h`, `rec_writer.h`, `rec_reader.h`, `long_history.h`, `rec_csv.h` (`rdc::rec`)

The spec is `docs/spec/recording.md`, the byte format `docs/spec/recording-format.md`. The
Python twin is `tools/rec2csv.py`; the golden files in `tools/tests/data/` hold both together
(regenerate them with `RDC_UPDATE_GOLDEN=1`, see `test_host/rec_samples.h`).

- `rec_format.h`: `crc16_ccitt()`, `crc32()`, `file_crc32()` (the one call the headers use, to
  switch to the shared `crc32.h`), `utf8_prefix()`; the channel table
  (`channel_def()`, `channel_index()`); `PartHeader` with `set_text()`, `set_channels()`,
  `encode_header()`, `decode_header(in, len, out, err, err_size)` (a sentence for a wrong magic,
  a text-mode copy, an unknown version, a bad CRC); `encode_reading/decode_reading` (kind 1),
  `encode_step/decode_step` (kind 2, `StepRecord`), `encode_marker/decode_marker`;
  `encode_long_header/decode_long_header`, `encode_long_record/decode_long_record`,
  `long_slot()`, `long_pos()`/`long_pos_of_slot()` (file and offset: slot s is in file s / 78 at
  (s % 78) × 52), `long_files()`, `long_file_records()`, `long_file_bytes()`, `long_file_name()`.
  Non-finite values are written as the NaN 0x7FC00000.
- `rec_writer.h`: `RecWriter(buffer, capacity)` (at least `kMinWriterBuffer`), `begin(Config)`,
  `add(t_ms, values[9], fresh[9])` → `AddResult` (`ok`, `dropped_old`, `not_a_read`, `busy`,
  `part_full`, `closed`), `flush(end_part, end_ms)` → `FlushChunk {data, size, done}`,
  `consume(n)`, `should_flush(now_ms)` (`kFlushBytes` 4096 or `kFlushIntervalMs` 30 s),
  `block_aligned(file_size)` (cut where LittleFS's next block begins, `lfs_layout.h`), counters.
  The 30 s count from the oldest reading not on the flash; the open step goes out as it stands when
  that reading is in it (`provisional_due(now_ms)`, `provisional()`, `consume_provisional()`: a
  record the next write replaces). Long gaps come in batches of what the buffer holds.
  At the 49.7-day limit of "every reading" (`part_full`): `begin_next_part(start_boot_ms)` and
  `next_part_header(h, start_boot_ms)`.
- `rec_reader.h`: `ByteSource` (`read_at`, `size`), `MemorySource`; `RecReader` (`open`,
  `record_count`, `partial_tail`, `read(i, Record&)`, `seek(t_ms)`, `length_ms`), reading in
  512-byte chunks (`sizeof(RecReader)` about 1 KB); `scan_part()` → `PartStats` (records, bad
  records, gaps, gap ms, length); `cover(reader, channel, out, points)`; `BucketCursor`
  (`begin(reader, from_ms, to_ms, max_points)`, `plan()`, `next(Bucket&)`), History's bucket rule;
  `part_t0_ms()`.
- `long_history.h`: `LongHistory` (`add`, `set_clock(offset_ms)`, `seed`/`seed_slot` and
  `current_minute` for the reboot (see the header), `close_all`, the queue
  `pending/pending_at/consume/due`, the flush per file `plan_flush` → `LongFileWrite`, `fill`,
  `consume_file`, `find`, `held`, `dropped`); `LongAccum`; `plan_long(from, to, now, max_points)`
  → `LongPlan`; `LongSource` (the files); `LongCursor` (`begin(files, ram, plan)`,
  `next(LongRecord&)`).
- `lfs_layout.h` (`rdc::lfs`): `ctz_index()` (littlefs's `lfs_ctz_index` with the block size as a
  parameter), `block_start(i, block_size)`, `next_block_start(size, block_size)`.
- `rec_session.h`: `RecInfo` (info.json in memory), `RecFiles` (the file layer), `ClosedParts`,
  `RecSession` (`start`, `resume`, `add`, `poll`, `event_marker`, `note`, `session_ended`, `stop`,
  `flush_for_reboot`, `save_now` (someone reads it), live `bytes/duration_ms/elapsed_ms/gaps/gap_ms/left_s`); `part_ran_ms()`,
  `rec_bytes_per_s()`,
  `rec_end_key()`/`parse_rec_end()`, `rec_source_key()`/`parse_rec_source()`. `RecWriter` counts its
  gaps as `scan_part()` does (`gap_runs()`, `gap_ms()`), so the running recording's statistics need
  no read-back.
- `rec_csv.h`: `CsvOptions` (with `bom`, default on), `parse_csv_*()`, `csv_options_ok()`, `csv_number()`,
  `csv_iso_time()`, `csv_header()`, `csv_row()`, `csv_file_name()`; `build_mark_index()`;
  `CsvPartRows` (`begin(options, reader, t0_ms, from_ms, to_ms, marks, refs, n)`,
  `fill(buf, size)` in pieces of at most `kCsvMaxPiece`).

### Instrument interfaces: `remote.h`, `scpi.h`, `modbus_view.h`, `modbus_tcp.h`, `rtu_frame.h`, `oncrpc.h`, `netmask.h`

The spec is `docs/spec/instruments.md`; the firmware side is `src/app/instruments.cpp`.

- `remote.h`: `RemoteMode` (`remote_mode_name()`, `parse_remote_mode()`); `RemoteSupply`, the
  supply as a remote client may use it: `readings()` (fresh values only), `set_output()`, `stop()`,
  `stop_release()`, `protection_set()`, `protection_clear()`, `preset_recall()`, `preset_put()`,
  `settings_set()` (registers 66..72), `clock_set()`, `settled_mark()`,
  `settled_since()`, `write_failures()`.
  There is no raw register write, so no request can reach 55..62 or 256. `RemoteResult` with
  `RemoteOutcome` (`ok`, `conflict`, `refused`, `link`, `busy`). `RegisterCopy` (registers 0..119,
  the time each group was read, the link), `copy_fresh()` (status 2 s, slow groups 5 s, identity and
  calibration once read; always a live link), `copy_model()`, `copy_group_of()`, `decode_fresh()`.
- `scpi.h` (`rdc::scpi`): `Session(supply)` with `set_mode()`, `feed()`, `end_of_message()`
  (VXI-11 END), `process(now_ms)`, `busy()`, `output()`/`consume()`, `set_empty_answers()` (VXI-11: `kEmptyAnswer`),
  `status_byte()`, `device_clear()`, `reset()`, `errors_total()`; `ErrorQueue` (16 entries, the
  last becomes -350); the error codes and status bits as constants.
- `modbus_view.h` (`rdc::modbus`): `RegisterView::handle(pdu, len, copy, mode, supply, now_ms, out)`
  → `Step::reply` or `Step::forward` (then `forwarded()` or `forward_failed()`); `write_target()`;
  `exception_pdu()`; the exception codes.
- `modbus_tcp.h`: `TcpDeframer` (`feed()`, `next()` → `none`, `frame`, `bad`), `build_tcp_frame()`.
- `rtu_frame.h`: `RtuDeframer(gap_ms)` (`feed(data, len, now_ms)`, `next(frame, now_ms)` → `none`,
  `frame`, `dropped`; `gap_due_ms()`), `rtu_request_length()`, `build_rtu_answer()`. The CRC is
  `modbus_rtu`'s.
- `oncrpc.h` (`rdc::rpc`): `XdrReader`, `XdrWriter`, `parse_call()`, the reply builders,
  `RecordReader` and `record_mark()`, `portmap_handle()`, `Vxi11Core(session, links)` with
  `handle()`, `poll()` (a device_read waiting for its answer), `waiting()`, `release()`. The field
  order of every message is in the header's comment.
- `netmask.h`: `parse_net_entry()` → `NetParse` (`ok`, `invalid`, `host_bits`: a network with host
  bits set is refused, never widened), `net_entry_sentence()`, `format_net_entry()`,
  `format_ipv4()`, `AllowList` (`add()`, `contains()`, `allows()`).

Tests: `test_scpi`, `test_modbus_view` (with the proof that no single or multi-register write of
any address reaches 55..62 or 256), `test_modbus_framing`, `test_oncrpc`, `test_netmask`, all on the
fake supply of `test_host/fake_remote.h`.
### MQTT, Home Assistant and notifications (`docs/spec/mqtt-notify.md`)

- `json_writer.h`: `JsonWriter(buf, size)`; `begin_object(key)`, `begin_array(key)`, `end()`,
  `str`, `str_n`, `num(key, optional<double>, decimals)`, `integer`, `uinteger`,
  `boolean(key, optional<bool>)`, `null`; `ok()`, `length()`. Overflow or misuse: `ok()` false.
- `sha256.h`: `Sha256` (`reset`, `update`, `finish`), `sha256()`; `HmacSha256` (`init`, `update`,
  `finish`), `hmac_sha256()`; `to_hex()`.
- `mqtt_topics.h` (`rdc::mqtt`): `Topic`, `topic_suffix()`, `topic(root, Topic, out, size)`,
  `device_id_ok()`, `default_root()`, `client_id()`, `check_root(root, err, size, what)`.
- `mqtt_payloads.h` (`rdc::mqtt`): `State` and `state_from(SupplyState, link, owner, stop, local,
  limits)`, `Charge`, `Run`, `Recording`; `build_state/charge/run/recording/event(..., out, size)`
  (0 when it did not fit) and `state/charge/run/recording_major()`; `PublishRule`
  (`kStateRule` 2 s/30 s, `kSummaryRule` 5 s), `PublishTimer` (`due`, `published`, `reset`,
  `next_check_ms`), `payload_digest()`.
- `mqtt_commands.h` (`rdc::mqtt`): `parse_command(root, topic, len, payload, len, retained,
  commands_on)` → `CommandResult` (`accepted`/`refused` with a sentence/`not_ours`, `Command`);
  `to_setpoints(Command)` for `Guard::check()`.
- `ha_discovery.h` (`rdc::ha`): `Entity` (27), `entity_info()`, `Device`, `Options`; `wanted(e,
  options)`, `config_topic()`, `config_payload()`, `discovery_digest()`, `status_topic()`,
  `is_birth()`, `default_device_name()`.
- `notify.h` (`rdc::notify`): `Channel` (ntfy, webhook); `known_event()` table, `default_on()`,
  `Filter` (`wants`, `set`, `reset`, `to_text`/`from_text`); `Message`, `event_message()`,
  `more_message()`, `test_message()`, `priority_name()`, `tags()`; `RateLimit` (6 a minute,
  `admit`, `take_more`); `Queue` (16 entries, back-off 2 s/10 s/60 s, 10 min, `push`, `push_test`,
  `take` → `Job`, `done` → `Outcome`, `expire`, `cancel`, `next_due_ms`, `counts`,
  `unreported_drops`, `test_state`); `Notifier` (filter + rate limits + queue: `set_channel`,
  `on_event`, `poll`, `test`); `Request`, `NtfyConfig`/`check_ntfy()`/`ntfy_request()`,
  `WebhookConfig`/`check_webhook()`/`webhook_body()`/`webhook_signature()`/`webhook_request()`,
  `header_text()` (RFC 2047).
