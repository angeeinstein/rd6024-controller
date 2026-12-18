# tools

| File | What |
|---|---|
| `rd_probe.py` | Phase 0 probe: identifies an RD60xx, reads and decodes its registers, measures speed, watches live values, tests the keypad lock and writes, makes a report. Steps in [`docs/hardware/phase0.md`](../docs/hardware/phase0.md). |
| `rd_sim.py` | A simulated RD60xx on a TCP port (Modbus RTU frames), for trying the probe and later the firmware without a supply |
| `gen_profiles.py` | Checks the charge profiles in [`profiles/`](../profiles) against the format in [`docs/spec/charging.md`](../docs/spec/charging.md) and writes them into the firmware as `src/core/profiles_builtin.inc`. Run it after changing a profile; `--check` only checks and fails when the generated file is out of date (CI runs that). |
| `rdlib.py` | Shared: Modbus RTU framing, model table, register map, decoding |
| `tests/` | Tests: `python -m unittest discover -s tools/tests -v` |

Needs Python 3.9 or newer and `pyserial` (`pip install -r tools/requirements.txt`).
